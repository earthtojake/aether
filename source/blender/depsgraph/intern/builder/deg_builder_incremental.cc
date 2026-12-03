/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup depsgraph
 *
 * Incremental update of the relations of a graph built from a view layer.
 *
 * A full build of the graph creates the nodes of the view layer bases first, in the order of the
 * bases, followed by the nodes of the scene level data (layer collections, camera, world, ...).
 * When objects are added to the end of the view layer, a full build creates the same nodes as
 * before, plus the nodes of the new objects right after the nodes of the existing bases. If the
 * new objects only depend on existing nodes (and not the other way around), the relations between
 * the existing nodes do not change either.
 *
 * The incremental build creates the nodes and relations of the new objects in the existing graph,
 * moves them to the place where the full build would have created them, and brings the runtime
 * state of the existing nodes to the state a full build would leave them in. Whenever any of the
 * assumptions does not hold, the incremental build is discarded and the graph is fully re-built.
 */

#include "intern/builder/deg_builder_incremental.h"

#include <algorithm>
#include <atomic>
#include <cstdio>

#include "BLI_listbase.h"
#include "BLI_set.hh"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "DNA_collection_types.h"
#include "DNA_layer_types.h"
#include "DNA_modifier_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "BKE_anim_data.hh"
#include "BKE_collection.hh"
#include "BKE_global.hh"
#include "BKE_key.hh"
#include "BKE_layer.hh"
#include "BKE_main.hh"
#include "BKE_modifier.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_build.hh"

#include "intern/builder/deg_builder.h"
#include "intern/builder/deg_builder_cache.h"
#include "intern/builder/deg_builder_nodes.h"
#include "intern/builder/deg_builder_relations.h"
#include "intern/depsgraph.hh"
#include "intern/depsgraph_physics.hh"
#include "intern/depsgraph_relation.hh"
#include "intern/eval/deg_eval_copy_on_write.h"
#include "intern/node/deg_node.hh"
#include "intern/node/deg_node_component.hh"
#include "intern/node/deg_node_id.hh"
#include "intern/node/deg_node_operation.hh"
#include "intern/node/deg_node_time.hh"

namespace blender::deg {

/* Value of `G.debug_value` which makes every incremental build to be compared against a full build
 * of the same view layer, with the result printed to the standard output. */
static constexpr int DEBUG_VALUE_VERIFY_INCREMENTAL_BUILD = 7101;

/* -------------------------------------------------------------------- */
/** \name Object Add Scope
 * \{ */

struct ObjectAddScope {
  bool is_open = false;
  const Depsgraph *graph = nullptr;
  bool changes_done = false;
  /* Cleared when anything outside of the rules of the scope happens. */
  bool is_valid = false;
  int external_code_depth = 0;
};

/* The scope is only used from the main thread. */
static ObjectAddScope g_object_add_scope;

/* Counter of the changes of data which might have been done without tagging the relations for
 * update. The graph might not be the same as a full build would give anymore after such change
 * (a full build is done for every update of relations otherwise, which hides missing tags), so the
 * incremental build is only allowed when the counter did not change since the last full build. */
static std::atomic<uint64_t> g_data_changes_num = 0;

bool deg_object_add_scope_begin(Depsgraph *graph)
{
  ObjectAddScope &scope = g_object_add_scope;
  if (scope.is_open) {
    /* Nested scope: the outer one can not be trusted anymore. */
    scope.is_valid = false;
    return false;
  }
  if (graph->need_update_relations || !graph->incremental_build_state.is_valid ||
      graph->incremental_build_state.data_changes_num !=
          g_data_changes_num.load(std::memory_order_relaxed))
  {
    return false;
  }
  scope.is_open = true;
  scope.graph = graph;
  scope.changes_done = false;
  scope.is_valid = true;
  scope.external_code_depth = 0;
  return true;
}

void deg_object_add_scope_changes_done()
{
  g_object_add_scope.changes_done = true;
}

void deg_object_add_scope_end()
{
  g_object_add_scope = ObjectAddScope();
}

void deg_object_add_scope_external_code_begin()
{
  g_object_add_scope.external_code_depth++;
}

void deg_object_add_scope_external_code_end()
{
  g_object_add_scope.external_code_depth--;
}

void deg_object_add_scope_data_changed()
{
  /* Also called from property updates done during evaluation, from any thread. */
  g_data_changes_num.fetch_add(1, std::memory_order_relaxed);
}

void deg_object_add_scope_on_relations_tag(const Depsgraph *graph)
{
  ObjectAddScope &scope = g_object_add_scope;
  if (!scope.is_open || scope.graph != graph) {
    return;
  }
  if (scope.changes_done || scope.external_code_depth != 0) {
    scope.is_valid = false;
  }
}

void deg_object_add_scope_on_graph_free(const Depsgraph *graph)
{
  ObjectAddScope &scope = g_object_add_scope;
  if (scope.graph == graph) {
    scope.graph = nullptr;
    scope.is_valid = false;
  }
}

bool deg_object_add_scope_allows_incremental_build(const Depsgraph *graph)
{
  const ObjectAddScope &scope = g_object_add_scope;
  return scope.is_open && scope.is_valid && scope.graph == graph && scope.changes_done &&
         scope.external_code_depth == 0 &&
         graph->incremental_build_state.data_changes_num ==
             g_data_changes_num.load(std::memory_order_relaxed);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Stored State
 * \{ */

static void scene_inputs_get(const Depsgraph &graph, Vector<const void *> &r_inputs)
{
  /* Everything the view layer builders use in addition to the bases. */
  const Scene *scene = graph.scene;
  const ViewLayer *view_layer = graph.view_layer;
  const Main *bmain = graph.bmain;
  const void *inputs[] = {scene->camera,
                          scene->world,
                          scene->adt,
                          scene->rigidbody_world,
                          scene->set,
                          scene->ed,
                          scene->compositing_node_group,
                          scene->master_collection,
                          scene->markers.first,
                          scene->markers.last,
                          view_layer->mat_override,
                          view_layer->world_override,
                          view_layer->freestyle_config.linesets.first,
                          view_layer->freestyle_config.linesets.last,
                          view_layer->layer_collections.first,
                          view_layer->layer_collections.last,
                          bmain->cachefiles.first,
                          bmain->cachefiles.last,
                          bmain->masks.first,
                          bmain->masks.last,
                          bmain->movieclips.first,
                          bmain->movieclips.last};
  r_inputs.clear();
  r_inputs.extend(inputs, ARRAY_SIZE(inputs));
}

void deg_graph_incremental_build_state_store(Depsgraph *graph)
{
  Depsgraph::IncrementalBuildState &state = graph->incremental_build_state;
  /* The node builder has stored the bases and the number of nodes created for them. */
  state.ids_after_bases.clear();
  for (int64_t i = state.id_nodes_num_after_bases; i < graph->id_nodes.size(); i++) {
    state.ids_after_bases.add(graph->id_nodes[i]->id_orig);
  }
  scene_inputs_get(*graph, state.scene_inputs);
  state.data_changes_num = g_data_changes_num.load(std::memory_order_relaxed);
  state.is_valid = graph->scene->set == nullptr;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Checks
 * \{ */

static bool is_graph_supported(const Depsgraph &graph)
{
  const Depsgraph::IncrementalBuildState &state = graph.incremental_build_state;
  if (!state.is_valid || state.has_cycles) {
    return false;
  }
  if (G.debug & (G_DEBUG_DEPSGRAPH_BUILD | G_DEBUG_DEPSGRAPH_TIME)) {
    /* Keep the debug output of the full build. */
    return false;
  }
  if (G.debug_value == 799) {
    /* Transitive reduction of the full build. */
    return false;
  }
  if (graph.mode != DAG_EVAL_VIEWPORT || graph.is_render_pipeline_depsgraph) {
    return false;
  }
  const Scene *scene = graph.scene;
  if (scene->set != nullptr || scene->rigidbody_world != nullptr) {
    return false;
  }
  /* The full build re-creates these caches. */
  if (graph.light_linking_cache.has_light_linking()) {
    return false;
  }
  if (graph.physics_relations_effector != nullptr) {
    return false;
  }
  for (int i = 0; i < DEG_PHYSICS_COLLISION_NUM; i++) {
    if (graph.physics_relations_collision[i] != nullptr) {
      return false;
    }
  }
  Vector<const void *> scene_inputs;
  scene_inputs_get(graph, scene_inputs);
  if (scene_inputs.as_span() != state.scene_inputs.as_span()) {
    return false;
  }
  return true;
}

static void modifier_id_walk(void *user_data,
                             Object * /*object*/,
                             ID **idpoin,
                             LibraryForeachIDCallbackFlag /*cb_flag*/)
{
  if (*idpoin != nullptr) {
    *static_cast<bool *>(user_data) = true;
  }
}

static bool is_modifier_supported(Object *object, ModifierData *md)
{
  if (ELEM(md->type,
           eModifierType_Softbody,
           eModifierType_ParticleSystem,
           eModifierType_ParticleInstance,
           eModifierType_Cloth,
           eModifierType_Collision,
           eModifierType_Surface,
           eModifierType_DynamicPaint,
           eModifierType_Fluid))
  {
    return false;
  }
  const ModifierTypeInfo *mti = BKE_modifier_get_info(ModifierType(md->type));
  if (mti == nullptr) {
    return false;
  }
  if (mti->foreach_ID_link != nullptr) {
    bool uses_id = false;
    mti->foreach_ID_link(md, object, modifier_id_walk, &uses_id);
    if (uses_id) {
      return false;
    }
  }
  return true;
}

static bool is_existing_base_object(const Depsgraph &graph, const Object *object)
{
  const IDNode *id_node = graph.find_id_node(&object->id);
  return id_node != nullptr && !id_node->is_new_in_incremental_build &&
         id_node->linked_state == DEG_ID_LINKED_DIRECTLY && id_node->has_base &&
         id_node->is_visible_on_build && object->instance_collection == nullptr &&
         (object->transflag & OB_DUPLI) == 0;
}

/* Objects whose nodes and relations only depend on new data-blocks, or on existing ones which the
 * full build would have created before them, and which do not change any existing node. */
static bool is_new_object_supported(const Depsgraph &graph,
                                    Object *object,
                                    const Set<const Object *> &new_objects)
{
  if (!ELEM(object->type,
            OB_MESH,
            OB_CURVES_LEGACY,
            OB_SURF,
            OB_FONT,
            OB_EMPTY,
            OB_LAMP,
            OB_CAMERA,
            OB_POINTCLOUD))
  {
    return false;
  }
  if (object->mode != OB_MODE_OBJECT || ID_IS_LINKED(object) || ID_IS_OVERRIDE_LIBRARY(object)) {
    return false;
  }
  if (object == graph.scene->camera) {
    return false;
  }
  if (object->adt != nullptr || (object->data != nullptr &&
                                 BKE_animdata_from_id(static_cast<ID *>(object->data)) != nullptr))
  {
    return false;
  }
  if (BKE_key_from_object(object) != nullptr) {
    return false;
  }
  if (!BLI_listbase_is_empty(&object->constraints) ||
      !BLI_listbase_is_empty(&object->particlesystem) ||
      !BLI_listbase_is_empty(&object->shader_fx) ||
      !BLI_listbase_is_empty(&object->greasepencil_modifiers))
  {
    return false;
  }
  if (object->pd != nullptr || object->soft != nullptr || object->rigidbody_object != nullptr ||
      object->rigidbody_constraint != nullptr || object->light_linking != nullptr ||
      object->instance_collection != nullptr || (object->transflag & OB_DUPLI) != 0)
  {
    return false;
  }
  for (ModifierData &md : object->modifiers) {
    if (!is_modifier_supported(object, &md)) {
      return false;
    }
  }
  if (object->parent != nullptr && !new_objects.contains(object->parent) &&
      !is_existing_base_object(graph, object->parent))
  {
    return false;
  }
  /* Collections which are fully expanded in the graph (for example instanced ones) depend on all
   * their objects. */
  auto is_collection_supported = [&](Collection *collection) {
    if (!BKE_collection_has_object(collection, object)) {
      return true;
    }
    const IDNode *id_node = graph.find_id_node(&collection->id);
    return id_node == nullptr || !id_node->is_collection_fully_expanded;
  };
  if (!is_collection_supported(graph.scene->master_collection)) {
    return false;
  }
  for (Collection &collection : graph.bmain->collections) {
    if (!is_collection_supported(&collection)) {
      return false;
    }
  }
  return true;
}

/* Get objects of the bases which are to be added to the graph. */
static bool get_new_base_objects(Depsgraph &graph,
                                 DepsgraphNodeBuilder &node_builder,
                                 Vector<Object *> &r_new_objects)
{
  const Depsgraph::IncrementalBuildState &state = graph.incremental_build_state;
  Main *bmain = graph.bmain;
  Scene *scene = graph.scene;
  ViewLayer *view_layer = graph.view_layer;
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  int64_t base_index = 0;
  for (Base &base : *BKE_view_layer_object_bases_get(view_layer)) {
    if (!node_builder.need_pull_base_into_graph(&base)) {
      continue;
    }
    Object *object = base.object;
    if (base_index < state.base_objects.size()) {
      const std::pair<const Object *, uint> &existing = state.base_objects[base_index];
      if (existing.first != object || existing.second != object->id.session_uid) {
        return false;
      }
    }
    else {
      if (graph.find_id_node(&object->id) != nullptr) {
        return false;
      }
      r_new_objects.append(object);
    }
    base_index++;
  }
  if (base_index < state.base_objects.size()) {
    return false;
  }
  Set<const Object *> new_objects_set;
  for (const Object *object : r_new_objects) {
    new_objects_set.add(object);
  }
  for (Object *object : r_new_objects) {
    if (!is_new_object_supported(graph, object, new_objects_set)) {
      return false;
    }
  }
  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Build
 * \{ */

/* State of an existing ID node which the incremental build is not supposed to change. */
struct IDNodeSnapshot {
  uint32_t eval_flags;
  DEGCustomDataMeshMasks customdata_masks;
  eDepsNode_LinkedState_Type linked_state;
  bool is_visible_on_build;
  bool is_collection_fully_expanded;
  bool has_base;
  int64_t components_num;

  explicit IDNodeSnapshot(const IDNode &id_node)
      : eval_flags(id_node.eval_flags),
        customdata_masks(id_node.customdata_masks),
        linked_state(id_node.linked_state),
        is_visible_on_build(id_node.is_visible_on_build),
        is_collection_fully_expanded(id_node.is_collection_fully_expanded),
        has_base(id_node.has_base),
        components_num(id_node.components.size())
  {
  }

  bool matches(const IDNode &id_node) const
  {
    return eval_flags == id_node.eval_flags && customdata_masks == id_node.customdata_masks &&
           linked_state == id_node.linked_state &&
           is_visible_on_build == id_node.is_visible_on_build &&
           is_collection_fully_expanded == id_node.is_collection_fully_expanded &&
           has_base == id_node.has_base && components_num == id_node.components.size();
  }

  void restore(IDNode &id_node) const
  {
    id_node.eval_flags = eval_flags;
    id_node.customdata_masks = customdata_masks;
    id_node.linked_state = linked_state;
    id_node.is_visible_on_build = is_visible_on_build;
    id_node.is_collection_fully_expanded = is_collection_fully_expanded;
    id_node.has_base = has_base;
  }
};

/* Check that relations between the new operations do not form a cycle (cycles which involve
 * existing operations are not possible since there are no relations from new operations to the
 * existing ones). */
static bool new_operations_have_cycles(Span<OperationNode *> new_operations)
{
  enum { NOT_VISITED = 0, IN_STACK = 1, VISITED = 2 };
  for (OperationNode *op_node : new_operations) {
    op_node->custom_flags = NOT_VISITED;
  }
  Vector<std::pair<OperationNode *, int64_t>> stack;
  for (OperationNode *root : new_operations) {
    if (root->custom_flags != NOT_VISITED) {
      continue;
    }
    root->custom_flags = IN_STACK;
    stack.append({root, 0});
    while (!stack.is_empty()) {
      auto &[op_node, next_link] = stack.last();
      if (next_link == op_node->outlinks.size()) {
        op_node->custom_flags = VISITED;
        stack.pop_last();
        continue;
      }
      const Relation *rel = op_node->outlinks[next_link++];
      if (rel->to->type != NodeType::OPERATION) {
        continue;
      }
      OperationNode *op_to = static_cast<OperationNode *>(rel->to);
      if (op_to->custom_flags == IN_STACK) {
        return true;
      }
      if (op_to->custom_flags == NOT_VISITED) {
        op_to->custom_flags = IN_STACK;
        stack.append({op_to, 0});
      }
    }
  }
  return false;
}

/* Bring the runtime state of an existing node to the state of a node created by a full build. */
static void reset_existing_id_node(const Depsgraph &graph, IDNode &id_node)
{
  /* Values a full build stores as previous state, see #DepsgraphNodeBuilder::begin_build(). */
  id_node.previous_eval_flags = id_node.eval_flags;
  id_node.previous_customdata_masks = id_node.customdata_masks;
  id_node.previously_visible_components_mask = id_node.visible_components_mask;
  /* Values of a newly created node, see #IDNode::init(). */
  id_node.is_enabled_on_eval = true;
  id_node.is_user_modified = false;
  id_node.is_cow_explicitly_tagged = false;
  id_node.id_cow_recalc_backup = 0;

  for (ComponentNode *comp_node : id_node.components.values()) {
    for (OperationNode *op_node : comp_node->operations) {
      /* Operations of a full build only keep the "needs update" tag, the entry tags are restored
       * as user edits. See #DepsgraphNodeBuilder::tag_previously_tagged_nodes(). */
      const int needs_update = op_node->flag & DEPSOP_FLAG_NEEDS_UPDATE;
      op_node->flag &= ~DEPSOP_FLAG_CLEAR_ON_EVAL;
      op_node->flag |= needs_update;
    }
  }

  /* Mute state of the modifiers is set from the original object by the full build, see
   * #DepsgraphNodeBuilder::build_object_modifiers(). */
  if (id_node.id_type == ID_OB) {
    const Object *object = reinterpret_cast<const Object *>(id_node.id_orig);
    if (!BLI_listbase_is_empty(&object->modifiers)) {
      const ModifierMode modifier_mode = (graph.mode == DAG_EVAL_VIEWPORT) ?
                                             eModifierMode_Realtime :
                                             eModifierMode_Render;
      ComponentNode *geometry_component = id_node.find_component(NodeType::GEOMETRY);
      if (geometry_component != nullptr) {
        for (const ModifierData &md : object->modifiers) {
          OperationNode *modifier_node = geometry_component->find_operation(
              OperationCode::MODIFIER, md.name);
          if (modifier_node == nullptr) {
            continue;
          }
          SET_FLAG_FROM_TEST(
              modifier_node->flag, (md.mode & modifier_mode) == 0, DEPSOP_FLAG_MUTE);
        }
      }
    }
  }
}

static bool verify_incremental_build(Depsgraph *graph);

static bool fallback_to_full_build(const char *reason)
{
  if (G.debug_value == DEBUG_VALUE_VERIFY_INCREMENTAL_BUILD) {
    printf("DEG incremental build skipped: %s\n", reason);
  }
  return false;
}

bool deg_graph_build_incremental(Depsgraph *graph)
{
  if (!is_graph_supported(*graph)) {
    return fallback_to_full_build("graph");
  }
  Depsgraph::IncrementalBuildState &state = graph->incremental_build_state;
  Main *bmain = graph->bmain;
  Scene *scene = graph->scene;
  ViewLayer *view_layer = graph->view_layer;

  DepsgraphBuilderCache builder_cache;
  DepsgraphNodeBuilder node_builder(bmain, graph, &builder_cache);
  DepsgraphRelationBuilder relation_builder(bmain, graph, &builder_cache);

  Vector<Object *> new_objects;
  if (!get_new_base_objects(*graph, node_builder, new_objects)) {
    return fallback_to_full_build("bases");
  }

  /* The full build does not re-use evaluated copies which are not expanded yet. */
  for (const IDNode *id_node : graph->id_nodes) {
    if (deg_eval_copy_is_needed(id_node->id_type) && id_node->id_orig != id_node->id_cow &&
        !deg_eval_copy_is_expanded(id_node->id_cow))
    {
      return fallback_to_full_build("evaluated copy");
    }
  }

  const int64_t id_nodes_num = graph->id_nodes.size();
  const int64_t operations_num = graph->operations.size();
  Vector<IDNodeSnapshot> snapshots;
  snapshots.reserve(id_nodes_num);
  for (const IDNode *id_node : graph->id_nodes) {
    snapshots.append(IDNodeSnapshot(*id_node));
  }

  state.is_building = true;
  state.is_build_failed = false;

  /* Nodes. */
  node_builder.begin_build_incremental(scene, view_layer);
  const int64_t first_new_base_index = state.base_objects.size();
  for (const int64_t i : new_objects.index_range()) {
    node_builder.build_view_layer_base_incremental(int(first_new_base_index + i), new_objects[i]);
  }
  bool is_success = !node_builder.is_incremental_build_failed() && !state.is_build_failed;
  if (is_success) {
    /* Existing nodes the new ones depend on are to be created before the new ones by a full
     * build, otherwise the order of nodes would be different. */
    for (const ID *id : node_builder.get_incremental_build_prebuilt_ids()) {
      if (state.ids_after_bases.contains(id)) {
        is_success = false;
        break;
      }
    }
  }

  /* Relations. */
  if (is_success) {
    relation_builder.begin_build_incremental(scene);
    for (Object *object : new_objects) {
      relation_builder.build_view_layer_base_incremental(object);
    }
    relation_builder.build_layer_collections_incremental(view_layer, new_objects);
    for (int64_t i = id_nodes_num; i < graph->id_nodes.size(); i++) {
      relation_builder.build_copy_on_write_relations(graph->id_nodes[i]);
    }
    for (int64_t i = id_nodes_num; i < graph->id_nodes.size(); i++) {
      relation_builder.build_driver_relations(graph->id_nodes[i]);
    }
    is_success = !state.is_build_failed && !node_builder.is_incremental_build_failed();
  }
  state.is_building = false;

  if (is_success) {
    for (const int64_t i : snapshots.index_range()) {
      if (!snapshots[i].matches(*graph->id_nodes[i])) {
        is_success = false;
        break;
      }
    }
  }
  if (is_success) {
    if (graph->light_linking_cache.has_light_linking() ||
        graph->physics_relations_effector != nullptr)
    {
      is_success = false;
    }
    for (int i = 0; i < DEG_PHYSICS_COLLISION_NUM; i++) {
      if (graph->physics_relations_collision[i] != nullptr) {
        is_success = false;
      }
    }
  }
  if (is_success) {
    is_success = !new_operations_have_cycles(
        graph->operations.as_span().drop_front(operations_num));
  }

  if (!is_success) {
    /* The graph is fully re-built, which takes the previous state from the existing nodes. */
    for (const int64_t i : snapshots.index_range()) {
      snapshots[i].restore(*graph->id_nodes[i]);
    }
    for (int64_t i = id_nodes_num; i < graph->id_nodes.size(); i++) {
      graph->id_nodes[i]->is_new_in_incremental_build = false;
    }
    return fallback_to_full_build("build");
  }

  const Vector<OperationNode *> new_operations(
      graph->operations.as_span().drop_front(operations_num));

  /* Move the new nodes to where the full build creates them. */
  std::rotate(graph->id_nodes.begin() + state.id_nodes_num_after_bases,
              graph->id_nodes.begin() + id_nodes_num,
              graph->id_nodes.end());
  std::rotate(graph->operations.begin() + state.operations_num_after_bases,
              graph->operations.begin() + operations_num,
              graph->operations.end());

  /* Runtime state of the existing nodes. */
  for (IDNode *id_node : graph->id_nodes) {
    if (!id_node->is_new_in_incremental_build) {
      reset_existing_id_node(*graph, *id_node);
    }
  }
  Vector<OperationNode *> entry_tags(graph->entry_tags.begin(), graph->entry_tags.end());
  for (OperationNode *op_node : entry_tags) {
    op_node->tag_update(graph, DEG_UPDATE_SOURCE_USER_EDIT);
  }
  graph->time_source->tagged_for_update = false;
  node_builder.end_build_incremental();

  /* Same as #AbstractBuilderPipeline::build_step_finalize(), the cycle detection is done above.
   * Only the new operations are checked for being unused no-ops, see
   * #deg_graph_remove_unused_noops(). */
  deg_graph_build_finalize(bmain, graph, new_operations);
  DEG_graph_tag_on_visible_update(reinterpret_cast<blender::Depsgraph *>(graph), false);

  const int64_t new_id_nodes_num = graph->id_nodes.size() - id_nodes_num;
  for (int64_t i = 0; i < new_id_nodes_num; i++) {
    graph->id_nodes[state.id_nodes_num_after_bases + i]->is_new_in_incremental_build = false;
  }
  for (Object *object : new_objects) {
    state.base_objects.append({object, object->id.session_uid});
  }
  state.id_nodes_num_after_bases += new_id_nodes_num;
  state.operations_num_after_bases += graph->operations.size() - operations_num;
  graph->need_update_relations = false;

  if (G.debug_value == DEBUG_VALUE_VERIFY_INCREMENTAL_BUILD) {
    verify_incremental_build(graph);
  }
  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Verification
 *
 * Compare the graph with a full build of the same view layer.
 * \{ */

static std::string operation_description(const OperationNode &op_node)
{
  const int flag = op_node.flag &
                   (DEPSOP_FLAG_PINNED | DEPSOP_FLAG_AFFECTS_VISIBILITY | DEPSOP_FLAG_MUTE);
  std::string result = op_node.full_identifier() + " flag=" + std::to_string(flag) + " out:";
  Vector<std::string> outlinks;
  for (const Relation *rel : op_node.outlinks) {
    std::string to = (rel->to->type == NodeType::OPERATION) ?
                         static_cast<const OperationNode *>(rel->to)->full_identifier() :
                         rel->to->identifier();
    outlinks.append(to + "|" + rel->name + "|" + std::to_string(rel->flag));
  }
  std::sort(outlinks.begin(), outlinks.end());
  for (const std::string &str : outlinks) {
    result += " " + str;
  }
  return result;
}

static std::string id_node_description(const IDNode &id_node)
{
  std::string result = std::string(id_node.id_orig->name) +
                       " linked=" + std::to_string(int(id_node.linked_state)) +
                       " visible=" + std::to_string(id_node.is_visible_on_build) +
                       " base=" + std::to_string(id_node.has_base) +
                       " expanded=" + std::to_string(id_node.is_collection_fully_expanded) +
                       " eval_flags=" + std::to_string(id_node.eval_flags) +
                       " mask=" + std::to_string(id_node.visible_components_mask);
  Vector<std::string> components;
  for (const ComponentNode *comp_node : id_node.components.values()) {
    std::string str = comp_node->identifier() +
                      " affects=" + std::to_string(comp_node->affects_visible_id) +
                      " possibly=" + std::to_string(comp_node->possibly_affects_visible_id);
    Vector<std::string> operations;
    for (const OperationNode *op_node : comp_node->operations) {
      operations.append(operation_description(*op_node));
    }
    std::sort(operations.begin(), operations.end());
    for (const std::string &op_str : operations) {
      str += "\n    " + op_str;
    }
    components.append(str);
  }
  std::sort(components.begin(), components.end());
  for (const std::string &str : components) {
    result += "\n  " + str;
  }
  return result;
}

static bool verify_incremental_build(Depsgraph *graph)
{
  blender::Depsgraph *reference_graph = DEG_graph_new(
      graph->bmain, graph->scene, graph->view_layer, graph->mode);
  DEG_graph_build_from_view_layer(reference_graph);
  const Depsgraph *reference = reinterpret_cast<const Depsgraph *>(reference_graph);

  int mismatches = 0;
  auto report = [&](const std::string &what, const std::string &a, const std::string &b) {
    if (mismatches++ < 5) {
      printf("DEG incremental build MISMATCH %s\n--- incremental:\n%s\n--- full:\n%s\n",
             what.c_str(),
             a.c_str(),
             b.c_str());
    }
  };
  if (graph->id_nodes.size() != reference->id_nodes.size()) {
    report("ID nodes number",
           std::to_string(graph->id_nodes.size()),
           std::to_string(reference->id_nodes.size()));
  }
  for (int64_t i = 0; i < std::min(graph->id_nodes.size(), reference->id_nodes.size()); i++) {
    const std::string a = id_node_description(*graph->id_nodes[i]);
    const std::string b = id_node_description(*reference->id_nodes[i]);
    if (a != b) {
      report("ID node " + std::to_string(i), a, b);
    }
  }
  if (graph->operations.size() != reference->operations.size()) {
    report("operations number",
           std::to_string(graph->operations.size()),
           std::to_string(reference->operations.size()));
  }
  for (int64_t i = 0; i < std::min(graph->operations.size(), reference->operations.size()); i++) {
    const std::string a = graph->operations[i]->full_identifier();
    const std::string b = reference->operations[i]->full_identifier();
    if (a != b) {
      report("operation " + std::to_string(i), a, b);
    }
  }
  printf("DEG incremental build %s: %d ID nodes, %d operations\n",
         mismatches ? "MISMATCH" : "OK",
         int(graph->id_nodes.size()),
         int(graph->operations.size()));
  DEG_graph_free(reference_graph);
  return mismatches == 0;
}

/** \} */

}  // namespace blender::deg

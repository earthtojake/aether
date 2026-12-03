/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The primary purpose of this API is to avoid unnecessary mesh conversion for the final
 * output of a modified mesh.
 *
 * This API handles the case when the modifier stack outputs a mesh which does not have
 * #Mesh data (#Mesh::faces(), corner verts, corner edges, edges, etc).
 * Currently this is used so the resulting mesh can have #BMEditMesh data,
 * postponing the converting until it's needed or avoiding conversion entirely
 * which can be an expensive operation.
 * Once converted, the meshes type changes to #ME_WRAPPER_TYPE_MDATA,
 * although the edit mesh is not cleared.
 *
 * This API exposes functions that abstract over the different kinds of internal data,
 * as well as supporting converting the mesh into regular mesh.
 */

#include <xxhash.h>

#include "BLI_hash.hh"
#include "BLI_math_matrix.h"
#include "BLI_math_vector.h"
#include "BLI_string.h"
#include "BLI_task.hh"
#include "BLI_utildefines.h"

#include "DNA_meshdata_types.h"
#include "DNA_object_types.h"

#include "BKE_attribute.hh"
#include "BKE_attribute_storage.hh"
#include "BKE_customdata.hh"
#include "BKE_editmesh.hh"
#include "BKE_editmesh_cache.hh"
#include "BKE_lib_id.hh"
#include "BKE_mesh.hh"
#include "BKE_mesh_runtime.hh"
#include "BKE_mesh_wrapper.hh"
#include "BKE_modifier.hh"
#include "BKE_subdiv.hh"
#include "BKE_subdiv_mesh.hh"
#include "BKE_subdiv_modifier.hh"

namespace blender {

Mesh *BKE_mesh_wrapper_from_editmesh(std::shared_ptr<BMEditMesh> em,
                                     const CustomData_MeshMasks *cd_mask_extra,
                                     const Mesh *me_settings)
{
  Mesh *mesh = BKE_id_new_nomain<Mesh>(nullptr);
  BKE_mesh_copy_parameters_for_eval(mesh, me_settings);
  BKE_mesh_runtime_ensure_edit_data(mesh);

  mesh->runtime->wrapper_type = ME_WRAPPER_TYPE_BMESH;
  if (cd_mask_extra) {
    mesh->runtime->cd_mask_extra = *cd_mask_extra;
  }

  /* Use edit-mesh directly where possible. */
  mesh->runtime->is_original_bmesh = true;

  /* Until the mesh is modified destructively it can be considered "deformed". */
  mesh->runtime->deformed_only = true;

  mesh->runtime->edit_mesh = std::move(em);

  /* Make sure we crash if these are ever used. */
#ifndef NDEBUG
  mesh->verts_num = INT_MAX;
  mesh->edges_num = INT_MAX;
  mesh->faces_num = INT_MAX;
  mesh->corners_num = INT_MAX;
#else
  mesh->verts_num = 0;
  mesh->edges_num = 0;
  mesh->faces_num = 0;
  mesh->corners_num = 0;
#endif

  return mesh;
}

void BKE_mesh_wrapper_ensure_mdata(Mesh *mesh)
{
  if (mesh->runtime->wrapper_type == ME_WRAPPER_TYPE_MDATA) {
    return;
  }

  /* Double checked lock. */
  std::lock_guard lock{mesh->runtime->eval_mutex};
  if (mesh->runtime->wrapper_type == ME_WRAPPER_TYPE_MDATA) {
    return;
  }

  /* Must isolate multithreaded tasks while holding a mutex lock. */
  threading::isolate_task([&]() {
    if (mesh->runtime->wrapper_type == ME_WRAPPER_TYPE_BMESH) {
      mesh->verts_num = 0;
      mesh->edges_num = 0;
      mesh->faces_num = 0;
      mesh->corners_num = 0;

      BLI_assert(mesh->runtime->edit_mesh != nullptr);
      BLI_assert(mesh->runtime->edit_data != nullptr);

      BMEditMesh *em = mesh->runtime->edit_mesh.get();
      BM_mesh_bm_to_me_for_eval(*em->bm, *mesh, &mesh->runtime->cd_mask_extra);

      /* Adding original index layers here assumes that all BMesh Mesh wrappers are created from
       * original edit mode meshes (the only case where adding original indices makes sense).
       * If that assumption is broken, the layers might be incorrect because they might not
       * actually be "original".
       *
       * There is also a performance aspect, where this also assumes that original indices are
       * always needed when converting a BMesh to a mesh with the mesh wrapper system. That might
       * be wrong, but it's not harmful. */
      BKE_mesh_ensure_default_orig_index_customdata_no_check(mesh);

      bke::EditMeshData &edit_data = *mesh->runtime->edit_data;
      if (!edit_data.vert_positions.is_empty()) {
        mesh->vert_positions_for_write().copy_from(edit_data.vert_positions);
        mesh->runtime->is_original_bmesh = false;
      }

      mesh->runtime->edit_data.reset();
    }
    else if (mesh->runtime->wrapper_type == ME_WRAPPER_TYPE_SUBD) {
      BLI_assert(!"Should not be converting subd wrapper to mdata wrapper");
    }

    /* Keep type assignment last, so that read-only access only uses the mdata code paths after all
     * the underlying data has been initialized. */
    mesh->runtime->wrapper_type = ME_WRAPPER_TYPE_MDATA;
  });
}

/* -------------------------------------------------------------------- */
/** \name Mesh Coordinate Access
 * \{ */

Span<float3> BKE_mesh_wrapper_vert_coords(const Mesh *mesh)
{
  switch (mesh->runtime->wrapper_type) {
    case ME_WRAPPER_TYPE_BMESH:
      return mesh->runtime->edit_data->vert_positions;
    case ME_WRAPPER_TYPE_MDATA:
    case ME_WRAPPER_TYPE_SUBD:
      return mesh->vert_positions();
  }
  BLI_assert_unreachable();
  return {};
}

Span<float3> BKE_mesh_wrapper_face_normals(Mesh *mesh)
{
  switch (mesh->runtime->wrapper_type) {
    case ME_WRAPPER_TYPE_BMESH:
      return BKE_editmesh_cache_ensure_face_normals(*mesh->runtime->edit_mesh,
                                                    *mesh->runtime->edit_data);
    case ME_WRAPPER_TYPE_MDATA:
    case ME_WRAPPER_TYPE_SUBD:
      return mesh->face_normals();
  }
  BLI_assert_unreachable();
  return {};
}

void BKE_mesh_wrapper_tag_positions_changed(Mesh *mesh)
{
  switch (mesh->runtime->wrapper_type) {
    case ME_WRAPPER_TYPE_BMESH:
      if (bke::EditMeshData *edit_data = mesh->runtime->edit_data.get()) {
        edit_data->vert_normals = {};
        edit_data->face_centers = {};
        edit_data->face_normals = {};
      }
      break;
    case ME_WRAPPER_TYPE_MDATA:
    case ME_WRAPPER_TYPE_SUBD:
      mesh->tag_positions_changed();
      break;
  }
}

void BKE_mesh_wrapper_vert_coords_copy(const Mesh *mesh, MutableSpan<float3> positions)
{
  switch (mesh->runtime->wrapper_type) {
    case ME_WRAPPER_TYPE_BMESH: {
      BMesh *bm = mesh->runtime->edit_mesh->bm;
      const bke::EditMeshData &edit_data = *mesh->runtime->edit_data;
      if (!edit_data.vert_positions.is_empty()) {
        positions.copy_from(edit_data.vert_positions);
      }
      else {
        BMIter iter;
        BMVert *v;
        int i;
        BM_ITER_MESH_INDEX (v, &iter, bm, BM_VERTS_OF_MESH, i) {
          copy_v3_v3(positions[i], v->co);
        }
      }
      return;
    }
    case ME_WRAPPER_TYPE_MDATA:
    case ME_WRAPPER_TYPE_SUBD: {
      positions.copy_from(mesh->vert_positions());
      return;
    }
  }
  BLI_assert_unreachable();
}

void BKE_mesh_wrapper_vert_coords_copy_with_mat4(const Mesh *mesh,
                                                 float (*vert_coords)[3],
                                                 int vert_coords_len,
                                                 const float mat[4][4])
{
  switch (mesh->runtime->wrapper_type) {
    case ME_WRAPPER_TYPE_BMESH: {
      BMesh *bm = mesh->runtime->edit_mesh->bm;
      BLI_assert(vert_coords_len == bm->totvert);
      const bke::EditMeshData &edit_data = *mesh->runtime->edit_data;
      if (!edit_data.vert_positions.is_empty()) {
        for (int i = 0; i < vert_coords_len; i++) {
          mul_v3_m4v3(vert_coords[i], mat, edit_data.vert_positions[i]);
        }
      }
      else {
        BMIter iter;
        BMVert *v;
        int i;
        BM_ITER_MESH_INDEX (v, &iter, bm, BM_VERTS_OF_MESH, i) {
          mul_v3_m4v3(vert_coords[i], mat, v->co);
        }
      }
      return;
    }
    case ME_WRAPPER_TYPE_MDATA:
    case ME_WRAPPER_TYPE_SUBD: {
      BLI_assert(vert_coords_len == mesh->verts_num);
      const Span<float3> positions = mesh->vert_positions();
      for (int i = 0; i < vert_coords_len; i++) {
        mul_v3_m4v3(vert_coords[i], mat, positions[i]);
      }
      return;
    }
  }
  BLI_assert_unreachable();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Mesh Array Length Access
 * \{ */

int BKE_mesh_wrapper_vert_len(const Mesh *mesh)
{
  switch (mesh->runtime->wrapper_type) {
    case ME_WRAPPER_TYPE_BMESH:
      return mesh->runtime->edit_mesh->bm->totvert;
    case ME_WRAPPER_TYPE_MDATA:
    case ME_WRAPPER_TYPE_SUBD:
      return mesh->verts_num;
  }
  BLI_assert_unreachable();
  return -1;
}

int BKE_mesh_wrapper_edge_len(const Mesh *mesh)
{
  switch (mesh->runtime->wrapper_type) {
    case ME_WRAPPER_TYPE_BMESH:
      return mesh->runtime->edit_mesh->bm->totedge;
    case ME_WRAPPER_TYPE_MDATA:
    case ME_WRAPPER_TYPE_SUBD:
      return mesh->edges_num;
  }
  BLI_assert_unreachable();
  return -1;
}

int BKE_mesh_wrapper_loop_len(const Mesh *mesh)
{
  switch (mesh->runtime->wrapper_type) {
    case ME_WRAPPER_TYPE_BMESH:
      return mesh->runtime->edit_mesh->bm->totloop;
    case ME_WRAPPER_TYPE_MDATA:
    case ME_WRAPPER_TYPE_SUBD:
      return mesh->corners_num;
  }
  BLI_assert_unreachable();
  return -1;
}

int BKE_mesh_wrapper_face_len(const Mesh *mesh)
{
  switch (mesh->runtime->wrapper_type) {
    case ME_WRAPPER_TYPE_BMESH:
      return mesh->runtime->edit_mesh->bm->totface;
    case ME_WRAPPER_TYPE_MDATA:
    case ME_WRAPPER_TYPE_SUBD:
      return mesh->faces_num;
  }
  BLI_assert_unreachable();
  return -1;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name CPU Subdivision Evaluation
 * \{ */

static Mesh *mesh_wrapper_ensure_subdivision(Mesh *mesh)
{
  using namespace blender::bke;
  SubsurfRuntimeData *runtime_data = mesh->runtime->subsurf_runtime_data;
  if (runtime_data->settings.level == 0) {
    mesh->runtime->wrapper_type = ME_WRAPPER_TYPE_SUBD;
    return mesh;
  }

  /* Initialize the settings before ensuring the descriptor as this is checked to decide whether
   * subdivision is needed at all, and checking the descriptor status might involve checking if the
   * data is out-of-date, which is a very expensive operation. */
  subdiv::ToMeshSettings mesh_settings;
  mesh_settings.resolution = runtime_data->resolution;
  mesh_settings.use_optimal_display = runtime_data->use_optimal_display;

  if (mesh_settings.resolution < 3) {
    mesh->runtime->wrapper_type = ME_WRAPPER_TYPE_SUBD;
    return mesh;
  }

  subdiv::Subdiv *subdiv = BKE_subsurf_modifier_subdiv_descriptor_ensure(
      runtime_data, mesh, false);
  if (subdiv == nullptr) {
    /* Happens on bad topology, but also on empty input mesh. */
    mesh->runtime->wrapper_type = ME_WRAPPER_TYPE_SUBD;
    return mesh;
  }
  const bool use_clnors = runtime_data->use_loop_normals;
  if (use_clnors) {
    /* If custom normals are present and the option is turned on calculate the split
     * normals and clear flag so the normals get interpolated to the result mesh. */
    void *data = CustomData_add_layer(
        &mesh->corner_data, CD_NORMAL, CD_CONSTRUCT, mesh->corners_num);
    memcpy(data, mesh->corner_normals().data(), mesh->corner_normals().size_in_bytes());
  }

  Mesh *subdiv_mesh = subdiv::subdiv_to_mesh(subdiv, &mesh_settings, mesh);

  if (use_clnors) {
    mesh_set_custom_normals_normalized(
        *subdiv_mesh,
        {static_cast<float3 *>(CustomData_get_layer_for_write(
             &subdiv_mesh->corner_data, CD_NORMAL, subdiv_mesh->corners_num)),
         subdiv_mesh->corners_num});
    CustomData_free_layers(&subdiv_mesh->corner_data, CD_NORMAL);
  }

  if (!ELEM(subdiv, runtime_data->subdiv_cpu, runtime_data->subdiv_gpu)) {
    subdiv::free(subdiv);
  }

  if (subdiv_mesh != mesh) {
    STRNCPY(subdiv_mesh->id.name, mesh->id.name);

    /* Make sure that drivers can target shapekey properties. See #mesh_build_data for details. */
    subdiv_mesh->key = mesh->key;

    if (mesh->runtime->mesh_eval != nullptr) {
      BKE_id_free(nullptr, mesh->runtime->mesh_eval);
    }
    mesh->runtime->mesh_eval = subdiv_mesh;
    mesh->runtime->wrapper_type = ME_WRAPPER_TYPE_SUBD;
    BLI_assert(mesh->runtime->mesh_eval != nullptr);
  }

  return mesh->runtime->mesh_eval;
}

Mesh *BKE_mesh_wrapper_ensure_subdivision(Mesh *mesh)
{
  if (mesh->runtime->subsurf_runtime_data == nullptr) {
    return mesh;
  }

  if (mesh->runtime->wrapper_type == ME_WRAPPER_TYPE_SUBD) {
    /* Subdiv evaluation might have been skipped, in which case the original mesh is ok. */
    return (mesh->runtime->mesh_eval) ? mesh->runtime->mesh_eval : mesh;
  }

  /* Double checked lock. */
  std::lock_guard lock{mesh->runtime->eval_mutex};
  if (mesh->runtime->wrapper_type == ME_WRAPPER_TYPE_SUBD) {
    return (mesh->runtime->mesh_eval) ? mesh->runtime->mesh_eval : mesh;
  }

  /* Must isolate multithreaded tasks while holding a mutex lock. */
  Mesh *result;
  threading::isolate_task([&]() { result = mesh_wrapper_ensure_subdivision(mesh); });
  return result;
}

const Mesh *BKE_mesh_wrapper_ensure_subdivision(const Mesh *mesh)
{
  /* This modifies the mesh, but it's lazy initialization protected by mutex lock
   * so still read-only access in a sense. */
  return BKE_mesh_wrapper_ensure_subdivision(const_cast<Mesh *>(mesh));
}

/* -------------------------------------------------------------------- */
/** \name Subdivision Cache
 * \{ */

static bool subdivision_runtime_data_equal(const SubsurfRuntimeData &a,
                                           const SubsurfRuntimeData &b)
{
  return bke::subdiv::settings_equal(&a.settings, &b.settings) &&
         a.settings.use_creases == b.settings.use_creases && a.resolution == b.resolution &&
         a.use_optimal_display == b.use_optimal_display &&
         a.use_loop_normals == b.use_loop_normals;
}

static bool deform_verts_equal(const MDeformVert *a, const MDeformVert *b, const int64_t size)
{
  for (const int64_t i : IndexRange(size)) {
    if (a[i].totweight != b[i].totweight || a[i].flag != b[i].flag) {
      return false;
    }
    if (a[i].totweight != 0 &&
        memcmp(a[i].dw, b[i].dw, sizeof(MDeformWeight) * size_t(a[i].totweight)) != 0)
    {
      return false;
    }
  }
  return true;
}

static bool custom_data_equal(const CustomData &a, const CustomData &b, const int64_t size)
{
  if (a.totlayer != b.totlayer) {
    return false;
  }
  for (const int i : IndexRange(a.totlayer)) {
    const CustomDataLayer &layer_a = a.layers[i];
    const CustomDataLayer &layer_b = b.layers[i];
    if (layer_a.type != layer_b.type || layer_a.flag != layer_b.flag ||
        layer_a.active != layer_b.active || layer_a.active_rnd != layer_b.active_rnd ||
        !STREQ(layer_a.name, layer_b.name))
    {
      return false;
    }
    if (layer_a.data == layer_b.data || size == 0) {
      continue;
    }
    if (layer_a.data == nullptr || layer_b.data == nullptr) {
      return false;
    }
    switch (layer_a.type) {
      case CD_MDEFORMVERT:
        if (!deform_verts_equal(static_cast<const MDeformVert *>(layer_a.data),
                                static_cast<const MDeformVert *>(layer_b.data),
                                size))
        {
          return false;
        }
        break;
      case CD_MDISPS:
      case CD_GRID_PAINT_MASK:
      case CD_BM_ELEM_PYPTR:
        /* Layers holding pointers to more data are only considered equal when shared. */
        return false;
      default:
        if (memcmp(layer_a.data,
                   layer_b.data,
                   size_t(CustomData_sizeof(layer_a.type)) * size_t(size)) != 0)
        {
          return false;
        }
        break;
    }
  }
  return true;
}

static bool attribute_storage_equal(const bke::AttributeStorage &a,
                                    const bke::AttributeStorage &b)
{
  if (a.count() != b.count()) {
    return false;
  }
  for (const int i : IndexRange(a.count())) {
    const bke::Attribute &attr_a = a.at_index(i);
    const bke::Attribute &attr_b = b.at_index(i);
    if (attr_a.name() != attr_b.name() || attr_a.domain() != attr_b.domain() ||
        attr_a.data_type() != attr_b.data_type() ||
        attr_a.storage_type() != attr_b.storage_type())
    {
      return false;
    }
    const CPPType &type = bke::attribute_type_to_cpp_type(attr_a.data_type());
    if (const auto *array_a = std::get_if<bke::Attribute::ArrayData>(&attr_a.data())) {
      const auto &array_b = std::get<bke::Attribute::ArrayData>(attr_b.data());
      if (array_a->size != array_b.size) {
        return false;
      }
      if (array_a->data != array_b.data &&
          memcmp(array_a->data, array_b.data, type.size * size_t(array_a->size)) != 0)
      {
        return false;
      }
    }
    else {
      const auto &single_a = std::get<bke::Attribute::SingleData>(attr_a.data());
      const auto &single_b = std::get<bke::Attribute::SingleData>(attr_b.data());
      if (single_a.value != single_b.value && memcmp(single_a.value, single_b.value, type.size))
      {
        return false;
      }
    }
  }
  return true;
}

static bool optional_strings_equal(const char *a, const char *b)
{
  return (a == nullptr || b == nullptr) ? a == b : STREQ(a, b);
}

/**
 * Whether #mesh_wrapper_ensure_subdivision gives the same result for both meshes, apart from the
 * mesh parameters that are copied from the input mesh in #share_subdivision_result.
 */
static bool subdivision_inputs_equal(const Mesh &a, const Mesh &b)
{
  if (!subdivision_runtime_data_equal(*a.runtime->subsurf_runtime_data,
                                      *b.runtime->subsurf_runtime_data))
  {
    return false;
  }
  if (a.verts_num != b.verts_num || a.edges_num != b.edges_num || a.faces_num != b.faces_num ||
      a.corners_num != b.corners_num || a.totface_legacy != 0 || b.totface_legacy != 0 ||
      a.fdata_legacy.totlayer != 0 || b.fdata_legacy.totlayer != 0)
  {
    return false;
  }
  if (a.face_offset_indices != b.face_offset_indices && a.face_offsets() != b.face_offsets()) {
    return false;
  }
  if (!custom_data_equal(a.vert_data, b.vert_data, a.verts_num) ||
      !custom_data_equal(a.edge_data, b.edge_data, a.edges_num) ||
      !custom_data_equal(a.face_data, b.face_data, a.faces_num) ||
      !custom_data_equal(a.corner_data, b.corner_data, a.corners_num))
  {
    return false;
  }
  if (!attribute_storage_equal(a.attribute_storage.wrap(), b.attribute_storage.wrap())) {
    return false;
  }
  if (!optional_strings_equal(a.active_color_attribute, b.active_color_attribute) ||
      !optional_strings_equal(a.default_color_attribute, b.default_color_attribute) ||
      !optional_strings_equal(a.active_uv_map_attribute, b.active_uv_map_attribute) ||
      !optional_strings_equal(a.default_uv_map_attribute, b.default_uv_map_attribute) ||
      !optional_strings_equal(a.stencil_uv_map_attribute, b.stencil_uv_map_attribute) ||
      !optional_strings_equal(a.clone_uv_map_attribute, b.clone_uv_map_attribute))
  {
    return false;
  }
  const bDeformGroup *group_a = static_cast<const bDeformGroup *>(a.vertex_group_names.first);
  const bDeformGroup *group_b = static_cast<const bDeformGroup *>(b.vertex_group_names.first);
  for (; group_a && group_b; group_a = group_a->next, group_b = group_b->next) {
    if (!STREQ(group_a->name, group_b->name) || group_a->flag != group_b->flag) {
      return false;
    }
  }
  return group_a == nullptr && group_b == nullptr;
}

static uint64_t subdivision_input_hash(const Mesh &mesh)
{
  const Span<float3> positions = mesh.vert_positions();
  const uint64_t positions_hash = XXH3_64bits(positions.data(), positions.size_in_bytes());
  return get_default_hash(positions_hash, mesh.edges_num, mesh.faces_num, mesh.corners_num);
}

/**
 * Give the mesh a copy of the subdivision result of the source mesh, which has the same input.
 * This mirrors #mesh_wrapper_ensure_subdivision: the parameters that #subdiv_to_mesh takes from
 * the input mesh and that are not compared by #subdivision_inputs_equal are taken from the mesh.
 */
static void share_subdivision_result(Mesh &mesh, const Mesh &source)
{
  Mesh *result = BKE_mesh_copy_for_eval(*source.runtime->mesh_eval);

  STRNCPY(result->id.name, mesh.id.name);
  BKE_mesh_copy_parameters(result, &mesh);
  MEM_SAFE_DELETE(result->mat);
  result->mat = MEM_dupalloc(mesh.mat);
  result->totcol = mesh.totcol;
  MEM_SAFE_DELETE(result->mselect);
  result->mselect = MEM_dupalloc(mesh.mselect);
  result->runtime->edit_mesh = mesh.runtime->edit_mesh;
  result->key = mesh.key;

  if (mesh.runtime->mesh_eval != nullptr) {
    BKE_id_free(nullptr, mesh.runtime->mesh_eval);
  }
  mesh.runtime->mesh_eval = result;
  mesh.runtime->wrapper_type = ME_WRAPPER_TYPE_SUBD;
}

Mesh *MeshSubdivisionCache::ensure_subdivision(Mesh *mesh)
{
  const SubsurfRuntimeData *runtime_data = mesh->runtime->subsurf_runtime_data;
  if (runtime_data == nullptr || runtime_data->use_loop_normals ||
      !ELEM(mesh->runtime->wrapper_type, ME_WRAPPER_TYPE_MDATA, ME_WRAPPER_TYPE_SUBD))
  {
    /* Custom normals add a layer to the input mesh during evaluation, don't share those. */
    return BKE_mesh_wrapper_ensure_subdivision(mesh);
  }

  Vector<Mesh *> &candidates = meshes_by_hash_.lookup_or_add_default(
      subdivision_input_hash(*mesh));

  bool shared = false;
  {
    std::lock_guard lock{mesh->runtime->eval_mutex};
    if (mesh->runtime->wrapper_type != ME_WRAPPER_TYPE_SUBD) {
      for (const Mesh *other : candidates) {
        if (other != mesh && subdivision_inputs_equal(*mesh, *other)) {
          share_subdivision_result(*mesh, *other);
          shared = true;
          shared_num_++;
          break;
        }
      }
    }
  }

  Mesh *result = BKE_mesh_wrapper_ensure_subdivision(mesh);

  /* Only actual subdivision results are shared, not meshes for which it was skipped. */
  if (!shared && result != mesh && result == mesh->runtime->mesh_eval &&
      !candidates.contains(mesh))
  {
    candidates.append(mesh);
  }
  return result;
}

/** \} */

/** \} */

}  // namespace blender

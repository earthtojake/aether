/* SPDX-FileCopyrightText: 2018 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup depsgraph
 */

#include "intern/builder/deg_builder_map.h"

#include "DNA_ID.h"

#include "intern/depsgraph.hh"
#include "intern/node/deg_node_id.hh"

namespace blender::deg {

bool BuilderMap::check_is_built(ID *id, int tag) const
{
  return (this->get_ID_tag(id) & tag) == tag;
}

void BuilderMap::tag_built(ID *id, int tag)
{
  id_tags_.lookup_or_add_cb(id, [&]() { return get_initial_ID_tag(id); }) |= tag;
}

bool BuilderMap::check_is_built_and_tag(ID *id, int tag)
{
  int &id_tag = id_tags_.lookup_or_add_cb(id, [&]() { return get_initial_ID_tag(id); });
  const bool result = (id_tag & tag) == tag;
  id_tag |= tag;
  return result;
}

int BuilderMap::get_ID_tag(ID *id) const
{
  if (const int *id_tag = id_tags_.lookup_ptr(id)) {
    return *id_tag;
  }
  if (prebuilt_graph_ != nullptr) {
    const IDNode *id_node = prebuilt_graph_->find_id_node(id);
    if (id_node != nullptr && !id_node->is_new_in_incremental_build) {
      return TAG_COMPLETE | TAG_COLLECTION_CHILDREN_HIERARCHY;
    }
  }
  return 0;
}

int BuilderMap::get_initial_ID_tag(ID *id)
{
  const int id_tag = get_ID_tag(id);
  if (id_tag != 0) {
    prebuilt_ids_used_.append(id);
  }
  return id_tag;
}

void BuilderMap::set_prebuilt_graph(const Depsgraph *graph)
{
  prebuilt_graph_ = graph;
}

Set<const ID *> BuilderMap::get_ids() const
{
  Set<const ID *> result;
  for (const ID *id : id_tags_.keys()) {
    result.add(id);
  }
  return result;
}

}  // namespace blender::deg

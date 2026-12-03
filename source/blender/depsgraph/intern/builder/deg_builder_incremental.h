/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup depsgraph
 *
 * Incremental update of the relations of a graph built from a view layer, for the case when new
 * objects are added to the end of the view layer.
 */

#pragma once

namespace blender::deg {

struct Depsgraph;

/**
 * Store the state which is needed for the incremental build, after a full build of the graph
 * from its view layer.
 */
void deg_graph_incremental_build_state_store(Depsgraph *graph);

/**
 * Bring the relations of the graph up to date by adding nodes and relations of the objects which
 * were added to the end of the view layer since the last build, without re-building the existing
 * nodes. Only done when the result is known to be the same as the one of a full build.
 *
 * \return true if the graph has been updated, false if it is to be fully re-built.
 */
bool deg_graph_build_incremental(Depsgraph *graph);

/* See #DEG_object_add_scope_begin(). */
bool deg_object_add_scope_begin(Depsgraph *graph);
void deg_object_add_scope_changes_done();
void deg_object_add_scope_end();
void deg_object_add_scope_data_changed();
void deg_object_add_scope_external_code_begin();
void deg_object_add_scope_external_code_end();
void deg_object_add_scope_on_relations_tag(const Depsgraph *graph);
void deg_object_add_scope_on_graph_free(const Depsgraph *graph);
bool deg_object_add_scope_allows_incremental_build(const Depsgraph *graph);

}  // namespace blender::deg

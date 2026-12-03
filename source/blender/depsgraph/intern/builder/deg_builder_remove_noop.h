/* SPDX-FileCopyrightText: 2020 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup depsgraph
 */

#pragma once

#include "BLI_span.hh"

namespace blender::deg {

struct Depsgraph;
struct OperationNode;

/* Remove all no-op nodes that have zero outgoing relations. */
void deg_graph_remove_unused_noops(Depsgraph *graph);
/**
 * Same as above, but only for the given operations. Used when operations are added to a graph in
 * which the unused no-ops were already removed: removing them again is not a no-op, since
 * relations to the no-ops which became unused by the previous removal would be removed.
 */
void deg_graph_remove_unused_noops(Depsgraph *graph, Span<OperationNode *> operations);

}  // namespace blender::deg

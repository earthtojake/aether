/* SPDX-FileCopyrightText: 2015 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup depsgraph
 */

#pragma once

namespace blender::deg {

struct Depsgraph;

/* Detect and solve dependency cycles. */
/** \return the number of detected cycles. */
int deg_graph_detect_cycles(Depsgraph *graph);

}  // namespace blender::deg

/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

/** \file
 * \ingroup bke
 */

#include <memory>

#include "BLI_map.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

namespace blender {

struct BMEditMesh;
struct CustomData_MeshMasks;
struct Mesh;

Mesh *BKE_mesh_wrapper_from_editmesh(std::shared_ptr<BMEditMesh> em,
                                     const CustomData_MeshMasks *cd_mask_extra,
                                     const Mesh *me_settings);
void BKE_mesh_wrapper_ensure_mdata(Mesh *mesh);

int BKE_mesh_wrapper_vert_len(const Mesh *mesh);
int BKE_mesh_wrapper_edge_len(const Mesh *mesh);
int BKE_mesh_wrapper_loop_len(const Mesh *mesh);
int BKE_mesh_wrapper_face_len(const Mesh *mesh);

/**
 * Return a contiguous array of vertex position values, if available.
 * Otherwise, vertex positions are stored in BMesh vertices and this returns null.
 */
Span<float3> BKE_mesh_wrapper_vert_coords(const Mesh *mesh);

/**
 * Return a contiguous array of face normal values, if available.
 * Otherwise, normals are stored in BMesh faces and this returns null.
 */
Span<float3> BKE_mesh_wrapper_face_normals(Mesh *mesh);

void BKE_mesh_wrapper_tag_positions_changed(Mesh *mesh);

void BKE_mesh_wrapper_vert_coords_copy(const Mesh *mesh, MutableSpan<float3> positions);
void BKE_mesh_wrapper_vert_coords_copy_with_mat4(const Mesh *mesh,
                                                 float (*vert_coords)[3],
                                                 int vert_coords_len,
                                                 const float mat[4][4]);

Mesh *BKE_mesh_wrapper_ensure_subdivision(Mesh *mesh);
const Mesh *BKE_mesh_wrapper_ensure_subdivision(const Mesh *mesh);

/**
 * Evaluates the delayed subdivision of many meshes (see #BKE_mesh_wrapper_ensure_subdivision),
 * computing it only once for meshes whose input data and subdivision settings are identical.
 * Such meshes get a copy of the first result which shares its data. This is common for many
 * objects created from the same primitive or using the same mesh, each with the same Subdivision
 * Surface modifier.
 *
 * The result for every mesh is the same as with #BKE_mesh_wrapper_ensure_subdivision. Meshes
 * passed in must not be changed or freed while the cache is in use.
 */
class MeshSubdivisionCache {
  /** Meshes with evaluated subdivision, by a hash of their input data. */
  Map<uint64_t, Vector<Mesh *>> meshes_by_hash_;
  int shared_num_ = 0;

 public:
  Mesh *ensure_subdivision(Mesh *mesh);

  /** Number of meshes that got a shared result instead of evaluating their own. */
  int shared_num() const
  {
    return shared_num_;
  }
};

}  // namespace blender

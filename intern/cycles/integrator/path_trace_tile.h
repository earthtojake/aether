/* SPDX-FileCopyrightText: 2021-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "integrator/pass_accessor.h"
#include "session/output_driver.h"

CCL_NAMESPACE_BEGIN

/* PathTraceTile
 *
 * Implementation of OutputDriver::Tile interface for path tracer. */

class BufferPass;
class PathTrace;

class PathTraceTile : public OutputDriver::Tile {
 public:
  PathTraceTile(PathTrace &path_trace);

  bool get_pass_pixels(const string_view pass_name,
                       const int num_channels,
                       float *pixels) const override;
  bool set_pass_pixels(const string_view pass_name,
                       const int num_channels,
                       const float *pixels) const override;
  vector<bool> get_passes_pixels(const vector<PassPixels> &passes) const override;

 private:
  /* Find the buffer pass to read for the given pass name, null if there is none. */
  const BufferPass *find_pass_for_read(const string_view pass_name) const;
  PassAccessor::PassAccessInfo get_pass_access_info(const BufferPass &pass) const;

  PathTrace &path_trace_;
  mutable bool copied_from_device_;
};

CCL_NAMESPACE_END

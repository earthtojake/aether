/* SPDX-FileCopyrightText: 2021-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "integrator/path_trace_tile.h"
#include "integrator/pass_accessor_cpu.h"
#include "integrator/path_trace.h"

#include "scene/pass.h"
#include "session/buffers.h"

#include "util/unique_ptr.h"

CCL_NAMESPACE_BEGIN

PathTraceTile::PathTraceTile(PathTrace &path_trace)
    : OutputDriver::Tile(path_trace.get_render_tile_offset(),
                         path_trace.get_render_tile_size(),
                         path_trace.get_render_size(),
                         path_trace.get_render_tile_params().layer,
                         path_trace.get_render_tile_params().view),
      path_trace_(path_trace),
      copied_from_device_(false)
{
}

const BufferPass *PathTraceTile::find_pass_for_read(const string_view pass_name) const
{
  const BufferParams &buffer_params = path_trace_.get_render_tile_params();

  const BufferPass *pass = buffer_params.find_pass(pass_name);
  if (pass == nullptr) {
    return nullptr;
  }

  const bool has_denoised_result = path_trace_.has_denoised_result() ||
                                   is_volume_guiding_pass(pass->type);
  if (pass->mode == PassMode::DENOISED && !has_denoised_result) {
    pass = buffer_params.find_pass(pass->type);
    if (pass == nullptr) {
      /* Happens when denoised result pass is requested but is never written by the kernel. */
      return nullptr;
    }
  }

  /* Null when interactive session changes display pass but render buffer does not contain it
   * yet. */
  return buffer_params.get_actual_display_pass(pass);
}

PassAccessor::PassAccessInfo PathTraceTile::get_pass_access_info(const BufferPass &pass) const
{
  const BufferParams &buffer_params = path_trace_.get_render_tile_params();

  PassAccessor::PassAccessInfo pass_access_info(pass);
  pass_access_info.use_approximate_shadow_catcher = buffer_params.use_approximate_shadow_catcher;
  pass_access_info.use_approximate_shadow_catcher_background =
      pass_access_info.use_approximate_shadow_catcher && !buffer_params.use_transparent_background;
  return pass_access_info;
}

bool PathTraceTile::get_pass_pixels(const string_view pass_name,
                                    const int num_channels,
                                    float *pixels) const
{
  /* NOTE: The code relies on a fact that session is fully update and no scene/buffer modification
   * is happening while this function runs. */

  if (!copied_from_device_) {
    /* Copy from device on demand. */
    path_trace_.copy_render_tile_from_device();
    copied_from_device_ = true;
  }

  const BufferPass *pass = find_pass_for_read(pass_name);
  if (pass == nullptr) {
    return false;
  }

  const float exposure = path_trace_.get_render_tile_params().exposure;
  const int num_samples = path_trace_.get_num_render_tile_samples();

  const PassAccessorCPU pass_accessor(get_pass_access_info(*pass), exposure, num_samples);
  const PassAccessor::Destination destination(pixels, num_channels);

  return path_trace_.get_render_tile_pixels(pass_accessor, destination);
}

vector<bool> PathTraceTile::get_passes_pixels(const vector<PassPixels> &passes) const
{
  if (!copied_from_device_) {
    /* Copy from device on demand. */
    path_trace_.copy_render_tile_from_device();
    copied_from_device_ = true;
  }

  const float exposure = path_trace_.get_render_tile_params().exposure;
  const int num_samples = path_trace_.get_num_render_tile_samples();

  vector<bool> found(passes.size(), false);
  vector<size_t> pass_indices;
  vector<unique_ptr<PassAccessorCPU>> accessors;
  vector<const PassAccessor *> pass_accessors;
  vector<PassAccessor::Destination> destinations;

  for (size_t i = 0; i < passes.size(); i++) {
    const BufferPass *pass = find_pass_for_read(passes[i].pass_name);
    if (pass == nullptr) {
      continue;
    }
    accessors.push_back(
        make_unique<PassAccessorCPU>(get_pass_access_info(*pass), exposure, num_samples));
    pass_accessors.push_back(accessors.back().get());
    destinations.emplace_back(passes[i].pixels, passes[i].num_channels);
    pass_indices.push_back(i);
  }

  if (path_trace_.get_render_tile_pixels(pass_accessors, destinations)) {
    for (const size_t i : pass_indices) {
      found[i] = true;
    }
  }
  else {
    /* Get the passes one at a time to find out which ones failed. */
    for (size_t j = 0; j < pass_indices.size(); j++) {
      found[pass_indices[j]] = path_trace_.get_render_tile_pixels(*pass_accessors[j],
                                                                  destinations[j]);
    }
  }

  return found;
}

bool PathTraceTile::set_pass_pixels(const string_view pass_name,
                                    const int num_channels,
                                    const float *pixels) const
{
  /* NOTE: The code relies on a fact that session is fully update and no scene/buffer modification
   * is happening while this function runs. */

  const BufferParams &buffer_params = path_trace_.get_render_tile_params();
  const BufferPass *pass = buffer_params.find_pass(pass_name);
  if (!pass) {
    return false;
  }
  if (pass->offset == PASS_UNUSED) {
    /* Happens when attempting to set pixels of a pass with compositing when baking. */
    return false;
  }

  const float exposure = buffer_params.exposure;
  const int num_samples = 1;

  const PassAccessor::PassAccessInfo pass_access_info(*pass);
  PassAccessorCPU pass_accessor(pass_access_info, exposure, num_samples);
  const PassAccessor::Source source(pixels, num_channels);

  return path_trace_.set_render_tile_pixels(pass_accessor, source);
}

CCL_NAMESPACE_END

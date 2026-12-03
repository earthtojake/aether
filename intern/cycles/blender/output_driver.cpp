/* SPDX-FileCopyrightText: 2021-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "blender/output_driver.h"

#include "BLI_listbase.h"
#include "IMB_imbuf_types.hh"
#include "RE_engine.h"

CCL_NAMESPACE_BEGIN

BlenderOutputDriver::BlenderOutputDriver(blender::RenderEngine &b_engine) : b_engine_(b_engine) {}

BlenderOutputDriver::~BlenderOutputDriver() = default;

bool BlenderOutputDriver::read_render_tile(const Tile &tile)
{
  /* Get render result. */
  blender::RenderResult *b_rr = RE_engine_begin_result(&b_engine_,
                                                       tile.offset.x,
                                                       tile.offset.y,
                                                       tile.size.x,
                                                       tile.size.y,
                                                       tile.layer.c_str(),
                                                       tile.view.c_str());

  /* Can happen if the intersected rectangle gives 0 width or height. */
  if (b_rr == nullptr) {
    return false;
  }

  /* layer will be missing if it was disabled in the UI */
  if (b_rr->layers.is_empty()) {
    return false;
  }

  blender::RenderLayer *b_rlay = static_cast<blender::RenderLayer *>(b_rr->layers.first);

  /* Copy each pass.
   * TODO:copy only the required ones for better performance? */
  for (blender::RenderPass &b_pass : b_rlay->passes) {
    if (b_pass.ibuf && b_pass.ibuf->float_data()) {
      const float *rect = b_pass.ibuf->float_data();
      tile.set_pass_pixels(b_pass.name, b_pass.channels, rect);
    }
    else {
      blender::Array<float> rect(int64_t(b_pass.channels) * b_pass.rectx * b_pass.recty, 0.0f);
      tile.set_pass_pixels(b_pass.name, b_pass.channels, rect.data());
    }
  }

  RE_engine_end_result(&b_engine_, b_rr, false, false, false);

  return true;
}

bool BlenderOutputDriver::update_render_tile(const Tile &tile)
{
  /* Use final write for preview renders, otherwise render result wouldn't be updated
   * quickly on Blender side. For all other cases we use the display driver. */
  if (b_engine_.flag & blender::RE_ENGINE_PREVIEW) {
    write_render_tile(tile);
    return true;
  }

  /* Don't highlight full-frame tile. */
  if (!(tile.size == tile.full_size)) {
    RE_engine_tile_highlight_clear_all(&b_engine_);
    RE_engine_tile_highlight_set(
        &b_engine_, tile.offset.x, tile.offset.y, tile.size.x, tile.size.y, true);
  }

  return false;
}

void BlenderOutputDriver::write_render_tile(const Tile &tile)
{
  RE_engine_tile_highlight_clear_all(&b_engine_);

  /* Get render result. */
  blender::RenderResult *b_rr = RE_engine_begin_result(&b_engine_,
                                                       tile.offset.x,
                                                       tile.offset.y,
                                                       tile.size.x,
                                                       tile.size.y,
                                                       tile.layer.c_str(),
                                                       tile.view.c_str());

  /* Can happen if the intersected rectangle gives 0 width or height. */
  if (b_rr == nullptr) {
    return;
  }

  /* Layer will be missing if it was disabled in the UI. */
  if (b_rr->layers.is_empty()) {
    return;
  }

  blender::RenderLayer *b_rlay = static_cast<blender::RenderLayer *>(b_rr->layers.first);

  /* Passes matching the tile size are written directly, all at once. */
  vector<OutputDriver::Tile::PassPixels> direct_passes;
  vector<size_t> direct_pass_sizes;
  vector<float> pixels;

  /* Copy each pass. */
  for (blender::RenderPass &b_pass : b_rlay->passes) {
    if (!(b_pass.ibuf && b_pass.ibuf->float_data())) {
      continue;
    }
    float *rect = b_pass.ibuf->float_data_for_write();
    const size_t size_in_bytes = sizeof(float) * b_pass.rectx * b_pass.recty * b_pass.channels;
    if (b_pass.rectx == tile.size.x && b_pass.recty == tile.size.y) {
      direct_passes.push_back({b_pass.name, b_pass.channels, rect});
      direct_pass_sizes.push_back(size_in_bytes);
      continue;
    }
    pixels.resize(static_cast<size_t>(tile.size.x) * tile.size.y * 4);
    if (!tile.get_pass_pixels(b_pass.name, b_pass.channels, pixels.data())) {
      memset(pixels.data(), 0, pixels.size() * sizeof(float));
    }
    memcpy(rect, pixels.data(), size_in_bytes);
  }

  const vector<bool> found = tile.get_passes_pixels(direct_passes);
  for (size_t i = 0; i < direct_passes.size(); i++) {
    if (!found[i]) {
      memset(direct_passes[i].pixels, 0, direct_pass_sizes[i]);
    }
  }

  RE_engine_end_result(&b_engine_, b_rr, false, false, true);
}

CCL_NAMESPACE_END

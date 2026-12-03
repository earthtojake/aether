/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup imbuf
 */

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <libdeflate.h>

#include "oiio/openimageio_support.hh"

#include "BLI_array.hh"
#include "BLI_fileops.h"
#include "BLI_simd.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "IMB_colormanagement.hh"
#include "IMB_filetype.hh"
#include "IMB_imbuf_types.hh"

namespace blender {

const char *imb_file_extensions_png[] = {".png", nullptr};

OIIO_NAMESPACE_USING
using namespace blender::imbuf;

bool imb_is_a_png(const uchar *mem, size_t size)
{
  return imb_oiio_check(mem, size, "png");
}

ImBuf *imb_load_png(const uchar *mem,
                    size_t size,
                    ImBufFlags flags,
                    ImFileColorSpace &r_colorspace)
{
  ImageSpec config, spec;
  config.attribute("oiio:UnassociatedAlpha", 1);

  ReadContext ctx{mem, size, "png", IMB_FTYPE_PNG, flags};

  ImBuf *ibuf = imb_oiio_read(ctx, config, r_colorspace, spec);
  if (ibuf) {
    if (spec.format == TypeDesc::UINT16) {
      ibuf->foptions.flag |= PNG_16BIT;
    }
  }

  /* Both 8 and 16 bit PNGs should be in default byte colorspace. */
  r_colorspace.is_hdr_float = false;

  return ibuf;
}

/* -------------------------------------------------------------------- */
/** \name Image Data Compression
 *
 * OpenImageIO writes PNG files through libpng and zlib, and at the compression levels used for
 * renders the zlib DEFLATE step dominates the cost of saving: zlib's higher levels get very slow
 * on the smooth, repetitive pixels of denoised renders.
 *
 * To keep the file OpenImageIO produces (pixel conversion, alpha handling and all metadata
 * chunks), the image is first written unfiltered with zlib level 0, which only wraps the
 * scan-lines in uncompressed "stored" blocks. The scan-lines are then filtered exactly as libpng
 * filters them, but faster, and compressed with libdeflate, which is several times faster than
 * zlib at about the same compression ratio. Only the IDAT chunks differ from what OpenImageIO
 * writes, the decoded pixels and every other chunk are identical.
 * \{ */

static constexpr uint8_t png_signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};

static constexpr uint32_t png_chunk_type(const char name[5])
{
  return (uint32_t(uint8_t(name[0])) << 24) | (uint32_t(uint8_t(name[1])) << 16) |
         (uint32_t(uint8_t(name[2])) << 8) | uint32_t(uint8_t(name[3]));
}

/** Size of the IDAT chunks the compressed image data is split into. */
static constexpr int64_t png_idat_chunk_size = 256 * 1024;

static uint32_t png_read_u32(const uint8_t *data)
{
  return (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) | (uint32_t(data[2]) << 8) |
         uint32_t(data[3]);
}

static void png_append_u32(Vector<uint8_t> &buffer, const uint32_t value)
{
  const uint8_t bytes[4] = {
      uint8_t(value >> 24), uint8_t(value >> 16), uint8_t(value >> 8), uint8_t(value)};
  buffer.extend(Span<uint8_t>(bytes, 4));
}

/**
 * libdeflate level used in place of a zlib level. Higher levels stay smaller and slower. From zlib
 * level 4 up libdeflate needs one level more to reach zlib's compression ratio on rendered images
 * (noisy and denoised, 8 and 16 bit), with that level the files are at most 0.2% larger and
 * usually a few percent smaller, while compressing several times faster.
 */
static int png_libdeflate_level(const int zlib_level)
{
  static constexpr int levels[10] = {0, 1, 2, 3, 5, 6, 7, 8, 9, 10};
  return levels[std::clamp(zlib_level, 0, 9)];
}

/** Sequential reader over the data of consecutive IDAT chunks. */
class PNGImageDataReader {
  Span<Span<uint8_t>> parts_;
  int64_t part_ = 0;
  int64_t offset_ = 0;

 public:
  explicit PNGImageDataReader(Span<Span<uint8_t>> parts) : parts_(parts) {}

  /** Copy the next `size` bytes to `dst`. Returns false if there is not enough data. */
  bool read(uint8_t *dst, int64_t size)
  {
    while (size > 0) {
      if (part_ >= parts_.size()) {
        return false;
      }
      const Span<uint8_t> part = parts_[part_];
      const int64_t n = std::min(size, part.size() - offset_);
      memcpy(dst, part.data() + offset_, size_t(n));
      dst += n;
      size -= n;
      offset_ += n;
      if (offset_ == part.size()) {
        part_++;
        offset_ = 0;
      }
    }
    return true;
  }
};

/**
 * Extract the uncompressed data of a zlib stream made only of stored blocks, as zlib writes at
 * level 0. Returns false for any other stream.
 */
static bool png_zlib_stored_unwrap(Span<Span<uint8_t>> parts, MutableSpan<uint8_t> r_data)
{
  PNGImageDataReader reader(parts);
  uint8_t header[2];
  if (!reader.read(header, 2)) {
    return false;
  }
  /* DEFLATE method, no preset dictionary, valid header check. */
  if ((header[0] & 0x0f) != 8 || (header[1] & 0x20) != 0 ||
      ((uint32_t(header[0]) << 8) | header[1]) % 31 != 0)
  {
    return false;
  }

  int64_t size = 0;
  bool final_block = false;
  while (!final_block) {
    /* A stored block that follows a byte aligned block starts on a byte boundary: three header
     * bits (final flag and block type 0) padded with zero bits, then LEN and its complement. */
    uint8_t block[5];
    if (!reader.read(block, 5) || (block[0] & ~uint8_t(1)) != 0) {
      return false;
    }
    final_block = (block[0] & 1) != 0;
    const uint32_t len = uint32_t(block[1]) | (uint32_t(block[2]) << 8);
    const uint32_t nlen = uint32_t(block[3]) | (uint32_t(block[4]) << 8);
    if ((len ^ 0xffff) != nlen || size + len > r_data.size()) {
      return false;
    }
    if (!reader.read(r_data.data() + size, len)) {
      return false;
    }
    size += len;
  }

  uint8_t adler[4];
  if (!reader.read(adler, 4) || size != r_data.size()) {
    return false;
  }
  return png_read_u32(adler) == libdeflate_adler32(1, r_data.data(), size_t(size));
}

/** Decompress any zlib stream, for when the image data is not made of stored blocks only. */
static bool png_zlib_decompress(Span<Span<uint8_t>> parts, MutableSpan<uint8_t> r_data)
{
  Vector<uint8_t> stream;
  for (const Span<uint8_t> part : parts) {
    stream.extend(part);
  }
  libdeflate_decompressor *decompressor = libdeflate_alloc_decompressor();
  if (decompressor == nullptr) {
    return false;
  }
  const libdeflate_result result = libdeflate_zlib_decompress(
      decompressor, stream.data(), size_t(stream.size()), r_data.data(), size_t(r_data.size()), nullptr);
  libdeflate_free_decompressor(decompressor);
  return result == LIBDEFLATE_SUCCESS;
}

/** Cost of a filtered byte in libpng's filter selection: its distance from zero as signed. */
static inline uint32_t png_filter_cost(const uint8_t value)
{
  return std::min(uint32_t(value), uint32_t(uint8_t(-value)));
}

static inline uint8_t png_paeth_predictor(const int a, const int b, const int c)
{
  const int p = b - c;
  const int q = a - c;
  const int pa = std::abs(p);
  const int pb = std::abs(q);
  const int pc = std::abs(p + q);
  return uint8_t((pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c));
}

/** The four filtered versions of one scan-line and the cost of each filter, including none. */
struct PNGFilterRows {
  uint8_t *sub;
  uint8_t *up;
  uint8_t *avg;
  uint8_t *paeth;
  uint64_t sums[5] = {0, 0, 0, 0, 0};
};

/** Filter bytes `[begin, end)` of a scan-line, `begin` must be at least `bpp`. */
static void png_filter_bytes(const uint8_t *raw,
                             const uint8_t *prev,
                             const int64_t bpp,
                             const int64_t begin,
                             const int64_t end,
                             PNGFilterRows &rows)
{
  for (int64_t i = begin; i < end; i++) {
    const uint8_t a = raw[i - bpp];
    const uint8_t b = prev[i];
    const uint8_t c = prev[i - bpp];
    rows.sub[i] = uint8_t(raw[i] - a);
    rows.up[i] = uint8_t(raw[i] - b);
    rows.avg[i] = uint8_t(raw[i] - ((int(a) + int(b)) >> 1));
    rows.paeth[i] = uint8_t(raw[i] - png_paeth_predictor(a, b, c));
    rows.sums[0] += png_filter_cost(raw[i]);
    rows.sums[1] += png_filter_cost(rows.sub[i]);
    rows.sums[2] += png_filter_cost(rows.up[i]);
    rows.sums[3] += png_filter_cost(rows.avg[i]);
    rows.sums[4] += png_filter_cost(rows.paeth[i]);
  }
}

#if BLI_HAVE_SSE2
/** Sum of the filter costs of 16 bytes, as two 64-bit sums. */
static inline __m128i png_filter_cost_sse2(const __m128i v)
{
  const __m128i zero = _mm_setzero_si128();
  return _mm_sad_epu8(_mm_min_epu8(v, _mm_sub_epi8(zero, v)), zero);
}

static inline __m128i png_abs_epi16_sse2(const __m128i v)
{
  return _mm_max_epi16(v, _mm_sub_epi16(_mm_setzero_si128(), v));
}

/** #png_paeth_predictor for 8 values held in 16-bit lanes. */
static inline __m128i png_paeth_predictor_sse2(const __m128i a, const __m128i b, const __m128i c)
{
  const __m128i p = _mm_sub_epi16(b, c);
  const __m128i q = _mm_sub_epi16(a, c);
  const __m128i pa = png_abs_epi16_sse2(p);
  const __m128i pb = png_abs_epi16_sse2(q);
  const __m128i pc = png_abs_epi16_sse2(_mm_add_epi16(p, q));
  /* Use `a` when pa <= pb and pa <= pc, else `b` when pb <= pc, else `c`. */
  const __m128i not_a = _mm_or_si128(_mm_cmpgt_epi16(pa, pb), _mm_cmpgt_epi16(pa, pc));
  const __m128i not_b = _mm_cmpgt_epi16(pb, pc);
  const __m128i b_or_c = _mm_or_si128(_mm_and_si128(not_b, c), _mm_andnot_si128(not_b, b));
  return _mm_or_si128(_mm_and_si128(not_a, b_or_c), _mm_andnot_si128(not_a, a));
}

/** Like #png_filter_bytes, for 16 bytes at a time. Returns where it stopped. */
static int64_t png_filter_bytes_sse2(const uint8_t *raw,
                                     const uint8_t *prev,
                                     const int64_t bpp,
                                     const int64_t begin,
                                     const int64_t end,
                                     PNGFilterRows &rows)
{
  const __m128i zero = _mm_setzero_si128();
  const __m128i one = _mm_set1_epi8(1);
  __m128i sums[5] = {zero, zero, zero, zero, zero};
  int64_t i = begin;
  for (; i + 16 <= end; i += 16) {
    const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i *>(raw + i));
    const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i *>(raw + i - bpp));
    const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i *>(prev + i));
    const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i *>(prev + i - bpp));

    const __m128i sub = _mm_sub_epi8(x, a);
    const __m128i up = _mm_sub_epi8(x, b);
    /* Rounded down average: the rounded up one minus the lost low bit. */
    const __m128i average = _mm_sub_epi8(_mm_avg_epu8(a, b),
                                         _mm_and_si128(_mm_xor_si128(a, b), one));
    const __m128i avg = _mm_sub_epi8(x, average);
    const __m128i predictor = _mm_packus_epi16(
        png_paeth_predictor_sse2(_mm_unpacklo_epi8(a, zero),
                                 _mm_unpacklo_epi8(b, zero),
                                 _mm_unpacklo_epi8(c, zero)),
        png_paeth_predictor_sse2(_mm_unpackhi_epi8(a, zero),
                                 _mm_unpackhi_epi8(b, zero),
                                 _mm_unpackhi_epi8(c, zero)));
    const __m128i paeth = _mm_sub_epi8(x, predictor);

    _mm_storeu_si128(reinterpret_cast<__m128i *>(rows.sub + i), sub);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(rows.up + i), up);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(rows.avg + i), avg);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(rows.paeth + i), paeth);
    sums[0] = _mm_add_epi64(sums[0], png_filter_cost_sse2(x));
    sums[1] = _mm_add_epi64(sums[1], png_filter_cost_sse2(sub));
    sums[2] = _mm_add_epi64(sums[2], png_filter_cost_sse2(up));
    sums[3] = _mm_add_epi64(sums[3], png_filter_cost_sse2(avg));
    sums[4] = _mm_add_epi64(sums[4], png_filter_cost_sse2(paeth));
  }
  for (int f = 0; f < 5; f++) {
    uint64_t lanes[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(lanes), sums[f]);
    rows.sums[f] += lanes[0] + lanes[1];
  }
  return i;
}
#endif

/**
 * Filter scan-lines that are stored unfiltered (filter type 0) in place, choosing the filter of
 * each line exactly as libpng's adaptive filtering does: the filter with the smallest sum of the
 * filtered bytes taken as signed distances from zero, the first one on ties, with the same filters
 * left out for single row or single column images. The result is the same as when libpng filters
 * the image, at a lower cost.
 *
 * Lines are filtered from the last one up, so the line above is still unfiltered.
 */
static void png_filter_scanlines(MutableSpan<uint8_t> data,
                                 const int64_t width,
                                 const int64_t height,
                                 const int64_t row_bytes,
                                 const int64_t bpp)
{
  const bool use_left = width > 1;
  const bool use_up = height > 1;
  const int64_t stride = row_bytes + 1;
  Array<uint8_t> filtered(4 * row_bytes, NoInitialization{});
  const Array<uint8_t> zero_row(row_bytes, 0);
  const int64_t head = std::min(bpp, row_bytes);

  for (int64_t y = height - 1; y >= 0; y--) {
    uint8_t *row = data.data() + y * stride;
    const uint8_t *raw = row + 1;
    const uint8_t *prev = (y > 0) ? row - stride + 1 : zero_row.data();

    PNGFilterRows rows;
    rows.sub = filtered.data();
    rows.up = rows.sub + row_bytes;
    rows.avg = rows.up + row_bytes;
    rows.paeth = rows.avg + row_bytes;

    /* The first pixel has no left neighbor, which counts as zero. */
    for (int64_t i = 0; i < head; i++) {
      rows.sub[i] = raw[i];
      rows.up[i] = uint8_t(raw[i] - prev[i]);
      rows.avg[i] = uint8_t(raw[i] - (prev[i] >> 1));
      rows.paeth[i] = uint8_t(raw[i] - prev[i]);
      rows.sums[0] += png_filter_cost(raw[i]);
      rows.sums[1] += png_filter_cost(rows.sub[i]);
      rows.sums[2] += png_filter_cost(rows.up[i]);
      rows.sums[3] += png_filter_cost(rows.avg[i]);
      rows.sums[4] += png_filter_cost(rows.paeth[i]);
    }
    int64_t i = head;
#if BLI_HAVE_SSE2
    i = png_filter_bytes_sse2(raw, prev, bpp, i, row_bytes, rows);
#endif
    png_filter_bytes(raw, prev, bpp, i, row_bytes, rows);

    int best = 0;
    uint64_t best_sum = rows.sums[0];
    const bool enabled[5] = {true, use_left, use_up, use_left && use_up, use_left && use_up};
    for (int filter = 1; filter < 5; filter++) {
      if (enabled[filter] && rows.sums[filter] < best_sum) {
        best = filter;
        best_sum = rows.sums[filter];
      }
    }

    row[0] = uint8_t(best);
    if (best != 0) {
      memcpy(row + 1, filtered.data() + (best - 1) * row_bytes, size_t(row_bytes));
    }
  }
}

/**
 * Rewrite the PNG file in `png` with its image data compressed at `zlib_level` (1-9) into
 * `r_png`. All chunks other than IDAT are copied unchanged. Returns false if the file has a
 * layout that is not handled, in which case `r_png` must not be used.
 */
static bool png_recompress_image_data(Span<uint8_t> png, const int zlib_level, Vector<uint8_t> &r_png)
{
  if (png.size() < 8 || memcmp(png.data(), png_signature, 8) != 0) {
    return false;
  }

  /* Find the image data chunks and the size of the filtered scan-lines they hold. */
  Vector<Span<uint8_t>> idat_parts;
  int64_t idat_begin = -1;
  int64_t idat_end = -1;
  int64_t width = 0;
  int64_t height = 0;
  int64_t row_bytes = 0;
  int bpp = 0;
  bool use_filters = false;
  int64_t data_size = 0;
  int64_t offset = 8;
  while (offset < png.size()) {
    if (png.size() - offset < 12) {
      return false;
    }
    const int64_t length = png_read_u32(png.data() + offset);
    const uint32_t type = png_read_u32(png.data() + offset + 4);
    if (length > png.size() - offset - 12) {
      return false;
    }
    const Span<uint8_t> payload = png.slice(offset + 8, length);
    if (type == png_chunk_type("IHDR")) {
      if (length != 13) {
        return false;
      }
      width = png_read_u32(payload.data());
      height = png_read_u32(payload.data() + 4);
      const int bit_depth = payload[8];
      const int color_type = payload[9];
      const int interlace = payload[12];
      int channels = 0;
      switch (color_type) {
        case 0: /* Gray-scale. */
        case 3: /* Palette. */
          channels = 1;
          break;
        case 2: /* RGB. */
          channels = 3;
          break;
        case 4: /* Gray-scale and alpha. */
          channels = 2;
          break;
        case 6: /* RGBA. */
          channels = 4;
          break;
        default:
          return false;
      }
      if (interlace != 0) {
        return false;
      }
      row_bytes = (width * channels * bit_depth + 7) / 8;
      bpp = (channels * bit_depth + 7) / 8;
      /* libpng does not filter palette images and bit depths below 8. */
      use_filters = color_type != 3 && bit_depth >= 8;
      /* Every scan-line starts with its filter type byte. */
      data_size = (row_bytes + 1) * height;
    }
    else if (type == png_chunk_type("IDAT")) {
      if (idat_begin == -1) {
        idat_begin = offset;
      }
      else if (idat_end != offset) {
        /* IDAT chunks must be consecutive. */
        return false;
      }
      idat_parts.append(payload);
      idat_end = offset + 12 + length;
    }
    offset += 12 + length;
  }
  if (idat_begin == -1 || data_size <= 0) {
    return false;
  }

  Array<uint8_t> data(data_size, NoInitialization{});
  if (!png_zlib_stored_unwrap(idat_parts, data) && !png_zlib_decompress(idat_parts, data)) {
    return false;
  }

  /* Filter the scan-lines unless they were filtered already. */
  if (use_filters) {
    bool unfiltered = true;
    for (int64_t y = 0; y < height && unfiltered; y++) {
      unfiltered = data[y * (row_bytes + 1)] == 0;
    }
    if (unfiltered) {
      png_filter_scanlines(data, width, height, row_bytes, bpp);
    }
  }

  libdeflate_compressor *compressor = libdeflate_alloc_compressor(
      png_libdeflate_level(zlib_level));
  if (compressor == nullptr) {
    return false;
  }
  const size_t bound = libdeflate_zlib_compress_bound(compressor, size_t(data_size));
  Array<uint8_t> compressed(int64_t(bound), NoInitialization{});
  const int64_t compressed_size = int64_t(libdeflate_zlib_compress(
      compressor, data.data(), size_t(data_size), compressed.data(), bound));
  libdeflate_free_compressor(compressor);
  if (compressed_size == 0) {
    return false;
  }

  const int64_t chunks_num = (compressed_size + png_idat_chunk_size - 1) / png_idat_chunk_size;
  r_png.clear();
  r_png.reserve(idat_begin + compressed_size + chunks_num * 12 + (png.size() - idat_end));
  r_png.extend(png.take_front(idat_begin));
  static constexpr uint8_t idat_type[4] = {'I', 'D', 'A', 'T'};
  const uint32_t idat_type_crc = libdeflate_crc32(0, idat_type, 4);
  for (int64_t chunk_begin = 0; chunk_begin < compressed_size; chunk_begin += png_idat_chunk_size)
  {
    const Span<uint8_t> chunk = compressed.as_span().slice(
        chunk_begin, std::min(png_idat_chunk_size, compressed_size - chunk_begin));
    png_append_u32(r_png, uint32_t(chunk.size()));
    r_png.extend(Span<uint8_t>(idat_type, 4));
    r_png.extend(chunk);
    png_append_u32(r_png, libdeflate_crc32(idat_type_crc, chunk.data(), size_t(chunk.size())));
  }
  r_png.extend(png.drop_front(idat_end));
  return true;
}

/**
 * Encode the image with OpenImageIO without compression, then compress its image data.
 * Returns false when the compressed file could not be made.
 */
static bool png_encode_recompressed(const WriteContext &ctx,
                                    const ImageSpec &file_spec,
                                    const int zlib_level,
                                    Vector<uint8_t> &r_png)
{
  ImageSpec stored_spec = file_spec;
  stored_spec.attribute("png:compressionLevel", 0);
  /* Leave the scan-lines unfiltered (PNG_FILTER_NONE): they are filtered with the same result as
   * libpng's adaptive filtering before compression. */
  stored_spec.attribute("png:filter", 0x08);
  const Vector<uint8_t> stored = imb_oiio_write_buffer(ctx, stored_spec);
  if (stored.is_empty()) {
    return false;
  }
  return png_recompress_image_data(stored, zlib_level, r_png);
}

static bool png_write_file(const char *filepath, Span<uint8_t> data)
{
  FILE *file = BLI_fopen(filepath, "wb");
  if (file == nullptr) {
    return false;
  }
  const bool write_ok = fwrite(data.data(), 1, size_t(data.size()), file) == size_t(data.size());
  const bool close_ok = fclose(file) == 0;
  return write_ok && close_ok;
}

/** \} */

static std::tuple<WriteContext, ImageSpec, int> prepare_save_png(ImBuf *ibuf, ImBufFlags flags)
{
  const bool is_16bit = (ibuf->foptions.flag & PNG_16BIT);
  const int file_channels = ibuf->color_mode_channels_get();
  const TypeDesc data_format = is_16bit ? TypeDesc::UINT16 : TypeDesc::UINT8;

  WriteContext ctx = imb_create_write_context("png", ibuf, flags, is_16bit);
  ImageSpec file_spec = imb_create_write_spec(ctx, file_channels, data_format);

  /* Skip if the float buffer was managed already. */
  if (is_16bit && (ibuf->float_buffer.colorspace || ibuf->colorspace_is_data())) {
    file_spec.attribute("oiio:UnassociatedAlpha", 0);
  }
  else {
    file_spec.attribute("oiio:UnassociatedAlpha", 1);
  }

  int compression = int(float(ibuf->foptions.compress) / 11.1111f);
  compression = compression < 0 ? 0 : (compression > 9 ? 9 : compression);
  file_spec.attribute("png:compressionLevel", compression);
  return {ctx, file_spec, compression};
}

bool imb_save_png(ImBuf *ibuf, const char *filepath, ImBufFlags flags)
{
  const auto [ctx, file_spec, compression] = prepare_save_png(ibuf, flags);
  if (compression > 0) {
    Vector<uint8_t> png;
    if (png_encode_recompressed(ctx, file_spec, compression, png) &&
        png_write_file(filepath, png))
    {
      return true;
    }
  }
  return imb_oiio_write(ctx, filepath, file_spec);
}

Vector<uint8_t> imb_save_buffer_png(ImBuf *ibuf, ImBufFlags flags)
{
  const auto [ctx, file_spec, compression] = prepare_save_png(ibuf, flags);
  if (compression > 0) {
    Vector<uint8_t> png;
    if (png_encode_recompressed(ctx, file_spec, compression, png)) {
      return png;
    }
  }
  return imb_oiio_write_buffer(ctx, file_spec);
}

}  // namespace blender

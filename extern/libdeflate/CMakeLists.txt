# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

set(INC
  PUBLIC .
)

set(INC_SYS
)

set(SRC
  lib/adler32.c
  lib/crc32.c
  lib/deflate_compress.c
  lib/deflate_decompress.c
  lib/utils.c
  lib/zlib_compress.c
  lib/zlib_decompress.c
  lib/arm/cpu_features.c
  lib/x86/cpu_features.c

  common_defs.h
  libdeflate.h
  lib/bt_matchfinder.h
  lib/cpu_features_common.h
  lib/crc32_multipliers.h
  lib/crc32_tables.h
  lib/decompress_template.h
  lib/deflate_compress.h
  lib/deflate_constants.h
  lib/find_min_cost_path_template.h
  lib/hc_matchfinder.h
  lib/ht_matchfinder.h
  lib/lib_common.h
  lib/matchfinder_common.h
  lib/zlib_constants.h
  lib/arm/adler32_impl.h
  lib/arm/cpu_features.h
  lib/arm/crc32_impl.h
  lib/arm/crc32_pmull_helpers.h
  lib/arm/crc32_pmull_wide.h
  lib/arm/decompress_impl.h
  lib/arm/find_min_cost_path.h
  lib/arm/matchfinder_impl.h
  lib/riscv/matchfinder_impl.h
  lib/x86/adler32_impl.h
  lib/x86/adler32_template.h
  lib/x86/cpu_features.h
  lib/x86/crc32_impl.h
  lib/x86/crc32_pclmul_template.h
  lib/x86/decompress_impl.h
  lib/x86/find_min_cost_path.h
  lib/x86/matchfinder_impl.h
)

set(LIB
)

blender_add_lib(extern_libdeflate "${SRC}" "${INC}" "${INC_SYS}" "${LIB}")
add_library(bf::extern::libdeflate ALIAS extern_libdeflate)

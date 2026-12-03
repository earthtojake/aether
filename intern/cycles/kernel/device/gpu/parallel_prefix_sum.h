/* SPDX-FileCopyrightText: 2021-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

CCL_NAMESPACE_BEGIN

/* Parallel prefix sum.
 *
 * TODO: actually make this work in parallel.
 *
 * This is used for an array the size of the number of shaders in the scene
 * which is not usually huge, so might not be a significant bottleneck. */

#include "kernel/device/gpu/block_sizes.h"
#include "util/atomic.h"

__device__ void gpu_parallel_prefix_sum(const int global_id,
                                        ccl_global int *counter,
                                        ccl_global int *prefix_sum,
                                        const int num_values)
{
#if defined(__KERNEL_CUDA__) && !defined(__KERNEL_OPTIX__)
  /* The kernel is launched as a single block. Instead of one thread walking all values, every
   * thread of that block takes a contiguous chunk: sum the chunk, scan the chunk sums in shared
   * memory, then write the chunk's exclusive prefix sum. The result is the same as the serial
   * loop below, which made this kernel a noticeable part of the render time on scenes with
   * many shaders (the number of values is shaders times sort partitions). */
  (void)global_id;
  if (ccl_gpu_block_idx_x != 0) {
    return;
  }

  __shared__ int chunk_sum[GPU_PARALLEL_PREFIX_SUM_DEFAULT_BLOCK_SIZE];

  const int num_threads = min((int)ccl_gpu_block_dim_x, GPU_PARALLEL_PREFIX_SUM_DEFAULT_BLOCK_SIZE);
  const int thread_index = ccl_gpu_thread_idx_x;
  const bool is_active = thread_index < num_threads;
  const int chunk_size = (num_values + num_threads - 1) / num_threads;
  const int begin = is_active ? min(thread_index * chunk_size, num_values) : num_values;
  const int end = min(begin + chunk_size, num_values);

  int sum = 0;
  for (int i = begin; i < end; i++) {
    sum += counter[i];
  }
  if (is_active) {
    chunk_sum[thread_index] = sum;
  }
  ccl_gpu_syncthreads();

  /* Inclusive scan of the chunk sums (Hillis-Steele). */
  for (int stride = 1; stride < num_threads; stride *= 2) {
    const int value = (is_active && thread_index >= stride) ? chunk_sum[thread_index - stride] :
                                                              0;
    ccl_gpu_syncthreads();
    if (is_active) {
      chunk_sum[thread_index] += value;
    }
    ccl_gpu_syncthreads();
  }

  int offset = is_active ? chunk_sum[thread_index] - sum : 0;
  for (int i = begin; i < end; i++) {
    const int new_offset = offset + counter[i];
    prefix_sum[i] = offset;
    counter[i] = 0;
    offset = new_offset;
  }
#else
  if (global_id != 0) {
    return;
  }

  int offset = 0;
  for (int i = 0; i < num_values; i++) {
    const int new_offset = offset + counter[i];
    prefix_sum[i] = offset;
    counter[i] = 0;
    offset = new_offset;
  }
#endif
}

CCL_NAMESPACE_END

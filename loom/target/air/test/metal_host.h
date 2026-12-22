// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Minimal Metal 4 host for executing Loom AIR artifacts.
//
// Kernels receive one argument block at buffer(0) holding raw 64-bit buffer
// addresses and inline constants. Metal cannot observe buffers reached that
// way, so every allocation joins a residency set when it is created.
//
// This is test and bring-up plumbing, not a HAL driver: submission is
// synchronous and all memory is shared.

#ifndef LOOM_TARGET_AIR_TEST_METAL_HOST_H_
#define LOOM_TARGET_AIR_TEST_METAL_HOST_H_

#include "iree/base/api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct loom_metal_host_t loom_metal_host_t;
typedef struct loom_metal_library_t loom_metal_library_t;
typedef struct loom_metal_pipeline_t loom_metal_pipeline_t;

// Shared-memory allocation owned by a host.
typedef struct loom_metal_buffer_t {
  // CPU-visible contents, initially zero.
  void* contents;
  // GPU address stored in argument blocks.
  uint64_t device_address;
  // Allocation length in bytes.
  iree_host_size_t byte_length;
} loom_metal_buffer_t;

// Facts Metal reports for a created pipeline.
typedef struct loom_metal_pipeline_info_t {
  // SIMD-group width selected by the compiler.
  uint32_t simdgroup_width;
  // Largest threadgroup the pipeline supports.
  uint32_t max_total_threads_per_threadgroup;
  // Bytes of statically allocated threadgroup memory.
  uint32_t static_threadgroup_memory_length;
  // Required threadgroup size fixed at pipeline creation, or zeros.
  uint32_t required_threadgroup_size[3];
} loom_metal_pipeline_info_t;

// Creates a host for the system default device. Returns UNAVAILABLE when the
// machine has no Metal 4 device.
iree_status_t loom_metal_host_create(iree_allocator_t allocator,
                                     loom_metal_host_t** out_host);
void loom_metal_host_destroy(loom_metal_host_t* host);

// Describes the device and OS build qualifying execution results.
iree_string_view_t loom_metal_host_description(const loom_metal_host_t* host);

// Allocates a buffer living until the host is destroyed.
iree_status_t loom_metal_host_allocate(loom_metal_host_t* host,
                                       iree_host_size_t byte_length,
                                       loom_metal_buffer_t* out_buffer);

// Loads a metallib image. |metallib| is copied.
iree_status_t loom_metal_library_create(loom_metal_host_t* host,
                                        iree_const_byte_span_t metallib,
                                        loom_metal_library_t** out_library);
// Compiles Metal Shading Language source, for baselines and comparisons.
iree_status_t loom_metal_library_create_from_source(
    loom_metal_host_t* host, iree_string_view_t source,
    loom_metal_library_t** out_library);
void loom_metal_library_destroy(loom_metal_library_t* library);

// Creates the pipeline for kernel |name|. Metal reports but does not infer the
// required threadgroup size from AIR, so callers supply |threadgroup_size|.
// Returns NOT_FOUND when the library does not export |name|.
iree_status_t loom_metal_pipeline_create(loom_metal_library_t* library,
                                         iree_string_view_t name,
                                         const uint32_t threadgroup_size[3],
                                         loom_metal_pipeline_t** out_pipeline);
void loom_metal_pipeline_destroy(loom_metal_pipeline_t* pipeline);
loom_metal_pipeline_info_t loom_metal_pipeline_info(
    const loom_metal_pipeline_t* pipeline);

// Begins recording. Exactly one batch may be open per host.
iree_status_t loom_metal_host_begin(loom_metal_host_t* host);
// Records one dispatch. |root| is copied. |threadgroup_size| must equal the
// size the kernel requires.
iree_status_t loom_metal_host_dispatch(loom_metal_host_t* host,
                                       const loom_metal_pipeline_t* pipeline,
                                       iree_const_byte_span_t root,
                                       const uint32_t threadgroup_count[3],
                                       const uint32_t threadgroup_size[3]);
// Orders all previously recorded dispatches before all later ones.
void loom_metal_host_barrier(loom_metal_host_t* host);
// Submits the batch and waits for completion. |out_gpu_seconds| is optional.
iree_status_t loom_metal_host_submit_and_wait(loom_metal_host_t* host,
                                              double* out_gpu_seconds);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // LOOM_TARGET_AIR_TEST_METAL_HOST_H_

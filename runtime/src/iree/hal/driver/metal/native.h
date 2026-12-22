// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// The driver's only calls into Metal, behind a plain C interface.
//
// Handles are retained Objective-C objects. Functions may be called from any
// thread unless noted.

#ifndef IREE_HAL_DRIVER_METAL_NATIVE_H_
#define IREE_HAL_DRIVER_METAL_NATIVE_H_

#include "iree/base/api.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

enum {
  // More devices than a Mac exposes; the rest are ignored.
  IREE_HAL_METAL_NATIVE_MAX_DEVICE_COUNT = 8,
  // Length and alignment of every allocation: the page size of Apple silicon.
  IREE_HAL_METAL_NATIVE_PAGE_SIZE = 16384,
};

// A device, its pipeline compiler and the set of allocations its queues can
// reach.
typedef struct iree_hal_metal_native_device_t iree_hal_metal_native_device_t;
// An id<MTLBuffer> in shared storage.
typedef struct iree_hal_metal_native_buffer_t iree_hal_metal_native_buffer_t;
// An id<MTLComputePipelineState>.
typedef struct iree_hal_metal_native_pipeline_t
    iree_hal_metal_native_pipeline_t;

// Immutable facts about one device.
typedef struct iree_hal_metal_native_device_info_t {
  // Identifier unique among devices until the next boot.
  uint64_t registry_id;
  // NUL-terminated product name, truncated to fit.
  char name[64];
  // Newest supported Apple GPU family known to the driver.
  uint32_t gpu_family;
  // Largest single allocation in bytes.
  uint64_t maximum_buffer_length;
  // Bytes that can be resident without hurting performance.
  uint64_t working_set_size;
  // Largest threadgroup per dimension.
  uint32_t maximum_threadgroup_size[3];
  // Threadgroup memory available to one threadgroup in bytes.
  uint32_t threadgroup_memory_length;
} iree_hal_metal_native_device_info_t;

// Lists devices supporting Metal 4 and Apple GPU family 7, the system default
// first. Lists none on systems older than macOS 26.
void iree_hal_metal_native_enumerate_devices(
    iree_hal_metal_native_device_info_t
        out_infos[IREE_HAL_METAL_NATIVE_MAX_DEVICE_COUNT],
    iree_host_size_t* out_count);

iree_status_t iree_hal_metal_native_device_create(
    uint64_t registry_id, iree_hal_metal_native_device_t** out_device);

// All buffers must have been released.
void iree_hal_metal_native_device_destroy(
    iree_hal_metal_native_device_t* device);

// Allocates |byte_length| bytes, a multiple of the page size, and makes them
// resident. Fails rather than exceed the working set.
iree_status_t iree_hal_metal_native_buffer_allocate(
    iree_hal_metal_native_device_t* device, uint64_t byte_length,
    iree_hal_metal_native_buffer_t** out_buffer);

// Wraps page-aligned host memory without copying it and makes it resident.
// |contents| must outlive the buffer.
iree_status_t iree_hal_metal_native_buffer_import(
    iree_hal_metal_native_device_t* device, void* contents,
    uint64_t byte_length, iree_hal_metal_native_buffer_t** out_buffer);

// Ends residency and releases the buffer. No submitted work may still use it.
void iree_hal_metal_native_buffer_release(
    iree_hal_metal_native_device_t* device,
    iree_hal_metal_native_buffer_t* buffer);

// Returns the host address of byte zero.
uint8_t* iree_hal_metal_native_buffer_contents(
    iree_hal_metal_native_buffer_t* buffer);

// Returns the GPU address of byte zero.
uint64_t iree_hal_metal_native_buffer_device_address(
    iree_hal_metal_native_buffer_t* buffer);

// One pipeline to create.
typedef struct iree_hal_metal_native_pipeline_params_t {
  // Name of a kernel in the library.
  iree_string_view_t name;
  // Threads per threadgroup of every dispatch.
  uint32_t threadgroup_size[3];
} iree_hal_metal_native_pipeline_params_t;

// Properties only known once a pipeline is compiled.
typedef struct iree_hal_metal_native_pipeline_info_t {
  // Largest total threadgroup the compiled kernel can run with.
  uint32_t maximum_total_threads;
  // Threadgroup memory declared by the kernel in bytes.
  uint32_t threadgroup_memory_length;
} iree_hal_metal_native_pipeline_info_t;

// Loads |library| and compiles |count| pipelines concurrently, blocking until
// all are ready. On failure no pipeline is returned.
iree_status_t iree_hal_metal_native_pipelines_create(
    iree_hal_metal_native_device_t* device, iree_const_byte_span_t library,
    iree_host_size_t count,
    const iree_hal_metal_native_pipeline_params_t* params,
    iree_hal_metal_native_pipeline_t** out_pipelines);

iree_hal_metal_native_pipeline_info_t iree_hal_metal_native_pipeline_info(
    iree_hal_metal_native_pipeline_t* pipeline);

void iree_hal_metal_native_pipeline_release(
    iree_hal_metal_native_pipeline_t* pipeline);

//===----------------------------------------------------------------------===//
// Queues
//===----------------------------------------------------------------------===//

// An id<MTL4CommandQueue> and the pipelines of the transfer kernels.
typedef struct iree_hal_metal_native_queue_t iree_hal_metal_native_queue_t;
// A reusable command buffer and its encoding state. Calls on one batch must be
// serialized.
typedef struct iree_hal_metal_native_batch_t iree_hal_metal_native_batch_t;

// Transfer kernels, by the bytes each thread moves. Addresses, strides and
// lengths must be multiples of that size.
typedef enum iree_hal_metal_native_transfer_kernel_e {
  IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_COPY_1 = 0,
  IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_COPY_4,
  IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_COPY_16,
  IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_FILL_1,
  IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_FILL_4,
  IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_FILL_16,
  IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_COUNT,
} iree_hal_metal_native_transfer_kernel_t;

// Arguments of the transfer kernels, shared with their source in native.m.
typedef struct iree_hal_metal_native_transfer_arguments_t {
  // Device address of the first source byte. Unused by fills.
  uint64_t source_address;
  // Device address of the first target byte.
  uint64_t target_address;
  // Bytes between source rows and slices.
  uint64_t source_row_stride;
  uint64_t source_slice_stride;
  // Bytes between target rows and slices.
  uint64_t target_row_stride;
  uint64_t target_slice_stride;
  // Fill pattern repeated to four bytes.
  uint32_t pattern;
  uint32_t reserved;
} iree_hal_metal_native_transfer_arguments_t;

iree_status_t iree_hal_metal_native_queue_create(
    iree_hal_metal_native_device_t* device,
    iree_hal_metal_native_queue_t** out_queue);

// All batches must have been destroyed.
void iree_hal_metal_native_queue_destroy(iree_hal_metal_native_queue_t* queue);

// Compiles the transfer kernels on first use. Must succeed before
// iree_hal_metal_native_batch_transfer.
iree_status_t iree_hal_metal_native_queue_prepare_transfers(
    iree_hal_metal_native_queue_t* queue);

iree_status_t iree_hal_metal_native_batch_create(
    iree_hal_metal_native_queue_t* queue,
    iree_hal_metal_native_batch_t** out_batch);

// The batch must not be running.
void iree_hal_metal_native_batch_destroy(iree_hal_metal_native_batch_t* batch);

// Starts encoding, discarding what was encoded before. With
// |after_earlier_batches| the batch runs after, and sees the writes of, all
// work committed to the queue so far.
void iree_hal_metal_native_batch_begin(iree_hal_metal_native_batch_t* batch,
                                       bool after_earlier_batches);

// Orders everything encoded later after everything encoded so far.
void iree_hal_metal_native_batch_barrier(iree_hal_metal_native_batch_t* batch);

// Encodes a dispatch of |pipeline| with its argument block at
// |argument_address|, or zero if the kernel has none.
void iree_hal_metal_native_batch_dispatch(
    iree_hal_metal_native_batch_t* batch,
    iree_hal_metal_native_pipeline_t* pipeline, uint64_t argument_address,
    const uint32_t threadgroup_count[3], const uint32_t threadgroup_size[3]);

// Like iree_hal_metal_native_batch_dispatch but reads three 32-bit counts from
// |count_address| when the dispatch runs.
void iree_hal_metal_native_batch_dispatch_indirect(
    iree_hal_metal_native_batch_t* batch,
    iree_hal_metal_native_pipeline_t* pipeline, uint64_t argument_address,
    uint64_t count_address, const uint32_t threadgroup_size[3]);

// Encodes a transfer whose arguments are at |argument_address|. |thread_count|
// is the number of elements per row, rows and slices, all nonzero.
void iree_hal_metal_native_batch_transfer(
    iree_hal_metal_native_batch_t* batch,
    iree_hal_metal_native_transfer_kernel_t kernel, uint64_t argument_address,
    const uint32_t thread_count[3]);

// Receives the owned result of a batch on a system thread.
typedef void (*iree_hal_metal_native_batch_callback_t)(void* user_data,
                                                       iree_status_t status);

// Ends encoding and submits. |callback| runs once, after the GPU finishes.
void iree_hal_metal_native_batch_commit(
    iree_hal_metal_native_batch_t* batch,
    iree_hal_metal_native_batch_callback_t callback, void* user_data);

// Runs |fn| on a system thread that may block.
void iree_hal_metal_native_run_on_worker(void (*fn)(void* user_data),
                                         void* user_data);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_NATIVE_H_

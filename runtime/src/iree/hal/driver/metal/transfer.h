// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Transfers shared by queue operations and command buffers.
//
// A transfer is resolved each time it runs, which looks up buffer memory and
// may fail. A resolved transfer runs on either the host or the GPU, since both
// can access all memory.

#ifndef IREE_HAL_DRIVER_METAL_TRANSFER_H_
#define IREE_HAL_DRIVER_METAL_TRANSFER_H_

#include "iree/hal/api.h"
#include "iree/hal/driver/metal/native.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

typedef enum iree_hal_metal_transfer_source_e {
  // The target is filled with a pattern.
  IREE_HAL_METAL_TRANSFER_SOURCE_PATTERN = 0,
  // Host memory that the GPU cannot access.
  IREE_HAL_METAL_TRANSFER_SOURCE_HOST,
  // A buffer.
  IREE_HAL_METAL_TRANSFER_SOURCE_BUFFER,
} iree_hal_metal_transfer_source_t;

// A transfer of any type. All pointers are borrowed.
typedef struct iree_hal_metal_transfer_t {
  iree_hal_metal_transfer_source_t source;
  // Pattern repeated to four bytes.
  uint32_t pattern;
  // Host source.
  const uint8_t* source_pointer;
  // Buffer source, possibly in a binding table.
  iree_hal_buffer_ref_t source_ref;
  // Host target of downloads, or NULL to write to |target_ref|.
  uint8_t* target_pointer;
  iree_hal_buffer_ref_t target_ref;
  // Extents and strides. A row length of IREE_HAL_WHOLE_BUFFER stands for the
  // length of the references.
  iree_hal_transfer_region_t region;
} iree_hal_metal_transfer_t;

iree_hal_metal_transfer_t iree_hal_metal_transfer_from_operation(
    const iree_hal_transfer_operation_t* operation);

// Returns |pattern| repeated to four bytes. |length| is 1, 2 or 4.
uint32_t iree_hal_metal_transfer_repeat_pattern(const void* pattern,
                                                iree_host_size_t length);

// A transfer ready to run. Packed rectangles have become a single row.
typedef struct iree_hal_metal_resolved_transfer_t {
  iree_hal_metal_transfer_source_t source;
  uint32_t pattern;
  const uint8_t* source_pointer;
  // Zero unless the source is a buffer.
  uint64_t source_address;
  uint8_t* target_pointer;
  // Zero if the target is host memory.
  uint64_t target_address;
  // Fixed extents. Strides of unused dimensions and of patterns are zero.
  iree_hal_transfer_region_t region;
} iree_hal_metal_resolved_transfer_t;

iree_status_t iree_hal_metal_transfer_resolve(
    const iree_hal_metal_transfer_t* transfer,
    iree_hal_buffer_binding_table_t binding_table,
    iree_hal_metal_resolved_transfer_t* out_resolved);

// Runs the transfer on the calling thread.
void iree_hal_metal_resolved_transfer_run_on_host(
    const iree_hal_metal_resolved_transfer_t* transfer);

// One dispatch of a transfer kernel.
typedef struct iree_hal_metal_transfer_dispatch_t {
  iree_hal_metal_native_transfer_kernel_t kernel;
  // Device address of the arguments.
  uint64_t argument_address;
  // Elements per row, rows and slices.
  uint32_t thread_count[3];
} iree_hal_metal_transfer_dispatch_t;

// Calculates what preparing |transfer| for the GPU needs: |out_length| bytes of
// memory for arguments and staged data, and space for up to
// |out_dispatch_capacity| dispatches.
iree_status_t iree_hal_metal_resolved_transfer_calculate_requirements(
    const iree_hal_metal_resolved_transfer_t* transfer,
    iree_host_size_t* out_length, iree_host_size_t* out_dispatch_capacity);

// Writes arguments and staged data to |memory| and returns the number of
// |out_dispatches| that perform |transfer|. They may overlap. Host sources are
// not used afterwards.
iree_host_size_t iree_hal_metal_resolved_transfer_prepare(
    const iree_hal_metal_resolved_transfer_t* transfer, uint8_t* memory,
    uint64_t memory_address,
    iree_hal_metal_transfer_dispatch_t* out_dispatches);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_TRANSFER_H_

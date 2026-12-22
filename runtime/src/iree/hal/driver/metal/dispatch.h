// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Dispatches shared by queue operations and command buffers.
//
// A dispatch is validated once. Each time it runs it is prepared, which
// resolves buffer addresses and may fail, and then encoded, which cannot.

#ifndef IREE_HAL_DRIVER_METAL_DISPATCH_H_
#define IREE_HAL_DRIVER_METAL_DISPATCH_H_

#include "iree/hal/api.h"
#include "iree/hal/driver/metal/executable.h"
#include "iree/hal/driver/metal/native.h"
#include "iree/hal/utils/resource_set.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// A validated dispatch. Constants and bindings are borrowed.
typedef struct iree_hal_metal_dispatch_t {
  // Executable that owns |target|.
  iree_hal_executable_t* executable;
  // Kernel to run.
  iree_hal_metal_dispatch_target_t target;
  // Number of threadgroups unless INDIRECT_PARAMETERS is set.
  uint32_t workgroup_count[3];
  // Where the GPU reads the number of threadgroups if it is.
  iree_hal_buffer_ref_t workgroup_count_ref;
  // Constants in HAL order, or a complete argument block with
  // CUSTOM_DIRECT_ARGUMENTS.
  iree_const_byte_span_t constants;
  // Buffers in HAL order, or the argument block with indirect arguments.
  iree_hal_buffer_ref_list_t bindings;
  iree_hal_dispatch_flags_t flags;
} iree_hal_metal_dispatch_t;

// Validates a dispatch. References without a buffer must name a binding table
// slot below |binding_capacity|.
iree_status_t iree_hal_metal_dispatch_initialize(
    const iree_hal_queue_family_t* queue_family,
    iree_hal_executable_t* executable, iree_hal_executable_function_t function,
    const iree_hal_dispatch_config_t* config, iree_const_byte_span_t constants,
    iree_hal_buffer_ref_list_t bindings, iree_hal_dispatch_flags_t flags,
    uint32_t binding_capacity, iree_hal_metal_dispatch_t* out_dispatch);

// Returns true if there is nothing to run. Metal rejects such dispatches.
bool iree_hal_metal_dispatch_is_empty(
    const iree_hal_metal_dispatch_t* dispatch);

// Retains the executable and all directly referenced buffers.
iree_status_t iree_hal_metal_dispatch_retain_resources(
    const iree_hal_metal_dispatch_t* dispatch,
    iree_hal_resource_set_t* resource_set);

// Returns the size of the argument block to pass to
// iree_hal_metal_dispatch_prepare, or zero if none is needed.
uint32_t iree_hal_metal_dispatch_block_length(
    const iree_hal_metal_dispatch_t* dispatch);

// A dispatch ready to encode.
typedef struct iree_hal_metal_prepared_dispatch_t {
  iree_hal_metal_native_pipeline_t* pipeline;
  const uint32_t* threadgroup_size;
  // Device address of the argument block, or zero.
  uint64_t argument_address;
  // Device address of the threadgroup counts, or zero to use |count|.
  uint64_t count_address;
  uint32_t count[3];
} iree_hal_metal_prepared_dispatch_t;

// Writes the argument block to |block|, which the GPU sees at |block_address|,
// and resolves all other addresses.
iree_status_t iree_hal_metal_dispatch_prepare(
    const iree_hal_metal_dispatch_t* dispatch,
    iree_hal_buffer_binding_table_t binding_table, uint8_t* block,
    uint64_t block_address, iree_hal_metal_prepared_dispatch_t* out_prepared);

void iree_hal_metal_prepared_dispatch_encode(
    const iree_hal_metal_prepared_dispatch_t* prepared,
    iree_hal_metal_native_batch_t* batch);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_DISPATCH_H_

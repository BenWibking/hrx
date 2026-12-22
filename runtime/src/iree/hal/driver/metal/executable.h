// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef IREE_HAL_DRIVER_METAL_EXECUTABLE_H_
#define IREE_HAL_DRIVER_METAL_EXECUTABLE_H_

#include "iree/hal/api.h"
#include "iree/hal/driver/metal/image/image.h"
#include "iree/hal/driver/metal/native.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Loads a Metal kernel image and compiles all of its pipelines, so that a
// kernel Metal cannot run is reported here rather than at dispatch.
iree_status_t iree_hal_metal_executable_create(
    iree_hal_metal_native_device_t* native_device, uint32_t gpu_family,
    const iree_hal_queue_family_t* queue_family,
    const iree_hal_executable_load_params_t* load_params,
    iree_allocator_t host_allocator, iree_hal_executable_t** out_executable);

// What a queue needs to dispatch one kernel, borrowed from its executable.
typedef struct iree_hal_metal_dispatch_target_t {
  // Compiled kernel.
  iree_hal_metal_native_pipeline_t* pipeline;
  // Threads per threadgroup of every dispatch.
  const uint32_t* threadgroup_size;
  // Length of the argument block.
  uint32_t argument_byte_length;
  // Length of the constants in HAL order, without padding.
  uint32_t constant_byte_length;
  // Number of buffer parameters.
  uint32_t binding_count;
  // Number of |parameters|.
  uint32_t parameter_count;
  // Parameters in signature order.
  const iree_hal_metal_image_parameter_t* parameters;
} iree_hal_metal_dispatch_target_t;

iree_status_t iree_hal_metal_executable_lookup_dispatch_target(
    iree_hal_executable_t* executable, iree_hal_executable_function_t function,
    iree_hal_metal_dispatch_target_t* out_target);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_EXECUTABLE_H_

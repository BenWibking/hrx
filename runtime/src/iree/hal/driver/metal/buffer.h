// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef IREE_HAL_DRIVER_METAL_BUFFER_H_
#define IREE_HAL_DRIVER_METAL_BUFFER_H_

#include "iree/hal/api.h"
#include "iree/hal/driver/metal/native.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Native bindings published by every Metal buffer.
enum iree_hal_metal_buffer_binding_e {
  // CPU address in shared storage.
  IREE_HAL_METAL_BUFFER_BINDING_HOST = 0,
  // GPU address, unrelated to the CPU address.
  IREE_HAL_METAL_BUFFER_BINDING_DEVICE = 1,
  IREE_HAL_METAL_BUFFER_BINDING_COUNT = 2,
};

const iree_hal_buffer_binding_layout_t* iree_hal_metal_buffer_binding_layout(
    void);

// Creates a view of |byte_length| bytes at |byte_offset| in |native_buffer|,
// which is borrowed until |release_callback| runs.
iree_status_t iree_hal_metal_buffer_create(
    iree_hal_buffer_placement_t placement, iree_hal_memory_access_t access,
    iree_hal_buffer_usage_t usage,
    iree_hal_metal_native_buffer_t* native_buffer,
    iree_device_size_t allocation_size, iree_device_size_t byte_offset,
    iree_device_size_t byte_length,
    iree_hal_buffer_release_callback_t release_callback,
    iree_allocator_t host_allocator, iree_hal_buffer_t** out_buffer);

// A range of a buffer with memory, as seen by the host and the GPU.
typedef struct iree_hal_metal_buffer_span_t {
  uint8_t* host_pointer;
  uint64_t device_address;
  iree_device_size_t byte_length;
} iree_hal_metal_buffer_span_t;

// Resolves a range of |buffer|. Fails if it is out of bounds or if the buffer
// is waiting for its allocation.
iree_status_t iree_hal_metal_buffer_resolve(
    const iree_hal_buffer_t* buffer, iree_device_size_t offset,
    iree_device_size_t length, iree_hal_metal_buffer_span_t* out_span);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_BUFFER_H_

// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Buffers returned by queue allocations before their memory exists.
//
// The queue commits memory once the allocation runs and decommits it when the
// deallocation does. Host access outside that interval fails with
// FAILED_PRECONDITION.

#ifndef IREE_HAL_DRIVER_METAL_TRANSIENT_BUFFER_H_
#define IREE_HAL_DRIVER_METAL_TRANSIENT_BUFFER_H_

#include "iree/hal/api.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Creates a buffer of |allocation_size| bytes without memory. |source_pool| is
// borrowed for the life of the buffer.
iree_status_t iree_hal_metal_transient_buffer_create(
    iree_hal_buffer_placement_t placement, iree_hal_memory_type_t memory_type,
    iree_hal_memory_access_t allowed_access,
    iree_hal_buffer_usage_t allowed_usage, iree_device_size_t allocation_size,
    iree_hal_pool_t* source_pool, iree_allocator_t host_allocator,
    iree_hal_buffer_t** out_buffer);

// Makes |backing| the memory of the buffer. Takes ownership of |reservation|
// and retains |backing|. Must be called at most once.
void iree_hal_metal_transient_buffer_commit(
    iree_hal_buffer_t* buffer, const iree_hal_pool_reservation_t* reservation,
    iree_hal_buffer_t* backing);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_TRANSIENT_BUFFER_H_

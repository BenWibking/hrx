// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Queue-ordered allocation of several buffers, all or nothing.

#ifndef IREE_HAL_DRIVER_METAL_ALLOCATION_H_
#define IREE_HAL_DRIVER_METAL_ALLOCATION_H_

#include "iree/async/frontier_tracker.h"
#include "iree/hal/api.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

typedef struct iree_hal_metal_allocation_t iree_hal_metal_allocation_t;

// Receives the owned result. The allocation may be destroyed from here.
typedef void (*iree_hal_metal_allocation_callback_t)(void* user_data,
                                                     iree_status_t status);

// Validates |requests| and creates one buffer without memory for each.
// |pool| and |frontier_tracker| are borrowed. The caller gets a reference to
// each of |out_buffers| and the allocation keeps another.
iree_status_t iree_hal_metal_allocation_create(
    const iree_hal_queue_family_t* queue_family,
    iree_async_frontier_tracker_t* frontier_tracker, iree_hal_pool_t* pool,
    iree_host_size_t request_count,
    const iree_hal_pool_reservation_request_t* requests,
    iree_allocator_t host_allocator, iree_hal_buffer_t** out_buffers,
    iree_hal_metal_allocation_t** out_allocation);

// Commits memory to every buffer, waiting for the pool if it has none left.
// |callback| runs exactly once, possibly before this returns.
void iree_hal_metal_allocation_start(
    iree_hal_metal_allocation_t* allocation,
    iree_hal_metal_allocation_callback_t callback, void* user_data);

// Must not be called between starting and the callback.
void iree_hal_metal_allocation_destroy(iree_hal_metal_allocation_t* allocation);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_ALLOCATION_H_

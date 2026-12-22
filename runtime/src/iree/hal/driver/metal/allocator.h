// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef IREE_HAL_DRIVER_METAL_ALLOCATOR_H_
#define IREE_HAL_DRIVER_METAL_ALLOCATOR_H_

#include "iree/hal/api.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Creates an allocator that only describes the shared heap. Buffers come from
// pools.
iree_status_t iree_hal_metal_allocator_create(
    uint64_t maximum_buffer_length, iree_allocator_t host_allocator,
    iree_hal_allocator_t** out_allocator);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_ALLOCATOR_H_

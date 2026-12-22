// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef IREE_HAL_DRIVER_METAL_DEVICE_H_
#define IREE_HAL_DRIVER_METAL_DEVICE_H_

#include "iree/hal/api.h"
#include "iree/hal/driver/metal/native.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Creates a HAL device for the Metal device described by |native_info|.
iree_status_t iree_hal_metal_device_create(
    iree_string_view_t identifier,
    const iree_hal_metal_native_device_info_t* native_info,
    const iree_hal_device_create_params_t* create_params,
    iree_allocator_t host_allocator, iree_hal_device_t** out_device);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_DEVICE_H_

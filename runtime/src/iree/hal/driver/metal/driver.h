// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Metal HAL driver for Apple GPUs, requiring macOS 26 and GPU family 7.

#ifndef IREE_HAL_DRIVER_METAL_DRIVER_H_
#define IREE_HAL_DRIVER_METAL_DRIVER_H_

#include "iree/base/api.h"
#include "iree/hal/api.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Creates a driver whose devices are named |identifier|. A device path is the
// decimal index of a device in enumeration order; the empty path selects the
// system default.
IREE_API_EXPORT iree_status_t iree_hal_metal_driver_create(
    iree_string_view_t identifier, iree_allocator_t host_allocator,
    iree_hal_driver_t** out_driver);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_DRIVER_H_

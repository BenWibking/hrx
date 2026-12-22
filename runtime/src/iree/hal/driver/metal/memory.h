// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Slab pools over shared MTLBuffer storage.

#ifndef IREE_HAL_DRIVER_METAL_MEMORY_H_
#define IREE_HAL_DRIVER_METAL_MEMORY_H_

#include "iree/hal/api.h"
#include "iree/hal/driver/metal/native.h"
#include "iree/hal/memory/slab_provider.h"
#include "iree/hal/memory_backend.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// The CPU and GPU share one physical memory, so there is a single heap.
#define IREE_HAL_METAL_MEMORY_TYPE                                       \
  (IREE_HAL_MEMORY_TYPE_DEVICE_LOCAL | IREE_HAL_MEMORY_TYPE_HOST_LOCAL | \
   IREE_HAL_MEMORY_TYPE_HOST_COHERENT | IREE_HAL_MEMORY_TYPE_HOST_CACHED)

// Usage supported by every allocation.
#define IREE_HAL_METAL_BUFFER_USAGE                                  \
  (IREE_HAL_BUFFER_USAGE_TRANSFER | IREE_HAL_BUFFER_USAGE_DISPATCH | \
   IREE_HAL_BUFFER_USAGE_SHARING_EXPORT |                            \
   IREE_HAL_BUFFER_USAGE_SHARING_CONCURRENT |                        \
   IREE_HAL_BUFFER_USAGE_SHARING_IMMUTABLE |                         \
   IREE_HAL_BUFFER_USAGE_MAPPING_SCOPED |                            \
   IREE_HAL_BUFFER_USAGE_MAPPING_PERSISTENT |                        \
   IREE_HAL_BUFFER_USAGE_MAPPING_OPTIONAL |                          \
   IREE_HAL_BUFFER_USAGE_MAPPING_ACCESS_RANDOM |                     \
   IREE_HAL_BUFFER_USAGE_MAPPING_ACCESS_SEQUENTIAL_WRITE)

// CPU mapping guarantees of every allocation.
#define IREE_HAL_METAL_HOST_PROPERTIES         \
  (IREE_HAL_HOST_MEMORY_PROPERTY_READ_CACHED | \
   IREE_HAL_HOST_MEMORY_PROPERTY_WRITE_BACK)

// Returns whether memory of |storage_class| can be imported and exported.
bool iree_hal_metal_external_storage_class_is_supported(
    iree_hal_external_storage_class_t storage_class);

// Native resources used to construct pools. The containing device outlives
// every pool.
typedef struct iree_hal_metal_memory_backend_t {
  // Generic backend and pool factory.
  iree_hal_memory_backend_t base;
  // Device owning this backend.
  iree_hal_device_t* device;
  // Owned provider shared by all pools of the device.
  iree_hal_slab_provider_t* slab_provider;
  // Owned notification signaled when capacity returns to a pool.
  iree_async_notification_t* notification;
  // Queries completion of queue epochs.
  iree_hal_pool_epoch_query_t epoch_query;
} iree_hal_metal_memory_backend_t;

// Initializes |out_backend|, which must be zeroed. It can be deinitialized
// after a failure.
iree_status_t iree_hal_metal_memory_backend_initialize(
    iree_hal_device_t* device, iree_hal_metal_native_device_t* native_device,
    const iree_hal_metal_native_device_info_t* native_info,
    iree_async_proactor_t* proactor, iree_hal_pool_epoch_query_t epoch_query,
    iree_allocator_t host_allocator,
    iree_hal_metal_memory_backend_t* out_backend);

void iree_hal_metal_memory_backend_deinitialize(
    iree_hal_metal_memory_backend_t* backend);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_MEMORY_H_

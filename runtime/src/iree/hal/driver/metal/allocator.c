// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/allocator.h"

#include "iree/hal/driver/metal/memory.h"

typedef struct iree_hal_metal_allocator_t {
  // Common resource state.
  iree_hal_resource_t resource;
  // Allocator of this object.
  iree_allocator_t host_allocator;
  // Largest single allocation in bytes.
  uint64_t maximum_buffer_length;
} iree_hal_metal_allocator_t;

static const iree_hal_allocator_vtable_t iree_hal_metal_allocator_vtable;

iree_status_t iree_hal_metal_allocator_create(
    uint64_t maximum_buffer_length, iree_allocator_t host_allocator,
    iree_hal_allocator_t** out_allocator) {
  iree_hal_metal_allocator_t* allocator = NULL;
  IREE_RETURN_IF_ERROR(iree_allocator_malloc(host_allocator, sizeof(*allocator),
                                             (void**)&allocator));
  iree_hal_resource_initialize(&iree_hal_metal_allocator_vtable,
                               &allocator->resource);
  allocator->host_allocator = host_allocator;
  allocator->maximum_buffer_length = maximum_buffer_length;
  *out_allocator = (iree_hal_allocator_t*)allocator;
  return iree_ok_status();
}

static void iree_hal_metal_allocator_destroy(
    iree_hal_allocator_t* IREE_RESTRICT base_allocator) {
  iree_hal_metal_allocator_t* allocator =
      (iree_hal_metal_allocator_t*)base_allocator;
  iree_allocator_free(allocator->host_allocator, allocator);
}

static iree_allocator_t iree_hal_metal_allocator_host_allocator(
    const iree_hal_allocator_t* IREE_RESTRICT base_allocator) {
  return ((const iree_hal_metal_allocator_t*)base_allocator)->host_allocator;
}

// Pools report their own statistics.
static void iree_hal_metal_allocator_query_statistics(
    iree_hal_allocator_t* IREE_RESTRICT base_allocator,
    iree_hal_allocator_statistics_t* IREE_RESTRICT out_statistics) {}

static iree_status_t iree_hal_metal_allocator_query_memory_heaps(
    iree_hal_allocator_t* IREE_RESTRICT base_allocator,
    iree_host_size_t capacity,
    iree_hal_allocator_memory_heap_t* IREE_RESTRICT heaps,
    iree_host_size_t* IREE_RESTRICT out_count) {
  const iree_hal_metal_allocator_t* allocator =
      (const iree_hal_metal_allocator_t*)base_allocator;
  *out_count = 1;
  if (capacity < 1) {
    return iree_status_from_code(IREE_STATUS_OUT_OF_RANGE);
  }
  heaps[0] = (iree_hal_allocator_memory_heap_t){
      .type = IREE_HAL_METAL_MEMORY_TYPE,
      .allowed_usage = IREE_HAL_METAL_BUFFER_USAGE,
      .max_allocation_size = allocator->maximum_buffer_length,
      .min_alignment = IREE_HAL_METAL_NATIVE_PAGE_SIZE,
  };
  return iree_ok_status();
}

static const iree_hal_allocator_vtable_t iree_hal_metal_allocator_vtable = {
    .destroy = iree_hal_metal_allocator_destroy,
    .host_allocator = iree_hal_metal_allocator_host_allocator,
    .query_statistics = iree_hal_metal_allocator_query_statistics,
    .query_memory_heaps = iree_hal_metal_allocator_query_memory_heaps,
};

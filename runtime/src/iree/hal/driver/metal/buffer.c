// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/buffer.h"

#include "iree/hal/driver/metal/memory.h"

typedef struct iree_hal_metal_buffer_t {
  // Common buffer state.
  iree_hal_buffer_t base;
  // Allocator of this object.
  iree_allocator_t host_allocator;
  // Addresses of byte zero of the native allocation.
  iree_hal_buffer_native_binding_t
      bindings[IREE_HAL_METAL_BUFFER_BINDING_COUNT];
  // Notified when the view no longer uses the native allocation.
  iree_hal_buffer_release_callback_t release_callback;
} iree_hal_metal_buffer_t;

static const iree_hal_buffer_vtable_t iree_hal_metal_buffer_vtable;

const iree_hal_buffer_binding_layout_t* iree_hal_metal_buffer_binding_layout(
    void) {
  static const uint16_t types[] = {
      [IREE_HAL_METAL_BUFFER_BINDING_HOST] = IREE_HAL_BUFFER_INTERFACE_HOST,
      [IREE_HAL_METAL_BUFFER_BINDING_DEVICE] =
          IREE_HAL_BUFFER_INTERFACE_DEVICE_ADDRESS,
  };
  static const iree_hal_buffer_binding_layout_t layout = {
      .byte_length = sizeof(iree_hal_buffer_native_binding_t) *
                     IREE_HAL_METAL_BUFFER_BINDING_COUNT,
      .binding_count = IREE_HAL_METAL_BUFFER_BINDING_COUNT,
      .host_binding_index = IREE_HAL_METAL_BUFFER_BINDING_HOST,
      .types = types,
  };
  return &layout;
}

iree_status_t iree_hal_metal_buffer_create(
    iree_hal_buffer_placement_t placement, iree_hal_memory_access_t access,
    iree_hal_buffer_usage_t usage,
    iree_hal_metal_native_buffer_t* native_buffer,
    iree_device_size_t allocation_size, iree_device_size_t byte_offset,
    iree_device_size_t byte_length,
    iree_hal_buffer_release_callback_t release_callback,
    iree_allocator_t host_allocator, iree_hal_buffer_t** out_buffer) {
  *out_buffer = NULL;
  iree_hal_metal_buffer_t* buffer = NULL;
  IREE_RETURN_IF_ERROR(
      iree_allocator_malloc(host_allocator, sizeof(*buffer), (void**)&buffer));
  memset(buffer, 0, sizeof(*buffer));
  iree_hal_buffer_initialize(placement, &buffer->base, allocation_size,
                             byte_offset, byte_length,
                             IREE_HAL_METAL_MEMORY_TYPE, access, usage,
                             &iree_hal_metal_buffer_vtable, &buffer->base);
  buffer->host_allocator = host_allocator;
  buffer->bindings[IREE_HAL_METAL_BUFFER_BINDING_HOST].host_pointer =
      iree_hal_metal_native_buffer_contents(native_buffer);
  buffer->bindings[IREE_HAL_METAL_BUFFER_BINDING_DEVICE].device_address =
      iree_hal_metal_native_buffer_device_address(native_buffer);
  buffer->base.memory.bindings = buffer->bindings;
  buffer->base.memory.binding_offset = byte_offset;
  buffer->base.memory.offset = byte_offset;
  buffer->base.host_binding_index = IREE_HAL_METAL_BUFFER_BINDING_HOST;
  buffer->release_callback = release_callback;
  *out_buffer = &buffer->base;
  return iree_ok_status();
}

static void iree_hal_metal_buffer_destroy(iree_hal_buffer_t* base_buffer) {
  iree_hal_metal_buffer_t* buffer = (iree_hal_metal_buffer_t*)base_buffer;
  iree_allocator_t host_allocator = buffer->host_allocator;
  if (buffer->release_callback.fn) {
    buffer->release_callback.fn(buffer->release_callback.user_data,
                                base_buffer);
  }
  iree_allocator_free(host_allocator, buffer);
}

static iree_status_t iree_hal_metal_buffer_export_range(
    iree_hal_buffer_t* base_buffer, iree_device_size_t local_byte_offset,
    iree_device_size_t local_byte_length,
    iree_hal_external_storage_class_t requested_class,
    iree_hal_external_storage_t* out_storage,
    iree_hal_buffer_range_t* out_logical_range) {
  iree_hal_metal_buffer_t* buffer = (iree_hal_metal_buffer_t*)base_buffer;
  if (!iree_hal_metal_external_storage_class_is_supported(requested_class)) {
    return iree_make_status(IREE_STATUS_UNAVAILABLE,
                            "Metal buffers export portable host pointers only");
  }
  IREE_RETURN_IF_ERROR(
      iree_hal_buffer_validate_usage(iree_hal_buffer_allowed_usage(base_buffer),
                                     IREE_HAL_BUFFER_USAGE_MAPPING_PERSISTENT));
  const iree_hal_buffer_backing_facts_t* backing = base_buffer->memory.backing;
  out_storage->storage_class = requested_class;
  out_storage->byte_length = base_buffer->allocation_size;
  out_storage->host_properties =
      backing ? backing->host_properties : IREE_HAL_METAL_HOST_PROPERTIES;
  out_storage->maintenance_range =
      backing ? backing->maintenance_range
              : iree_hal_make_buffer_range(0, base_buffer->allocation_size);
  if (backing) {
    out_storage->physical_backing_id = backing->physical_backing_id;
  }
  out_storage->payload.host_pointer =
      buffer->bindings[IREE_HAL_METAL_BUFFER_BINDING_HOST].host_pointer;
  *out_logical_range =
      iree_hal_make_buffer_range(local_byte_offset, local_byte_length);
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_buffer_map_range(
    iree_hal_buffer_t* base_buffer, iree_hal_mapping_mode_t mapping_mode,
    iree_hal_memory_access_t memory_access, iree_hal_buffer_map_flags_t flags,
    iree_device_size_t local_byte_offset, iree_device_size_t local_byte_length,
    iree_hal_buffer_mapping_t* mapping) {
  iree_hal_metal_buffer_t* buffer = (iree_hal_metal_buffer_t*)base_buffer;
  mapping->contents = iree_make_byte_span(
      buffer->bindings[IREE_HAL_METAL_BUFFER_BINDING_HOST].host_pointer +
          local_byte_offset,
      (iree_host_size_t)local_byte_length);
  return iree_ok_status();
}

// Shared storage stays mapped for its whole lifetime.
static iree_status_t iree_hal_metal_buffer_unmap_range(
    iree_hal_buffer_t* base_buffer, iree_device_size_t local_byte_offset,
    iree_device_size_t local_byte_length, iree_hal_buffer_mapping_t* mapping) {
  return iree_ok_status();
}

// Shared storage is coherent, so maintenance only orders this thread's
// accesses.
static iree_status_t iree_hal_metal_buffer_invalidate_range(
    iree_hal_buffer_t* base_buffer, iree_device_size_t local_byte_offset,
    iree_device_size_t local_byte_length) {
  iree_atomic_thread_fence(iree_memory_order_acquire);
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_buffer_flush_range(
    iree_hal_buffer_t* base_buffer, iree_device_size_t local_byte_offset,
    iree_device_size_t local_byte_length) {
  iree_atomic_thread_fence(iree_memory_order_release);
  return iree_ok_status();
}

iree_status_t iree_hal_metal_buffer_resolve(
    const iree_hal_buffer_t* buffer, iree_device_size_t offset,
    iree_device_size_t length, iree_hal_metal_buffer_span_t* out_span) {
  IREE_RETURN_IF_ERROR(iree_hal_buffer_calculate_range(
      /*base_offset=*/0, iree_hal_buffer_byte_length(buffer), offset, length,
      &offset, &length));
  const iree_hal_buffer_native_binding_slot_t host_slot = {
      .index = IREE_HAL_METAL_BUFFER_BINDING_HOST,
      .type = IREE_HAL_BUFFER_INTERFACE_HOST,
  };
  const iree_hal_buffer_native_binding_slot_t device_slot = {
      .index = IREE_HAL_METAL_BUFFER_BINDING_DEVICE,
      .type = IREE_HAL_BUFFER_INTERFACE_DEVICE_ADDRESS,
  };
  const uint64_t device_address =
      iree_hal_buffer_native_binding(buffer, device_slot).device_address;
  if (!device_address) {
    return iree_make_status(
        IREE_STATUS_FAILED_PRECONDITION,
        "buffer has no memory; its allocation must be waited for");
  }
  uint8_t* host_pointer =
      iree_hal_buffer_native_binding(buffer, host_slot).host_pointer;
  *out_span = (iree_hal_metal_buffer_span_t){
      .host_pointer = host_pointer + offset,
      .device_address = device_address + offset,
      .byte_length = length,
  };
  return iree_ok_status();
}

static const iree_hal_buffer_vtable_t iree_hal_metal_buffer_vtable = {
    .destroy = iree_hal_metal_buffer_destroy,
    .export_range = iree_hal_metal_buffer_export_range,
    .map_range = iree_hal_metal_buffer_map_range,
    .unmap_range = iree_hal_metal_buffer_unmap_range,
    .invalidate_range = iree_hal_metal_buffer_invalidate_range,
    .flush_range = iree_hal_metal_buffer_flush_range,
};

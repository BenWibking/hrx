// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/driver.h"

#include "iree/hal/driver/metal/device.h"
#include "iree/hal/driver/metal/native.h"

typedef struct iree_hal_metal_driver_t {
  // Common resource state.
  iree_hal_resource_t resource;
  // Allocator of this object.
  iree_allocator_t host_allocator;
  // Name given to devices, stored after this struct.
  iree_string_view_t identifier;
  // Number of |device_infos|.
  iree_host_size_t device_count;
  // Devices found when the driver was created, the system default first.
  iree_hal_metal_native_device_info_t
      device_infos[IREE_HAL_METAL_NATIVE_MAX_DEVICE_COUNT];
} iree_hal_metal_driver_t;

static const iree_hal_driver_vtable_t iree_hal_metal_driver_vtable;

static iree_hal_metal_driver_t* iree_hal_metal_driver_cast(
    iree_hal_driver_t* base_value) {
  IREE_HAL_ASSERT_TYPE(base_value, &iree_hal_metal_driver_vtable);
  return (iree_hal_metal_driver_t*)base_value;
}

IREE_API_EXPORT iree_status_t iree_hal_metal_driver_create(
    iree_string_view_t identifier, iree_allocator_t host_allocator,
    iree_hal_driver_t** out_driver) {
  IREE_ASSERT_ARGUMENT(out_driver);
  IREE_TRACE_ZONE_BEGIN(z0);
  *out_driver = NULL;
  iree_hal_metal_driver_t* driver = NULL;
  const iree_host_size_t total_size = sizeof(*driver) + identifier.size;
  IREE_RETURN_AND_END_ZONE_IF_ERROR(
      z0, iree_allocator_malloc(host_allocator, total_size, (void**)&driver));
  memset(driver, 0, total_size);
  iree_hal_resource_initialize(&iree_hal_metal_driver_vtable,
                               &driver->resource);
  driver->host_allocator = host_allocator;
  iree_string_view_append_to_buffer(identifier, &driver->identifier,
                                    (char*)driver + sizeof(*driver));
  iree_hal_metal_native_enumerate_devices(driver->device_infos,
                                          &driver->device_count);
  *out_driver = (iree_hal_driver_t*)driver;
  IREE_TRACE_ZONE_END(z0);
  return iree_ok_status();
}

static void iree_hal_metal_driver_destroy(iree_hal_driver_t* base_driver) {
  iree_hal_metal_driver_t* driver = iree_hal_metal_driver_cast(base_driver);
  iree_allocator_free(driver->host_allocator, driver);
}

static iree_status_t iree_hal_metal_driver_query_available_devices(
    iree_hal_driver_t* base_driver, iree_string_view_t driver_name,
    iree_allocator_t host_allocator, iree_host_size_t* out_device_info_count,
    iree_hal_device_info_t** out_device_infos) {
  static const char paths[] = "01234567";
  static_assert(sizeof(paths) - 1 == IREE_HAL_METAL_NATIVE_MAX_DEVICE_COUNT,
                "every device needs a path");
  iree_hal_metal_driver_t* driver = iree_hal_metal_driver_cast(base_driver);
  iree_host_size_t names_length = 0;
  for (iree_host_size_t i = 0; i < driver->device_count; ++i) {
    names_length += strlen(driver->device_infos[i].name);
  }
  // The caller frees one allocation, so names follow the array.
  iree_hal_device_info_t* infos = NULL;
  const iree_host_size_t infos_length = driver->device_count * sizeof(*infos);
  IREE_RETURN_IF_ERROR(iree_allocator_malloc(
      host_allocator, iree_max(infos_length + names_length, 1),
      (void**)&infos));
  char* names = (char*)infos + infos_length;
  for (iree_host_size_t i = 0; i < driver->device_count; ++i) {
    infos[i] = (iree_hal_device_info_t){
        .device_id = (iree_hal_device_id_t)driver->device_infos[i].registry_id,
        .path = iree_make_string_view(&paths[i], 1),
    };
    names += iree_string_view_append_to_buffer(
        iree_make_cstring_view(driver->device_infos[i].name), &infos[i].name,
        names);
  }
  *out_device_info_count = driver->device_count;
  *out_device_infos = infos;
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_driver_lookup_device(
    const iree_hal_metal_driver_t* driver, iree_hal_device_id_t device_id,
    const iree_hal_metal_native_device_info_t** out_info) {
  for (iree_host_size_t i = 0; i < driver->device_count; ++i) {
    if (device_id == IREE_HAL_DEVICE_ID_DEFAULT ||
        device_id == driver->device_infos[i].registry_id) {
      *out_info = &driver->device_infos[i];
      return iree_ok_status();
    }
  }
  if (!driver->device_count) {
    return iree_make_status(IREE_STATUS_UNAVAILABLE,
                            "no GPU supports Metal 4 and Apple GPU family 7");
  }
  return iree_make_status(IREE_STATUS_NOT_FOUND,
                          "no Metal device with id 0x%016" PRIx64,
                          (uint64_t)device_id);
}

static iree_status_t iree_hal_metal_driver_dump_device_info(
    iree_hal_driver_t* base_driver, iree_hal_device_id_t device_id,
    iree_string_builder_t* builder) {
  const iree_hal_metal_native_device_info_t* info = NULL;
  IREE_RETURN_IF_ERROR(iree_hal_metal_driver_lookup_device(
      iree_hal_metal_driver_cast(base_driver), device_id, &info));
  return iree_string_builder_append_format(
      builder,
      "- name: %s\n- gpu-family: apple%u\n- working-set: %" PRIu64
      " bytes\n- maximum-buffer: %" PRIu64 " bytes\n",
      info->name, info->gpu_family, info->working_set_size,
      info->maximum_buffer_length);
}

static iree_status_t iree_hal_metal_driver_create_device_by_id(
    iree_hal_driver_t* base_driver, iree_hal_device_id_t device_id,
    iree_host_size_t param_count, const iree_string_pair_t* params,
    const iree_hal_device_create_params_t* create_params,
    iree_allocator_t host_allocator, iree_hal_device_t** out_device) {
  iree_hal_metal_driver_t* driver = iree_hal_metal_driver_cast(base_driver);
  if (param_count) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "Metal devices have no parameter '%.*s'",
                            (int)params[0].key.size, params[0].key.data);
  }
  const iree_hal_metal_native_device_info_t* info = NULL;
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_driver_lookup_device(driver, device_id, &info));
  return iree_hal_metal_device_create(driver->identifier, info, create_params,
                                      host_allocator, out_device);
}

static iree_status_t iree_hal_metal_driver_create_device_by_path(
    iree_hal_driver_t* base_driver, iree_string_view_t driver_name,
    iree_string_view_t device_path, iree_host_size_t param_count,
    const iree_string_pair_t* params,
    const iree_hal_device_create_params_t* create_params,
    iree_allocator_t host_allocator, iree_hal_device_t** out_device) {
  iree_hal_metal_driver_t* driver = iree_hal_metal_driver_cast(base_driver);
  iree_hal_device_id_t device_id = IREE_HAL_DEVICE_ID_DEFAULT;
  if (!iree_string_view_is_empty(device_path)) {
    uint32_t index = 0;
    if (!iree_string_view_atoi_uint32(device_path, &index) ||
        index >= driver->device_count) {
      return iree_make_status(
          IREE_STATUS_NOT_FOUND,
          "no Metal device '%.*s'; paths are indices below %" PRIhsz,
          (int)device_path.size, device_path.data, driver->device_count);
    }
    device_id = (iree_hal_device_id_t)driver->device_infos[index].registry_id;
  }
  return iree_hal_metal_driver_create_device_by_id(
      base_driver, device_id, param_count, params, create_params,
      host_allocator, out_device);
}

static const iree_hal_driver_vtable_t iree_hal_metal_driver_vtable = {
    .destroy = iree_hal_metal_driver_destroy,
    .query_available_devices = iree_hal_metal_driver_query_available_devices,
    .dump_device_info = iree_hal_metal_driver_dump_device_info,
    .create_device_by_id = iree_hal_metal_driver_create_device_by_id,
    .create_device_by_path = iree_hal_metal_driver_create_device_by_path,
};

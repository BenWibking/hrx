// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/device.h"

#include "iree/async/frontier_tracker.h"
#include "iree/async/util/proactor_pool.h"
#include "iree/hal/driver/metal/allocator.h"
#include "iree/hal/driver/metal/command_buffer.h"
#include "iree/hal/driver/metal/executable.h"
#include "iree/hal/driver/metal/memory.h"
#include "iree/hal/driver/metal/queue.h"
#include "iree/hal/utils/device_spec_builder.h"
#include "iree/hal/utils/file_registry.h"
#include "iree/hal/utils/host_semaphore.h"

typedef struct iree_hal_metal_device_t {
  // Common resource state.
  iree_hal_resource_t resource;
  // Allocator of this object.
  iree_allocator_t host_allocator;
  // Driver-assigned name stored after this struct.
  iree_string_view_t identifier;
  // Facts captured at enumeration.
  iree_hal_metal_native_device_info_t native_info;
  // Owned native device.
  iree_hal_metal_native_device_t* native_device;
  // Retained so its threads outlive all semaphores.
  iree_async_proactor_pool_t* proactor_pool;
  // Borrowed from |proactor_pool|.
  iree_async_proactor_t* proactor;
  // Optional provider of collective channels.
  iree_hal_channel_provider_t* channel_provider;
  // Immutable facts reported to applications.
  iree_hal_device_spec_t* device_spec;
  // Describes the shared heap.
  iree_hal_allocator_t* device_allocator;
  // Source of all pools.
  iree_hal_metal_memory_backend_t memory_backend;
  // Place in the device group; zero until assigned.
  iree_hal_device_topology_info_t topology_info;
  // Retained tracker of the group while a topology is assigned.
  iree_async_frontier_tracker_t* frontier_tracker;
  // The only queue family.
  iree_hal_queue_family_t queue_family;
  // Whether |queue| is initialized.
  bool has_queue;
  // Runs the work of all queues.
  iree_hal_metal_queue_t queue;
} iree_hal_metal_device_t;

static const iree_hal_device_vtable_t iree_hal_metal_device_vtable;

static iree_hal_metal_device_t* iree_hal_metal_device_cast(
    iree_hal_device_t* base_value) {
  IREE_HAL_ASSERT_TYPE(base_value, &iree_hal_metal_device_vtable);
  return (iree_hal_metal_device_t*)base_value;
}

//===----------------------------------------------------------------------===//
// Device spec
//===----------------------------------------------------------------------===//

static iree_status_t iree_hal_metal_device_spec_set_identity(
    iree_string_view_t identifier,
    const iree_hal_metal_native_device_info_t* native_info,
    iree_hal_device_spec_builder_t* builder) {
  const iree_string_view_t display_name =
      iree_make_cstring_view(native_info->name);
  const iree_hal_physical_device_spec_t physical_device = {
      .identity =
          {
              .display_name = display_name,
              .backend_path = identifier,
          },
      .partition_count = 1,
      .physical_device_affinity = 1ull,
  };
  const iree_hal_device_identity_spec_t identity = {
      .logical_device_id = identifier,
      .display_name = display_name,
      .driver_id = IREE_SV("metal"),
      .backend_id = IREE_SV("metal"),
      .physical_device_count = 1,
      .physical_devices = &physical_device,
  };
  return iree_hal_device_spec_builder_set_identity(builder, &identity);
}

static iree_status_t iree_hal_metal_device_spec_set_memory(
    const iree_hal_metal_native_device_info_t* native_info,
    iree_hal_device_spec_builder_t* builder) {
  const iree_hal_memory_heap_spec_t heap = {
      .name = IREE_SV("shared"),
      .capacity_bytes = native_info->working_set_size,
      .allocation_granularity = IREE_HAL_METAL_NATIVE_PAGE_SIZE,
      .allocation_alignment = IREE_HAL_METAL_NATIVE_PAGE_SIZE,
      .maximum_allocation_size = native_info->maximum_buffer_length,
      .physical_device_affinity = 1ull,
  };
  const iree_hal_memory_type_spec_t memory_type = {
      .heap_index = 0,
      .memory_type = IREE_HAL_METAL_MEMORY_TYPE,
      .allowed_buffer_usage = IREE_HAL_METAL_BUFFER_USAGE,
      .allowed_memory_access = IREE_HAL_MEMORY_ACCESS_ALL,
      .minimum_alignment = IREE_HAL_METAL_NATIVE_PAGE_SIZE,
      .optimal_transfer_granularity = 1,
  };
  const iree_hal_device_memory_spec_t memory = {
      .heap_count = 1,
      .heaps = &heap,
      .memory_type_count = 1,
      .memory_types = &memory_type,
  };
  return iree_hal_device_spec_builder_set_memory(builder, &memory);
}

static iree_status_t iree_hal_metal_device_spec_set_queues(
    iree_hal_device_spec_builder_t* builder) {
  const iree_hal_queue_priority_t priority = IREE_HAL_QUEUE_PRIORITY_NORMAL;
  const iree_hal_queue_family_spec_t family = {
      .name = IREE_SV("compute"),
      .provisioned_queue_count = IREE_HAL_METAL_QUEUE_PORT_COUNT,
      .maximum_queue_count = IREE_HAL_METAL_QUEUE_PORT_COUNT,
      .priority_count = 1,
      .priorities = &priority,
      .physical_device_affinity = 1ull,
      .role_flags = IREE_HAL_QUEUE_FAMILY_ROLE_FLAG_DISPATCH |
                    IREE_HAL_QUEUE_FAMILY_ROLE_FLAG_TRANSFER |
                    IREE_HAL_QUEUE_FAMILY_ROLE_FLAG_HOST_CALL,
  };
  const iree_hal_device_queue_spec_t queues = {
      .family_count = 1,
      .families = &family,
  };
  return iree_hal_device_spec_builder_set_queues(builder, &queues);
}

static iree_status_t iree_hal_metal_device_spec_set_dispatch(
    const iree_hal_metal_native_device_info_t* native_info,
    iree_hal_device_spec_builder_t* builder) {
  const uint32_t* maximum_size = native_info->maximum_threadgroup_size;
  const iree_hal_device_dispatch_spec_t dispatch = {
      .launch =
          {
              // Metal limits the total to the largest single dimension.
              .maximum_workgroup_invocations = iree_max(
                  maximum_size[0], iree_max(maximum_size[1], maximum_size[2])),
              .maximum_workgroup_size = {maximum_size[0], maximum_size[1],
                                         maximum_size[2]},
              .maximum_workgroup_count = {UINT32_MAX, UINT32_MAX, UINT32_MAX},
          },
      // All Apple GPUs from family 7 run compute kernels 32 wide.
      .subgroup =
          {
              .default_size = 32,
              .minimum_size = 32,
              .maximum_size = 32,
              .supported_size_mask = 1ull << 32,
          },
      .execution =
          {
              .group_count = 1,
              .maximum_workgroup_local_memory_size =
                  native_info->threadgroup_memory_length,
          },
      .addressing =
          {
              .pointer_size_bits = 64,
              .address_space_bits = 64,
              .minimum_buffer_device_address_alignment = 1,
          },
  };
  return iree_hal_device_spec_builder_set_dispatch(builder, &dispatch);
}

static iree_status_t iree_hal_metal_device_spec_create(
    iree_string_view_t identifier,
    const iree_hal_metal_native_device_info_t* native_info,
    iree_allocator_t host_allocator, iree_hal_device_spec_t** out_spec) {
  // Newer families run apple7 code, the only profile compilers target today.
  // It is exact because nothing else would suit the device better, and because
  // applications identify the device by its exact target.
  const iree_hal_executable_target_t target = {
      .family = IREE_SV("air"),
      .target_key = IREE_SV("apple7"),
      .kind = IREE_HAL_EXECUTABLE_TARGET_KIND_EXACT,
      .priority = 100,
      .physical_device_affinity = 1ull,
  };
  iree_hal_device_spec_builder_t builder;
  iree_hal_device_spec_builder_initialize(host_allocator, &builder);
  iree_status_t status = iree_hal_metal_device_spec_set_identity(
      identifier, native_info, &builder);
  if (iree_status_is_ok(status)) {
    status = iree_hal_metal_device_spec_set_memory(native_info, &builder);
  }
  if (iree_status_is_ok(status)) {
    status = iree_hal_metal_device_spec_set_queues(&builder);
  }
  if (iree_status_is_ok(status)) {
    status = iree_hal_metal_device_spec_set_dispatch(native_info, &builder);
  }
  if (iree_status_is_ok(status)) {
    status =
        iree_hal_device_spec_builder_add_executable_target(&builder, &target);
  }
  if (iree_status_is_ok(status)) {
    status = iree_hal_device_spec_builder_finalize(&builder, out_spec);
  }
  iree_hal_device_spec_builder_deinitialize(&builder);
  return status;
}

//===----------------------------------------------------------------------===//
// iree_hal_metal_device_t
//===----------------------------------------------------------------------===//

static bool iree_hal_metal_device_query_epoch(void* user_data,
                                              iree_async_axis_t axis,
                                              uint64_t epoch) {
  const iree_hal_metal_device_t* device = user_data;
  return device->frontier_tracker && iree_async_frontier_tracker_query_epoch(
                                         device->frontier_tracker, axis, epoch);
}

// Creates everything |device| owns. Destruction handles partial results.
static iree_status_t iree_hal_metal_device_initialize(
    iree_hal_metal_device_t* device) {
  iree_hal_device_t* base_device = (iree_hal_device_t*)device;
  IREE_RETURN_IF_ERROR(iree_async_proactor_pool_get(device->proactor_pool, 0,
                                                    &device->proactor));
  IREE_RETURN_IF_ERROR(iree_hal_metal_native_device_create(
      device->native_info.registry_id, &device->native_device));
  IREE_RETURN_IF_ERROR(iree_hal_metal_device_spec_create(
      device->identifier, &device->native_info, device->host_allocator,
      &device->device_spec));
  IREE_RETURN_IF_ERROR(iree_hal_metal_allocator_create(
      device->native_info.maximum_buffer_length, device->host_allocator,
      &device->device_allocator));
  const iree_hal_pool_epoch_query_t epoch_query = {
      .fn = iree_hal_metal_device_query_epoch,
      .user_data = device,
  };
  IREE_RETURN_IF_ERROR(iree_hal_metal_memory_backend_initialize(
      base_device, device->native_device, &device->native_info,
      device->proactor, epoch_query, device->host_allocator,
      &device->memory_backend));
  iree_hal_queue_family_initialize(
      base_device, /*ordinal=*/0,
      &iree_hal_device_spec_queues(device->device_spec)->families[0],
      &device->queue_family);
  IREE_RETURN_IF_ERROR(iree_hal_metal_queue_initialize(
      &device->queue_family, device->native_device, device->proactor,
      device->host_allocator, &device->queue));
  device->has_queue = true;
  return iree_ok_status();
}

iree_status_t iree_hal_metal_device_create(
    iree_string_view_t identifier,
    const iree_hal_metal_native_device_info_t* native_info,
    const iree_hal_device_create_params_t* create_params,
    iree_allocator_t host_allocator, iree_hal_device_t** out_device) {
  IREE_TRACE_ZONE_BEGIN(z0);
  *out_device = NULL;
  IREE_RETURN_AND_END_ZONE_IF_ERROR(
      z0, iree_hal_device_create_params_verify_runtime_features(
              create_params, IREE_HAL_DEVICE_RUNTIME_FEATURE_FLAG_NONE));
  iree_hal_metal_device_t* device = NULL;
  const iree_host_size_t total_size = sizeof(*device) + identifier.size;
  IREE_RETURN_AND_END_ZONE_IF_ERROR(
      z0, iree_allocator_malloc(host_allocator, total_size, (void**)&device));
  memset(device, 0, total_size);
  iree_hal_resource_initialize(&iree_hal_metal_device_vtable,
                               &device->resource);
  device->host_allocator = host_allocator;
  iree_string_view_append_to_buffer(identifier, &device->identifier,
                                    (char*)device + sizeof(*device));
  device->native_info = *native_info;
  device->proactor_pool = create_params->proactor_pool;
  iree_async_proactor_pool_retain(device->proactor_pool);
  iree_status_t status = iree_hal_metal_device_initialize(device);
  if (iree_status_is_ok(status)) {
    *out_device = (iree_hal_device_t*)device;
  } else {
    iree_hal_device_release((iree_hal_device_t*)device);
  }
  IREE_TRACE_ZONE_END(z0);
  return status;
}

static void iree_hal_metal_device_clear_topology_info(
    iree_hal_metal_device_t* device) {
  if (device->frontier_tracker) {
    iree_async_frontier_tracker_retire_axis(
        device->frontier_tracker, device->topology_info.frontier.base_axis,
        iree_status_from_code(IREE_STATUS_CANCELLED));
    iree_async_frontier_tracker_release(device->frontier_tracker);
    device->frontier_tracker = NULL;
  }
  memset(&device->topology_info, 0, sizeof(device->topology_info));
}

static void iree_hal_metal_device_destroy(iree_hal_device_t* base_device) {
  iree_hal_metal_device_t* device = iree_hal_metal_device_cast(base_device);
  iree_allocator_t host_allocator = device->host_allocator;
  IREE_TRACE_ZONE_BEGIN(z0);
  if (device->has_queue) {
    iree_hal_metal_queue_deinitialize(&device->queue);
  }
  iree_hal_metal_device_clear_topology_info(device);
  iree_hal_metal_memory_backend_deinitialize(&device->memory_backend);
  iree_hal_allocator_release(device->device_allocator);
  iree_hal_channel_provider_release(device->channel_provider);
  iree_hal_device_spec_release(device->device_spec);
  iree_hal_metal_native_device_destroy(device->native_device);
  iree_async_proactor_pool_release(device->proactor_pool);
  iree_allocator_free(host_allocator, device);
  IREE_TRACE_ZONE_END(z0);
}

static iree_string_view_t iree_hal_metal_device_id(
    iree_hal_device_t* base_device) {
  return iree_hal_metal_device_cast(base_device)->identifier;
}

static iree_allocator_t iree_hal_metal_device_host_allocator(
    iree_hal_device_t* base_device) {
  return iree_hal_metal_device_cast(base_device)->host_allocator;
}

static iree_hal_allocator_t* iree_hal_metal_device_allocator(
    iree_hal_device_t* base_device) {
  return iree_hal_metal_device_cast(base_device)->device_allocator;
}

static void iree_hal_metal_device_replace_channel_provider(
    iree_hal_device_t* base_device, iree_hal_channel_provider_t* new_provider) {
  iree_hal_metal_device_t* device = iree_hal_metal_device_cast(base_device);
  iree_hal_channel_provider_retain(new_provider);
  iree_hal_channel_provider_release(device->channel_provider);
  device->channel_provider = new_provider;
}

// Nothing is cached.
static iree_status_t iree_hal_metal_device_trim(
    iree_hal_device_t* base_device) {
  return iree_ok_status();
}

static const iree_hal_device_spec_t* iree_hal_metal_device_spec(
    iree_hal_device_t* base_device) {
  return iree_hal_metal_device_cast(base_device)->device_spec;
}

static const iree_hal_memory_backend_t* iree_hal_metal_device_memory_backend(
    iree_hal_device_t* base_device) {
  return &iree_hal_metal_device_cast(base_device)->memory_backend.base;
}

static const iree_hal_queue_family_t* iree_hal_metal_device_queue_family(
    iree_hal_device_t* base_device,
    iree_hal_queue_family_ordinal_t family_ordinal) {
  iree_hal_metal_device_t* device = iree_hal_metal_device_cast(base_device);
  return family_ordinal == 0 ? &device->queue_family : NULL;
}

static iree_hal_queue_t* iree_hal_metal_device_queue(
    iree_hal_device_t* base_device,
    iree_hal_queue_family_ordinal_t family_ordinal,
    iree_hal_queue_ordinal_t queue_ordinal) {
  iree_hal_metal_device_t* device = iree_hal_metal_device_cast(base_device);
  return family_ordinal == 0 &&
                 queue_ordinal < IREE_ARRAYSIZE(device->queue.ports)
             ? &device->queue.ports[queue_ordinal].base
             : NULL;
}

static iree_status_t iree_hal_metal_device_sample_observation(
    iree_hal_device_t* base_device,
    iree_hal_device_observation_flags_t requested_flags,
    iree_hal_device_observation_t* out_observation) {
  if (iree_any_bit_set(requested_flags,
                       IREE_HAL_DEVICE_OBSERVATION_FLAG_MEMORY)) {
    return iree_hal_device_observation_populate_memory_total_from_spec(
        iree_hal_metal_device_spec(base_device), out_observation);
  }
  return iree_ok_status();
}

static const iree_hal_device_topology_info_t*
iree_hal_metal_device_topology_info(iree_hal_device_t* base_device) {
  return &iree_hal_metal_device_cast(base_device)->topology_info;
}

// Metal devices cannot reach each other's memory or events.
static iree_status_t iree_hal_metal_device_refine_topology_edge(
    iree_hal_device_t* src_device, iree_hal_device_t* dst_device,
    iree_hal_topology_edge_t* edge) {
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_device_assign_topology_info(
    iree_hal_device_t* base_device,
    const iree_hal_device_topology_info_t* topology_info) {
  iree_hal_metal_device_t* device = iree_hal_metal_device_cast(base_device);
  if (topology_info) {
    IREE_RETURN_IF_ERROR(iree_async_frontier_tracker_register_axis(
        topology_info->frontier.tracker, topology_info->frontier.base_axis,
        /*semaphore=*/NULL));
  }
  iree_hal_metal_queue_wait_idle(&device->queue);
  iree_hal_metal_queue_set_frontier(&device->queue, /*tracker=*/NULL,
                                    /*axis=*/0);
  iree_hal_metal_device_clear_topology_info(device);
  if (topology_info) {
    device->topology_info = *topology_info;
    device->frontier_tracker = topology_info->frontier.tracker;
    iree_async_frontier_tracker_retain(device->frontier_tracker);
    iree_hal_metal_queue_set_frontier(&device->queue, device->frontier_tracker,
                                      topology_info->frontier.base_axis);
  }
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_device_create_channel(
    iree_hal_device_t* base_device,
    iree_hal_queue_family_affinity_t queue_family_affinity,
    iree_hal_channel_params_t params, iree_hal_channel_t** out_channel) {
  return iree_make_status(IREE_STATUS_UNAVAILABLE,
                          "Metal devices have no collective channels");
}

static iree_status_t iree_hal_metal_device_create_command_buffer(
    iree_hal_device_t* base_device, const iree_hal_queue_family_t* queue_family,
    iree_hal_command_buffer_mode_t mode,
    iree_hal_command_category_t command_categories,
    iree_host_size_t binding_capacity,
    iree_hal_command_buffer_t** out_command_buffer) {
  iree_hal_metal_device_t* device = iree_hal_metal_device_cast(base_device);
  return iree_hal_metal_command_buffer_create(
      queue_family, mode, command_categories, binding_capacity,
      &device->queue.block_pool, device->host_allocator, out_command_buffer);
}

static iree_status_t iree_hal_metal_device_load_executable(
    iree_hal_device_t* base_device, const iree_hal_queue_family_t* queue_family,
    const iree_hal_executable_target_t* target,
    const iree_hal_executable_load_params_t* load_params,
    iree_hal_executable_t** out_executable) {
  iree_hal_metal_device_t* device = iree_hal_metal_device_cast(base_device);
  return iree_hal_metal_executable_create(
      device->native_device, device->native_info.gpu_family, queue_family,
      load_params, device->host_allocator, out_executable);
}

static iree_status_t iree_hal_metal_device_import_file(
    iree_hal_device_t* base_device, iree_hal_pool_t* storage_pool,
    iree_hal_queue_family_affinity_t queue_family_affinity,
    iree_hal_memory_access_t access, iree_io_file_handle_t* handle,
    iree_hal_external_file_flags_t flags, iree_hal_file_t** out_file) {
  iree_hal_metal_device_t* device = iree_hal_metal_device_cast(base_device);
  // The queue does blocking I/O on worker threads and never uses the proactor;
  // it only makes the native handle available to applications.
  return iree_hal_file_from_handle(storage_pool, access, handle,
                                   device->proactor, device->host_allocator,
                                   out_file);
}

static iree_status_t iree_hal_metal_device_create_semaphore(
    iree_hal_device_t* base_device,
    iree_hal_queue_family_affinity_t queue_family_affinity,
    uint64_t initial_value, iree_hal_semaphore_flags_t flags,
    iree_hal_semaphore_t** out_semaphore) {
  iree_hal_metal_device_t* device = iree_hal_metal_device_cast(base_device);
  return iree_hal_host_semaphore_create(device->proactor, initial_value,
                                        device->host_allocator, out_semaphore);
}

// The queue resolves waits on the host, so any semaphore works.
static iree_hal_semaphore_compatibility_t
iree_hal_metal_device_query_semaphore_compatibility(
    iree_hal_device_t* base_device, iree_hal_semaphore_t* semaphore) {
  return IREE_HAL_SEMAPHORE_COMPATIBILITY_HOST_ONLY;
}

static iree_status_t iree_hal_metal_device_profiling_begin(
    iree_hal_device_t* base_device,
    const iree_hal_device_profiling_options_t* options,
    iree_hal_profile_session_id_t session_id) {
  return iree_make_status(IREE_STATUS_UNIMPLEMENTED,
                          "Metal devices do not support profiling");
}

static iree_status_t iree_hal_metal_device_profiling_flush(
    iree_hal_device_t* base_device) {
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_device_profiling_end(
    iree_hal_device_t* base_device) {
  return iree_ok_status();
}

static const iree_hal_device_vtable_t iree_hal_metal_device_vtable = {
    .destroy = iree_hal_metal_device_destroy,
    .id = iree_hal_metal_device_id,
    .host_allocator = iree_hal_metal_device_host_allocator,
    .device_allocator = iree_hal_metal_device_allocator,
    .replace_channel_provider = iree_hal_metal_device_replace_channel_provider,
    .trim = iree_hal_metal_device_trim,
    .device_spec = iree_hal_metal_device_spec,
    .queue_family = iree_hal_metal_device_queue_family,
    .queue = iree_hal_metal_device_queue,
    .sample_observation = iree_hal_metal_device_sample_observation,
    .topology_info = iree_hal_metal_device_topology_info,
    .refine_topology_edge = iree_hal_metal_device_refine_topology_edge,
    .assign_topology_info = iree_hal_metal_device_assign_topology_info,
    .create_channel = iree_hal_metal_device_create_channel,
    .create_command_buffer = iree_hal_metal_device_create_command_buffer,
    .load_executable = iree_hal_metal_device_load_executable,
    .import_file = iree_hal_metal_device_import_file,
    .create_semaphore = iree_hal_metal_device_create_semaphore,
    .query_semaphore_compatibility =
        iree_hal_metal_device_query_semaphore_compatibility,
    .profiling_begin = iree_hal_metal_device_profiling_begin,
    .profiling_flush = iree_hal_metal_device_profiling_flush,
    .profiling_end = iree_hal_metal_device_profiling_end,
    .memory_backend = iree_hal_metal_device_memory_backend,
};

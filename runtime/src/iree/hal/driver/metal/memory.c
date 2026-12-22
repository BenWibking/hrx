// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/memory.h"

#include "iree/async/notification.h"
#include "iree/hal/device_group.h"
#include "iree/hal/driver/metal/buffer.h"
#include "iree/hal/memory/passthrough_pool.h"
#include "iree/hal/memory/tracing.h"

static const char* IREE_HAL_METAL_SLAB_PROVIDER_TRACE_ID =
    "iree-hal-metal-slab-provider";

bool iree_hal_metal_external_storage_class_is_supported(
    iree_hal_external_storage_class_t storage_class) {
  return storage_class.type == IREE_HAL_EXTERNAL_STORAGE_TYPE_HOST_POINTER &&
         !storage_class.provenance[0] && !storage_class.provenance[1];
}

//===----------------------------------------------------------------------===//
// Slab provider
//===----------------------------------------------------------------------===//

typedef struct iree_hal_metal_slab_provider_t {
  // Common provider state.
  iree_hal_slab_provider_t base;
  // Borrowed device recorded as the placement of every buffer.
  iree_hal_device_t* device;
  // Borrowed native device.
  iree_hal_metal_native_device_t* native_device;
  // Bytes that may be resident at once.
  uint64_t physical_capacity;
  // Largest single slab in bytes.
  uint64_t maximum_slab_length;
  // Named-memory stream of owned slabs.
  iree_hal_memory_trace_t trace;
  // Slabs created and destroyed, including imports.
  iree_atomic_int64_t total_acquired;
  iree_atomic_int64_t total_released;
} iree_hal_metal_slab_provider_t;

static const iree_hal_slab_provider_vtable_t
    iree_hal_metal_slab_provider_vtable;

static iree_status_t iree_hal_metal_slab_provider_create(
    iree_hal_device_t* device, iree_hal_metal_native_device_t* native_device,
    const iree_hal_metal_native_device_info_t* native_info,
    iree_allocator_t host_allocator, iree_hal_slab_provider_t** out_provider) {
  iree_hal_metal_slab_provider_t* provider = NULL;
  IREE_RETURN_IF_ERROR(iree_allocator_malloc(host_allocator, sizeof(*provider),
                                             (void**)&provider));
  memset(provider, 0, sizeof(*provider));
  iree_hal_slab_provider_initialize(&iree_hal_metal_slab_provider_vtable,
                                    host_allocator, &provider->base);
  provider->device = device;
  provider->native_device = native_device;
  provider->physical_capacity = native_info->working_set_size;
  provider->maximum_slab_length =
      native_info->maximum_buffer_length &
      ~(uint64_t)(IREE_HAL_METAL_NATIVE_PAGE_SIZE - 1);
  iree_status_t status = iree_hal_memory_trace_initialize(
      IREE_SV("metal"), IREE_HAL_METAL_SLAB_PROVIDER_TRACE_ID,
      &provider->trace);
  if (iree_status_is_ok(status)) {
    *out_provider = &provider->base;
  } else {
    iree_hal_slab_provider_release(&provider->base);
  }
  return status;
}

static void iree_hal_metal_slab_provider_destroy(
    iree_hal_slab_provider_t* base_provider) {
  iree_hal_metal_slab_provider_t* provider =
      (iree_hal_metal_slab_provider_t*)base_provider;
  iree_allocator_t host_allocator = provider->base.host_allocator;
  iree_hal_memory_trace_deinitialize(&provider->trace);
  iree_allocator_free(host_allocator, provider);
}

static iree_status_t iree_hal_metal_slab_provider_query_allocation_cost(
    iree_hal_slab_provider_t* base_provider, iree_hal_slab_request_t request,
    uint64_t* out_byte_length) {
  if (request.min_length == 0) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "Metal slabs must not be empty");
  }
  if (request.min_alignment > IREE_HAL_METAL_NATIVE_PAGE_SIZE) {
    return iree_make_status(IREE_STATUS_OUT_OF_RANGE,
                            "Metal slabs are aligned to %d bytes, not %" PRIu64,
                            IREE_HAL_METAL_NATIVE_PAGE_SIZE,
                            (uint64_t)request.min_alignment);
  }
  iree_device_size_t byte_length = 0;
  if (!iree_device_size_checked_align(
          request.min_length, IREE_HAL_METAL_NATIVE_PAGE_SIZE, &byte_length)) {
    return iree_make_status(IREE_STATUS_OUT_OF_RANGE,
                            "Metal slab length overflows");
  }
  *out_byte_length = byte_length;
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_slab_provider_acquire_slab(
    iree_hal_slab_provider_t* base_provider, iree_device_size_t min_length,
    iree_device_size_t min_alignment, iree_hal_slab_t* out_slab,
    iree_hal_slab_release_info_t* out_release_info) {
  iree_hal_metal_slab_provider_t* provider =
      (iree_hal_metal_slab_provider_t*)base_provider;
  *out_release_info = (iree_hal_slab_release_info_t){0};
  memset(out_slab, 0, sizeof(*out_slab));
  uint64_t byte_length = 0;
  IREE_RETURN_IF_ERROR(iree_hal_metal_slab_provider_query_allocation_cost(
      base_provider, (iree_hal_slab_request_t){min_length, min_alignment},
      &byte_length));
  iree_hal_metal_native_buffer_t* native_buffer = NULL;
  IREE_RETURN_IF_ERROR(iree_hal_metal_native_buffer_allocate(
      provider->native_device, byte_length, &native_buffer));
  uint8_t* contents = iree_hal_metal_native_buffer_contents(native_buffer);
  *out_slab = (iree_hal_slab_t){
      .base_ptr = contents,
      .length = byte_length,
      .provider_handle = (uint64_t)(uintptr_t)native_buffer,
      .native_allocation =
          {
              .byte_length = byte_length,
              .granularity = IREE_HAL_METAL_NATIVE_PAGE_SIZE,
          },
      .maintenance_range = iree_hal_make_buffer_range(0, byte_length),
      .host_properties = IREE_HAL_METAL_HOST_PROPERTIES,
      .allocation_alignment = IREE_HAL_METAL_NATIVE_PAGE_SIZE,
  };
  iree_hal_memory_trace_alloc(&provider->trace, contents, byte_length);
  iree_atomic_fetch_add(&provider->total_acquired, 1,
                        iree_memory_order_relaxed);
  return iree_ok_status();
}

static iree_hal_slab_release_info_t iree_hal_metal_slab_provider_release_slab(
    iree_hal_slab_provider_t* base_provider, const iree_hal_slab_t* slab) {
  iree_hal_metal_slab_provider_t* provider =
      (iree_hal_metal_slab_provider_t*)base_provider;
  if (slab->provider_handle) {
    // Only owned slabs report a native allocation.
    if (slab->native_allocation.byte_length) {
      iree_hal_memory_trace_free(&provider->trace, slab->base_ptr);
    }
    iree_hal_metal_native_buffer_release(
        provider->native_device,
        (iree_hal_metal_native_buffer_t*)(uintptr_t)slab->provider_handle);
    iree_atomic_fetch_add(&provider->total_released, 1,
                          iree_memory_order_relaxed);
  }
  return (iree_hal_slab_release_info_t){0};
}

static void iree_hal_metal_slab_provider_acquire_slabs(
    iree_hal_slab_provider_t* provider,
    iree_hal_slab_acquire_request_t* request) {
  iree_hal_slab_provider_acquire_slabs_inline(
      provider, request, iree_hal_metal_slab_provider_acquire_slab,
      iree_hal_metal_slab_provider_release_slab);
}

static void iree_hal_metal_slab_provider_release_slabs(
    iree_hal_slab_provider_t* provider,
    iree_hal_slab_release_request_t* request) {
  iree_hal_slab_provider_release_slabs_inline(
      provider, request, iree_hal_metal_slab_provider_release_slab);
}

// Fills the properties common to owned and imported slabs.
static iree_hal_slab_provider_properties_t
iree_hal_metal_slab_provider_common_properties(void) {
  return (iree_hal_slab_provider_properties_t){
      .memory_type = IREE_HAL_METAL_MEMORY_TYPE,
      .supported_usage = IREE_HAL_METAL_BUFFER_USAGE,
      .queue_family_affinity = iree_hal_make_queue_family_affinity(0),
      .allocation_alignment = IREE_HAL_METAL_NATIVE_PAGE_SIZE,
      .max_allocation_alignment = IREE_HAL_METAL_NATIVE_PAGE_SIZE,
      .maintenance_alignment = 1,
  };
}

static iree_status_t iree_hal_metal_slab_provider_import_slab(
    iree_hal_slab_provider_t* base_provider,
    const iree_hal_external_storage_t* storage,
    iree_hal_imported_slab_t* out_import) {
  iree_hal_metal_slab_provider_t* provider =
      (iree_hal_metal_slab_provider_t*)base_provider;
  if (!iree_hal_metal_external_storage_class_is_supported(
          storage->storage_class)) {
    return iree_make_status(IREE_STATUS_UNAVAILABLE,
                            "Metal imports portable host pointers only");
  }
  if (!iree_all_bits_set(storage->host_properties,
                         IREE_HAL_METAL_HOST_PROPERTIES)) {
    return iree_make_status(IREE_STATUS_FAILED_PRECONDITION,
                            "Metal imports write-back cached memory only");
  }
  // Registers exactly the range the caller lets us maintain.
  const iree_hal_external_storage_t registration =
      iree_hal_slab_provider_registration_view(storage);
  iree_hal_metal_native_buffer_t* native_buffer = NULL;
  IREE_RETURN_IF_ERROR(iree_hal_metal_native_buffer_import(
      provider->native_device, registration.payload.host_pointer,
      registration.byte_length, &native_buffer));
  out_import->slab = (iree_hal_slab_t){
      .base_ptr = registration.payload.host_pointer,
      .length = registration.byte_length,
      .provider_handle = (uint64_t)(uintptr_t)native_buffer,
      .maintenance_range = registration.maintenance_range,
      .host_properties = registration.host_properties,
      .physical_backing_id = registration.physical_backing_id,
      .allocation_alignment = IREE_HAL_METAL_NATIVE_PAGE_SIZE,
  };
  out_import->storage_offset = storage->maintenance_range.byte_offset;
  out_import->properties = iree_hal_metal_slab_provider_common_properties();
  iree_atomic_fetch_add(&provider->total_acquired, 1,
                        iree_memory_order_relaxed);
  return iree_ok_status();
}

static bool iree_hal_metal_slab_provider_query_import_requirements(
    const iree_hal_slab_provider_t* base_provider,
    iree_hal_external_storage_class_t storage_class,
    iree_hal_pool_import_requirements_t* out_requirements) {
  const iree_hal_metal_slab_provider_t* provider =
      (const iree_hal_metal_slab_provider_t*)base_provider;
  if (!iree_hal_metal_external_storage_class_is_supported(storage_class)) {
    return false;
  }
  *out_requirements = (iree_hal_pool_import_requirements_t){
      .min_byte_length = IREE_HAL_METAL_NATIVE_PAGE_SIZE,
      .max_byte_length = provider->maximum_slab_length,
      .base_alignment = IREE_HAL_METAL_NATIVE_PAGE_SIZE,
      .byte_length_granularity = IREE_HAL_METAL_NATIVE_PAGE_SIZE,
      .host_properties = IREE_HAL_METAL_HOST_PROPERTIES,
  };
  return true;
}

static iree_status_t iree_hal_metal_slab_provider_wrap_buffer(
    iree_hal_slab_provider_t* base_provider, const iree_hal_slab_t* slab,
    iree_device_size_t slab_offset, iree_device_size_t allocation_size,
    iree_hal_memory_access_t allowed_access,
    iree_hal_buffer_usage_t allowed_usage,
    iree_hal_buffer_release_callback_t release_callback,
    iree_hal_buffer_t** out_buffer) {
  iree_hal_metal_slab_provider_t* provider =
      (iree_hal_metal_slab_provider_t*)base_provider;
  const iree_hal_buffer_placement_t placement = {
      .device = provider->device,
      .queue_family_affinity = iree_hal_make_queue_family_affinity(0),
  };
  return iree_hal_metal_buffer_create(
      placement, allowed_access, allowed_usage,
      (iree_hal_metal_native_buffer_t*)(uintptr_t)slab->provider_handle,
      slab->length, slab_offset, allocation_size, release_callback,
      provider->base.host_allocator, out_buffer);
}

static iree_status_t iree_hal_metal_slab_provider_validate_asan_options(
    const iree_hal_slab_provider_t* base_provider,
    const iree_hal_asan_pool_options_t* options) {
  return iree_make_status(IREE_STATUS_FAILED_PRECONDITION,
                          "Metal slabs do not support HAL ASAN");
}

static void iree_hal_metal_slab_provider_advise_asan_range(
    iree_hal_slab_provider_t* base_provider, const iree_hal_slab_t* slab,
    iree_device_size_t backing_offset,
    iree_hal_asan_range_advice_flags_t advice_flags,
    const iree_hal_asan_allocation_layout_t* layout) {
  IREE_ASSERT(false, "ASAN options are rejected at construction");
}

// Residency already commits every page.
static void iree_hal_metal_slab_provider_prefault(
    iree_hal_slab_provider_t* base_provider, const iree_hal_slab_t* slab,
    iree_device_size_t offset, iree_device_size_t length) {}

// Nothing is cached.
static void iree_hal_metal_slab_provider_trim(
    iree_hal_slab_provider_t* base_provider, iree_hal_pool_trim_flags_t flags) {
}

static void iree_hal_metal_slab_provider_query_stats(
    const iree_hal_slab_provider_t* base_provider,
    iree_hal_slab_provider_visited_set_t* visited,
    iree_hal_slab_provider_stats_t* out_stats) {
  if (iree_hal_slab_provider_visited(visited, base_provider)) {
    return;
  }
  const iree_hal_metal_slab_provider_t* provider =
      (const iree_hal_metal_slab_provider_t*)base_provider;
  out_stats->total_acquired += (uint64_t)iree_atomic_load(
      &provider->total_acquired, iree_memory_order_relaxed);
  out_stats->total_released += (uint64_t)iree_atomic_load(
      &provider->total_released, iree_memory_order_relaxed);
}

static void iree_hal_metal_slab_provider_query_properties(
    const iree_hal_slab_provider_t* base_provider,
    iree_hal_slab_provider_properties_t* out_properties) {
  const iree_hal_metal_slab_provider_t* provider =
      (const iree_hal_metal_slab_provider_t*)base_provider;
  *out_properties = iree_hal_metal_slab_provider_common_properties();
  out_properties->physical_capacity = provider->physical_capacity;
  out_properties->max_allocation_size = provider->maximum_slab_length;
}

static const iree_hal_slab_provider_vtable_t
    iree_hal_metal_slab_provider_vtable = {
        .destroy = iree_hal_metal_slab_provider_destroy,
        .query_allocation_cost =
            iree_hal_metal_slab_provider_query_allocation_cost,
        .acquire_slabs = iree_hal_metal_slab_provider_acquire_slabs,
        .import_slab = iree_hal_metal_slab_provider_import_slab,
        .release_slabs = iree_hal_metal_slab_provider_release_slabs,
        .wrap_buffer = iree_hal_metal_slab_provider_wrap_buffer,
        .validate_asan_options =
            iree_hal_metal_slab_provider_validate_asan_options,
        .advise_asan_range = iree_hal_metal_slab_provider_advise_asan_range,
        .prefault = iree_hal_metal_slab_provider_prefault,
        .trim = iree_hal_metal_slab_provider_trim,
        .query_stats = iree_hal_metal_slab_provider_query_stats,
        .query_properties = iree_hal_metal_slab_provider_query_properties,
        .query_import_requirements =
            iree_hal_metal_slab_provider_query_import_requirements,
};

//===----------------------------------------------------------------------===//
// Pool factory
//===----------------------------------------------------------------------===//

typedef struct iree_hal_metal_slab_pool_plan_t {
  // Generic plan.
  iree_hal_slab_pool_plan_t base;
  // Allocator of this plan.
  iree_allocator_t host_allocator;
  // Borrowed backend that supplies the slabs.
  const iree_hal_metal_memory_backend_t* backend;
  // Owned access facts, retained by the created pool.
  iree_hal_memory_contract_t* contract;
  // Borrowed options of the synchronous query.
  const iree_hal_slab_pool_options_t* options;
} iree_hal_metal_slab_pool_plan_t;

static void iree_hal_metal_slab_pool_plan_destroy(
    iree_hal_slab_pool_plan_t* base_plan) {
  iree_hal_metal_slab_pool_plan_t* plan =
      (iree_hal_metal_slab_pool_plan_t*)base_plan;
  iree_hal_memory_contract_release(plan->contract);
  iree_allocator_free(plan->host_allocator, plan);
}

static iree_status_t iree_hal_metal_slab_pool_plan_create(
    iree_hal_slab_pool_plan_t* base_plan, iree_allocator_t host_allocator,
    iree_hal_pool_t** out_pool) {
  iree_hal_metal_slab_pool_plan_t* plan =
      (iree_hal_metal_slab_pool_plan_t*)base_plan;
  const iree_hal_metal_memory_backend_t* backend = plan->backend;
  const iree_hal_passthrough_pool_options_t options = {
      .memory_contract = plan->contract,
      .epoch_query = backend->epoch_query,
      .owned_mode = plan->options->owned.mode,
      .imports =
          {
              .class_count = plan->options->imports.class_count,
              .classes = plan->options->imports.classes,
          },
      .trace_name = plan->options->trace_name,
  };
  return iree_hal_passthrough_pool_create(
      options, backend->slab_provider, backend->notification,
      iree_hal_device_topology_info(backend->device)->frontier.tracker,
      host_allocator, out_pool);
}

static const iree_hal_slab_pool_plan_vtable_t
    iree_hal_metal_slab_pool_plan_vtable = {
        .destroy = iree_hal_metal_slab_pool_plan_destroy,
        .create = iree_hal_metal_slab_pool_plan_create,
};

static iree_hal_pool_placement_t iree_hal_metal_memory_placement(
    iree_hal_device_group_t* group, uint32_t device_ordinal) {
  const iree_hal_topology_t* topology = iree_hal_device_group_topology(group);
  for (iree_host_size_t i = 0; i < iree_hal_topology_node_count(topology);
       ++i) {
    const iree_hal_topology_node_t* node =
        iree_hal_topology_node_at(topology, i);
    if (node->device_ordinal == device_ordinal &&
        node->kind == IREE_HAL_TOPOLOGY_NODE_KIND_PHYSICAL_DEVICE) {
      return (iree_hal_pool_placement_t){
          .mode = IREE_HAL_POOL_PLACEMENT_REQUIRED,
          .node = node->ordinal,
      };
    }
  }
  return (iree_hal_pool_placement_t){0};
}

// Shared storage is coherent between the CPU and GPU once execution is
// ordered, so no pair of sites needs a transition.
static iree_status_t iree_hal_metal_memory_query_pair(
    void* user_data, iree_hal_memory_scope_id_t producer,
    iree_hal_memory_scope_id_t consumer,
    iree_hal_memory_pair_info_t* out_info) {
  *out_info = (iree_hal_memory_pair_info_t){
      .flags = IREE_HAL_MEMORY_PAIR_SHARED_BACKING_REACHABLE |
               IREE_HAL_MEMORY_PAIR_FIXED_COST_KNOWN,
      .release = {.kind = IREE_HAL_MEMORY_TRANSITION_KIND_NONE},
      .acquire = {.kind = IREE_HAL_MEMORY_TRANSITION_KIND_NONE},
  };
  return iree_ok_status();
}

static bool iree_hal_metal_host_access_is_supported(
    iree_hal_pool_host_access_t access) {
  return iree_all_bits_set(IREE_HAL_METAL_HOST_PROPERTIES, access.properties) &&
         iree_hal_atomic_operation_capabilities_is_empty(access.atomics);
}

static bool iree_hal_metal_family_access_is_supported(
    const iree_hal_metal_memory_backend_t* backend,
    const iree_hal_pool_family_access_t* access) {
  const uint64_t interfaces = UINT64_C(1)
                              << IREE_HAL_BUFFER_INTERFACE_DEVICE_ADDRESS;
  return iree_hal_device_memory_backend(
             iree_hal_queue_family_device(access->family)) == &backend->base &&
         !(access->interfaces & ~interfaces) &&
         !(access->requirements &
           ~(uint64_t)IREE_HAL_POOL_ACCESS_REQUIRE_COHERENT_WITH_HOST) &&
         iree_hal_atomic_operation_capabilities_is_empty(
             access->atomics.queue) &&
         iree_hal_atomic_operation_capabilities_is_empty(
             access->atomics.program) &&
         iree_hal_atomic_operation_capabilities_is_empty(
             access->atomics.queue_zero_compute);
}

static bool iree_hal_metal_export_classes_are_supported(
    iree_hal_pool_export_classes_t exports) {
  for (iree_host_size_t i = 0; i < exports.class_count; ++i) {
    if (!iree_hal_metal_external_storage_class_is_supported(
            exports.classes[i])) {
      return false;
    }
  }
  return true;
}

// Checks |scope| and |options| against what the backend can provide and
// returns the usage every buffer must support.
static bool iree_hal_metal_slab_pool_qualify(
    const iree_hal_metal_memory_backend_t* backend, iree_hal_pool_scope_t scope,
    const iree_hal_slab_pool_options_t* options,
    iree_hal_pool_placement_t placement, iree_hal_buffer_usage_t* out_usage) {
  if (!scope.family_count ||
      !iree_hal_metal_host_access_is_supported(scope.host) ||
      (options->placement.mode == IREE_HAL_POOL_PLACEMENT_REQUIRED &&
       (placement.mode != IREE_HAL_POOL_PLACEMENT_REQUIRED ||
        placement.node != options->placement.node))) {
    return false;
  }
  iree_hal_buffer_usage_t usage = IREE_HAL_BUFFER_USAGE_NONE;
  for (iree_host_size_t i = 0; i < scope.family_count; ++i) {
    if (!iree_hal_metal_family_access_is_supported(backend,
                                                   &scope.families[i])) {
      return false;
    }
    usage |= scope.families[i].usage;
  }
  bool exports = options->owned.exports.class_count != 0;
  if (!iree_hal_metal_export_classes_are_supported(options->owned.exports)) {
    return false;
  }
  for (iree_host_size_t i = 0; i < options->imports.class_count; ++i) {
    const iree_hal_pool_import_class_t* import_class =
        &options->imports.classes[i];
    if (!iree_hal_metal_external_storage_class_is_supported(
            import_class->storage_class) ||
        !iree_hal_metal_export_classes_are_supported(import_class->exports)) {
      return false;
    }
    exports |= import_class->exports.class_count != 0;
  }
  if (exports) {
    usage |= IREE_HAL_BUFFER_USAGE_SHARING_EXPORT |
             IREE_HAL_BUFFER_USAGE_MAPPING_PERSISTENT;
  }
  *out_usage = usage;
  return iree_all_bits_set(IREE_HAL_METAL_BUFFER_USAGE, usage);
}

// Records who may access buffers of the pool, and how.
static iree_status_t iree_hal_metal_memory_contract_populate(
    iree_hal_pool_scope_t scope, iree_hal_pool_host_access_t host,
    iree_hal_pool_placement_t placement, iree_hal_buffer_usage_t usage,
    iree_hal_memory_contract_t* contract) {
  if (iree_any_bit_set(host.modes, IREE_HAL_MAPPING_MODE_SCOPED)) {
    usage |= IREE_HAL_BUFFER_USAGE_MAPPING_SCOPED;
  }
  if (iree_any_bit_set(host.modes, IREE_HAL_MAPPING_MODE_PERSISTENT)) {
    usage |= IREE_HAL_BUFFER_USAGE_MAPPING_PERSISTENT;
  }
  if (host.access) {
    // Cached memory suits any access pattern.
    usage |= IREE_HAL_BUFFER_USAGE_MAPPING_ACCESS_RANDOM |
             IREE_HAL_BUFFER_USAGE_MAPPING_ACCESS_SEQUENTIAL_WRITE;
  }
  contract->host = host;
  contract->placement = placement;
  contract->allowed_access = iree_hal_buffer_usage_access(usage) | host.access;
  contract->allowed_usage = usage;
  if (host.access) {
    // Scope 1 is the application host.
    contract->scopes[1].interfaces = 1u << IREE_HAL_BUFFER_INTERFACE_HOST;
    contract->scopes[1].bindings[IREE_HAL_BUFFER_INTERFACE_HOST] =
        IREE_HAL_METAL_BUFFER_BINDING_HOST;
  }
  for (iree_host_size_t i = 0; i < scope.family_count; ++i) {
    // Each family has a queue scope followed by a program scope.
    const uint32_t queue_scope_id =
        scope.families[i].family->memory.queue_scope_id;
    for (uint32_t id = queue_scope_id; id <= queue_scope_id + 1; ++id) {
      contract->scopes[id].usage = scope.families[i].usage;
      contract->scopes[id].interfaces =
          1u << IREE_HAL_BUFFER_INTERFACE_DEVICE_ADDRESS;
      contract->scopes[id].bindings[IREE_HAL_BUFFER_INTERFACE_DEVICE_ADDRESS] =
          IREE_HAL_METAL_BUFFER_BINDING_DEVICE;
    }
  }
  return iree_hal_memory_contract_initialize_transitions(
      contract, iree_hal_metal_memory_query_pair, NULL);
}

static iree_status_t iree_hal_metal_slab_pool_query_backend(
    const iree_hal_metal_memory_backend_t* backend,
    iree_hal_device_group_t* group, uint32_t device_ordinal,
    iree_hal_pool_scope_t scope, const iree_hal_slab_pool_options_t* options,
    iree_hal_slab_pool_plan_callback_t callback,
    iree_allocator_t host_allocator) {
  const iree_hal_pool_placement_t placement =
      iree_hal_metal_memory_placement(group, device_ordinal);
  iree_hal_buffer_usage_t usage = IREE_HAL_BUFFER_USAGE_NONE;
  if (!iree_hal_metal_slab_pool_qualify(backend, scope, options, placement,
                                        &usage)) {
    return iree_ok_status();
  }
  iree_hal_pool_host_access_t host = scope.host;
  if (iree_hal_metal_host_access_is_supported(options->preferences.host)) {
    host.access |= options->preferences.host.access;
    host.modes |= options->preferences.host.modes;
  }
  if (host.access) {
    host.properties = IREE_HAL_METAL_HOST_PROPERTIES;
  }

  iree_hal_metal_slab_pool_plan_t* plan = NULL;
  IREE_RETURN_IF_ERROR(
      iree_allocator_malloc(host_allocator, sizeof(*plan), (void**)&plan));
  memset(plan, 0, sizeof(*plan));
  plan->base.vtable = &iree_hal_metal_slab_pool_plan_vtable;
  plan->base.info.placement = placement;
  plan->base.info.host = host;
  plan->host_allocator = host_allocator;
  plan->backend = backend;
  plan->options = options;
  iree_status_t status = iree_hal_memory_contract_create(
      iree_hal_device_group_memory_domain(group),
      iree_hal_device_group_memory_scope_count(group),
      iree_hal_metal_buffer_binding_layout(), host_allocator, &plan->contract);
  if (iree_status_is_ok(status)) {
    status = iree_hal_metal_memory_contract_populate(scope, host, placement,
                                                     usage, plan->contract);
  }
  if (iree_status_is_ok(status)) {
    // The callback takes ownership of the plan.
    status = callback.fn(callback.user_data, &plan->base);
  } else {
    iree_hal_metal_slab_pool_plan_destroy(&plan->base);
  }
  return status;
}

static iree_status_t iree_hal_metal_slab_pool_query(
    void* self, iree_hal_device_group_t* group, iree_hal_pool_scope_t scope,
    const iree_hal_slab_pool_options_t* options,
    iree_hal_slab_pool_plan_callback_t callback,
    iree_allocator_t host_allocator) {
  iree_status_t status = iree_ok_status();
  for (iree_host_size_t i = 0; i < iree_hal_device_group_device_count(group) &&
                               iree_status_is_ok(status);
       ++i) {
    const iree_hal_memory_backend_t* backend = iree_hal_device_memory_backend(
        iree_hal_device_group_device_at(group, i));
    if (backend && backend->type == IREE_HAL_MEMORY_BACKEND_METAL) {
      status = iree_hal_metal_slab_pool_query_backend(
          (const iree_hal_metal_memory_backend_t*)backend, group, (uint32_t)i,
          scope, options, callback, host_allocator);
    }
  }
  return status;
}

static const iree_hal_slab_pool_factory_t iree_hal_metal_slab_pool_factory = {
    .query = iree_hal_metal_slab_pool_query,
};
static const iree_hal_slab_pool_factory_t* const
    iree_hal_metal_slab_pool_factories[] = {
        &iree_hal_metal_slab_pool_factory,
};

//===----------------------------------------------------------------------===//
// Memory backend
//===----------------------------------------------------------------------===//

iree_status_t iree_hal_metal_memory_backend_initialize(
    iree_hal_device_t* device, iree_hal_metal_native_device_t* native_device,
    const iree_hal_metal_native_device_info_t* native_info,
    iree_async_proactor_t* proactor, iree_hal_pool_epoch_query_t epoch_query,
    iree_allocator_t host_allocator,
    iree_hal_metal_memory_backend_t* out_backend) {
  out_backend->base = (iree_hal_memory_backend_t){
      .type = IREE_HAL_MEMORY_BACKEND_METAL,
      .factory_count = IREE_ARRAYSIZE(iree_hal_metal_slab_pool_factories),
      .factories = iree_hal_metal_slab_pool_factories,
  };
  out_backend->device = device;
  out_backend->epoch_query = epoch_query;
  IREE_RETURN_IF_ERROR(iree_async_notification_create(
      proactor, IREE_ASYNC_NOTIFICATION_FLAG_NONE, &out_backend->notification));
  return iree_hal_metal_slab_provider_create(device, native_device, native_info,
                                             host_allocator,
                                             &out_backend->slab_provider);
}

void iree_hal_metal_memory_backend_deinitialize(
    iree_hal_metal_memory_backend_t* backend) {
  iree_hal_slab_provider_release(backend->slab_provider);
  iree_async_notification_release(backend->notification);
}

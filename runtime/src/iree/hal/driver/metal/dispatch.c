// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/dispatch.h"

#include "iree/hal/driver/metal/buffer.h"

// Checks one buffer reference as far as possible before the binding table is
// known.
static iree_status_t iree_hal_metal_dispatch_validate_ref(
    const iree_hal_queue_family_t* queue_family, uint32_t binding_capacity,
    const iree_hal_buffer_ref_t* ref) {
  if (!ref->buffer) {
    if (ref->buffer_slot >= binding_capacity) {
      return iree_make_status(
          IREE_STATUS_INVALID_ARGUMENT,
          "reference has no buffer and slot %u is not below the binding table "
          "capacity %u",
          (uint32_t)ref->buffer_slot, binding_capacity);
    }
    return iree_ok_status();
  }
  IREE_RETURN_IF_ERROR(iree_hal_buffer_validate_family_usage(
      ref->buffer, queue_family, IREE_HAL_BUFFER_USAGE_NONE));
  iree_device_size_t offset = 0;
  iree_device_size_t length = 0;
  return iree_hal_buffer_calculate_range(
      /*base_offset=*/0, iree_hal_buffer_byte_length(ref->buffer), ref->offset,
      ref->length, &offset, &length);
}

static iree_status_t iree_hal_metal_dispatch_validate_size(
    const iree_hal_metal_dispatch_t* dispatch,
    const iree_hal_dispatch_config_t* config) {
  const uint32_t* threadgroup_size = dispatch->target.threadgroup_size;
  if (iree_any_bit_set(dispatch->flags,
                       IREE_HAL_DISPATCH_FLAG_EXACT_WORKITEM_COUNT)) {
    return iree_make_status(IREE_STATUS_UNIMPLEMENTED,
                            "Metal kernels have a fixed threadgroup size and "
                            "cannot run partial threadgroups");
  }
  if (config->dynamic_workgroup_local_memory) {
    return iree_make_status(
        IREE_STATUS_UNIMPLEMENTED,
        "Metal kernels have a fixed amount of threadgroup memory");
  }
  for (int i = 0; i < 3; ++i) {
    if (config->workgroup_size[i] &&
        config->workgroup_size[i] != threadgroup_size[i]) {
      return iree_make_status(
          IREE_STATUS_INVALID_ARGUMENT,
          "dispatch workgroup size %u in dimension %d does not match the "
          "kernel's %u",
          config->workgroup_size[i], i, threadgroup_size[i]);
    }
    if ((uint64_t)dispatch->workgroup_count[i] * threadgroup_size[i] >
        UINT32_MAX) {
      return iree_make_status(
          IREE_STATUS_OUT_OF_RANGE,
          "dispatch has more than 2^32 - 1 workitems in dimension %d", i);
    }
  }
  return iree_ok_status();
}

// Returns the end of the last parameter, which excludes trailing padding.
static uint32_t iree_hal_metal_dispatch_target_used_length(
    const iree_hal_metal_dispatch_target_t* target) {
  if (!target->parameter_count) {
    return 0;
  }
  const iree_hal_metal_image_parameter_t* last =
      &target->parameters[target->parameter_count - 1];
  return last->byte_offset + last->byte_length;
}

static iree_status_t iree_hal_metal_dispatch_validate_arguments(
    const iree_hal_metal_dispatch_t* dispatch) {
  const iree_hal_metal_dispatch_target_t* target = &dispatch->target;
  uint32_t constant_length = target->constant_byte_length;
  uint32_t binding_count = target->binding_count;
  if (iree_hal_dispatch_uses_indirect_arguments(dispatch->flags)) {
    constant_length = 0;
    binding_count = 1;
  } else if (iree_any_bit_set(dispatch->flags,
                              IREE_HAL_DISPATCH_FLAG_CUSTOM_DIRECT_ARGUMENTS)) {
    // Callers may leave off or include trailing padding.
    constant_length =
        (uint32_t)iree_max(iree_hal_metal_dispatch_target_used_length(target),
                           iree_min(dispatch->constants.data_length,
                                    target->argument_byte_length));
    binding_count = 0;
  }
  if (dispatch->constants.data_length != constant_length) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "dispatch has %" PRIhsz
                            " bytes of constants; the kernel takes %u",
                            dispatch->constants.data_length, constant_length);
  }
  if (dispatch->bindings.count != binding_count) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "dispatch has %" PRIhsz
                            " bindings; the kernel takes %u",
                            dispatch->bindings.count, binding_count);
  }
  return iree_ok_status();
}

iree_status_t iree_hal_metal_dispatch_initialize(
    const iree_hal_queue_family_t* queue_family,
    iree_hal_executable_t* executable, iree_hal_executable_function_t function,
    const iree_hal_dispatch_config_t* config, iree_const_byte_span_t constants,
    iree_hal_buffer_ref_list_t bindings, iree_hal_dispatch_flags_t flags,
    uint32_t binding_capacity, iree_hal_metal_dispatch_t* out_dispatch) {
  *out_dispatch = (iree_hal_metal_dispatch_t){
      .executable = executable,
      .constants = constants,
      .bindings = bindings,
      .flags = flags,
  };
  IREE_RETURN_IF_ERROR(iree_hal_metal_executable_lookup_dispatch_target(
      executable, function, &out_dispatch->target));
  if (iree_any_bit_set(flags, IREE_HAL_DISPATCH_FLAG_INDIRECT_PARAMETERS)) {
    out_dispatch->workgroup_count_ref = config->workgroup_count_ref;
    out_dispatch->workgroup_count_ref.length =
        sizeof(iree_hal_dispatch_indirect_parameters_t);
    IREE_RETURN_IF_ERROR(
        iree_hal_metal_dispatch_validate_ref(
            queue_family, binding_capacity, &out_dispatch->workgroup_count_ref),
        "dispatch workgroup count");
  } else {
    memcpy(out_dispatch->workgroup_count, config->workgroup_count,
           sizeof(out_dispatch->workgroup_count));
  }
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_dispatch_validate_size(out_dispatch, config));
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_dispatch_validate_arguments(out_dispatch));
  for (iree_host_size_t i = 0; i < bindings.count; ++i) {
    IREE_RETURN_IF_ERROR(
        iree_hal_metal_dispatch_validate_ref(queue_family, binding_capacity,
                                             &bindings.values[i]),
        "dispatch binding %" PRIhsz, i);
  }
  return iree_ok_status();
}

static bool iree_hal_metal_dispatch_has_indirect_count(
    const iree_hal_metal_dispatch_t* dispatch) {
  return iree_any_bit_set(dispatch->flags,
                          IREE_HAL_DISPATCH_FLAG_INDIRECT_PARAMETERS);
}

bool iree_hal_metal_dispatch_is_empty(
    const iree_hal_metal_dispatch_t* dispatch) {
  const uint32_t* count = dispatch->workgroup_count;
  return !iree_hal_metal_dispatch_has_indirect_count(dispatch) &&
         (!count[0] || !count[1] || !count[2]);
}

iree_status_t iree_hal_metal_dispatch_retain_resources(
    const iree_hal_metal_dispatch_t* dispatch,
    iree_hal_resource_set_t* resource_set) {
  IREE_RETURN_IF_ERROR(
      iree_hal_resource_set_insert(resource_set, 1, &dispatch->executable));
  IREE_RETURN_IF_ERROR(iree_hal_resource_set_insert(
      resource_set, 1, &dispatch->workgroup_count_ref.buffer));
  return iree_hal_resource_set_insert_strided(
      resource_set, dispatch->bindings.count, dispatch->bindings.values,
      offsetof(iree_hal_buffer_ref_t, buffer), sizeof(iree_hal_buffer_ref_t));
}

uint32_t iree_hal_metal_dispatch_block_length(
    const iree_hal_metal_dispatch_t* dispatch) {
  return iree_hal_dispatch_uses_indirect_arguments(dispatch->flags)
             ? 0
             : dispatch->target.argument_byte_length;
}

// Resolves |ref| to a device address with |length| or more accessible bytes.
static iree_status_t iree_hal_metal_dispatch_resolve_address(
    iree_hal_buffer_binding_table_t binding_table, iree_hal_buffer_ref_t ref,
    iree_device_size_t minimum_length, uint32_t alignment,
    uint64_t* out_address) {
  iree_hal_buffer_ref_t resolved;
  IREE_RETURN_IF_ERROR(
      iree_hal_buffer_binding_table_resolve_ref(binding_table, ref, &resolved));
  if (!resolved.buffer) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "binding table slot %u has no buffer",
                            (uint32_t)ref.buffer_slot);
  }
  iree_hal_metal_buffer_span_t span;
  IREE_RETURN_IF_ERROR(iree_hal_metal_buffer_resolve(
      resolved.buffer, resolved.offset, resolved.length, &span));
  if (span.byte_length < minimum_length) {
    return iree_make_status(IREE_STATUS_OUT_OF_RANGE,
                            "%" PRIdsz " bytes are bound; %" PRIdsz
                            " are needed",
                            span.byte_length, minimum_length);
  }
  if (span.device_address % alignment) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "device address 0x%016" PRIx64
                            " is not aligned to %u bytes",
                            span.device_address, alignment);
  }
  *out_address = span.device_address;
  return iree_ok_status();
}

// Fills in the argument block from separate constants and bindings.
static iree_status_t iree_hal_metal_dispatch_write_arguments(
    const iree_hal_metal_dispatch_t* dispatch,
    iree_hal_buffer_binding_table_t binding_table, uint8_t* block) {
  const iree_hal_metal_dispatch_target_t* target = &dispatch->target;
  const uint8_t* constants = dispatch->constants.data;
  iree_host_size_t binding_index = 0;
  for (uint32_t i = 0; i < target->parameter_count; ++i) {
    const iree_hal_metal_image_parameter_t* parameter = &target->parameters[i];
    if (parameter->kind == IREE_HAL_METAL_IMAGE_PARAMETER_KIND_CONSTANT) {
      memcpy(block + parameter->byte_offset, constants, parameter->byte_length);
      constants += parameter->byte_length;
      continue;
    }
    uint64_t address = 0;
    IREE_RETURN_IF_ERROR(
        iree_hal_metal_dispatch_resolve_address(
            binding_table, dispatch->bindings.values[binding_index],
            /*minimum_length=*/0, /*alignment=*/1, &address),
        "dispatch binding %" PRIhsz, binding_index);
    memcpy(block + parameter->byte_offset, &address, sizeof(address));
    ++binding_index;
  }
  return iree_ok_status();
}

iree_status_t iree_hal_metal_dispatch_prepare(
    const iree_hal_metal_dispatch_t* dispatch,
    iree_hal_buffer_binding_table_t binding_table, uint8_t* block,
    uint64_t block_address, iree_hal_metal_prepared_dispatch_t* out_prepared) {
  const iree_hal_metal_dispatch_target_t* target = &dispatch->target;
  *out_prepared = (iree_hal_metal_prepared_dispatch_t){
      .pipeline = target->pipeline,
      .threadgroup_size = target->threadgroup_size,
      .argument_address = block_address,
      .count =
          {
              dispatch->workgroup_count[0],
              dispatch->workgroup_count[1],
              dispatch->workgroup_count[2],
          },
  };
  if (iree_hal_metal_dispatch_has_indirect_count(dispatch)) {
    IREE_RETURN_IF_ERROR(
        iree_hal_metal_dispatch_resolve_address(
            binding_table, dispatch->workgroup_count_ref,
            sizeof(iree_hal_dispatch_indirect_parameters_t),
            iree_alignof(iree_hal_dispatch_indirect_parameters_t),
            &out_prepared->count_address),
        "dispatch workgroup count");
  }
  if (iree_hal_dispatch_uses_indirect_arguments(dispatch->flags)) {
    // The GPU reads the block when the dispatch runs, which is early enough for
    // both static and dynamic arguments.
    return iree_status_annotate(
        iree_hal_metal_dispatch_resolve_address(
            binding_table, dispatch->bindings.values[0],
            iree_hal_metal_dispatch_target_used_length(target),
            IREE_HAL_METAL_IMAGE_ARGUMENT_ALIGNMENT,
            &out_prepared->argument_address),
        IREE_SV("dispatch arguments"));
  }
  if (!target->argument_byte_length) {
    return iree_ok_status();
  }
  memset(block, 0, target->argument_byte_length);
  if (iree_any_bit_set(dispatch->flags,
                       IREE_HAL_DISPATCH_FLAG_CUSTOM_DIRECT_ARGUMENTS)) {
    memcpy(block, dispatch->constants.data, dispatch->constants.data_length);
    return iree_ok_status();
  }
  return iree_hal_metal_dispatch_write_arguments(dispatch, binding_table,
                                                 block);
}

void iree_hal_metal_prepared_dispatch_encode(
    const iree_hal_metal_prepared_dispatch_t* prepared,
    iree_hal_metal_native_batch_t* batch) {
  if (prepared->count_address) {
    iree_hal_metal_native_batch_dispatch_indirect(
        batch, prepared->pipeline, prepared->argument_address,
        prepared->count_address, prepared->threadgroup_size);
  } else {
    iree_hal_metal_native_batch_dispatch(
        batch, prepared->pipeline, prepared->argument_address, prepared->count,
        prepared->threadgroup_size);
  }
}

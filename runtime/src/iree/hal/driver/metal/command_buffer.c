// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/command_buffer.h"

#include "iree/hal/utils/resource_set.h"

typedef struct iree_hal_metal_command_buffer_t {
  // Common command buffer state. Must be first.
  iree_hal_command_buffer_t base;
  // Allocator of this object.
  iree_allocator_t host_allocator;
  // Storage of commands and what they point to.
  iree_arena_allocator_t arena;
  // Buffers and executables used by commands, or NULL if they are not retained.
  iree_hal_resource_set_t* resource_set;
  // Recorded commands.
  iree_hal_metal_command_list_t commands;
  // Link to set to the next command.
  iree_hal_metal_command_t** next_link;
  // Whether a barrier was recorded since the last command.
  bool has_pending_barrier;
} iree_hal_metal_command_buffer_t;

static const iree_hal_command_buffer_vtable_t
    iree_hal_metal_command_buffer_vtable;

static iree_hal_metal_command_buffer_t* iree_hal_metal_command_buffer_cast(
    iree_hal_command_buffer_t* base_value) {
  IREE_HAL_ASSERT_TYPE(base_value, &iree_hal_metal_command_buffer_vtable);
  return (iree_hal_metal_command_buffer_t*)base_value;
}

iree_status_t iree_hal_metal_command_buffer_create(
    const iree_hal_queue_family_t* queue_family,
    iree_hal_command_buffer_mode_t mode, iree_hal_command_category_t categories,
    iree_host_size_t binding_capacity, iree_arena_block_pool_t* block_pool,
    iree_allocator_t host_allocator,
    iree_hal_command_buffer_t** out_command_buffer) {
  *out_command_buffer = NULL;
  iree_hal_metal_command_buffer_t* command_buffer = NULL;
  iree_host_size_t total_size = 0;
  iree_host_size_t validation_state_offset = 0;
  IREE_RETURN_IF_ERROR(IREE_STRUCT_LAYOUT(
      sizeof(*command_buffer), &total_size,
      IREE_STRUCT_FIELD_ALIGNED(
          iree_hal_command_buffer_validation_state_size(mode, binding_capacity),
          uint8_t, iree_max_align_t, &validation_state_offset)));
  IREE_RETURN_IF_ERROR(iree_allocator_malloc(host_allocator, total_size,
                                             (void**)&command_buffer));
  memset(command_buffer, 0, sizeof(*command_buffer));
  iree_hal_command_buffer_initialize(
      queue_family, mode, categories, binding_capacity,
      (uint8_t*)command_buffer + validation_state_offset,
      &iree_hal_metal_command_buffer_vtable, &command_buffer->base);
  command_buffer->host_allocator = host_allocator;
  iree_arena_initialize(block_pool, &command_buffer->arena);
  command_buffer->next_link =
      (iree_hal_metal_command_t**)&command_buffer->commands.head;
  if (!iree_any_bit_set(mode, IREE_HAL_COMMAND_BUFFER_MODE_UNRETAINED)) {
    iree_status_t status = iree_hal_resource_set_allocate(
        block_pool, &command_buffer->resource_set);
    if (!iree_status_is_ok(status)) {
      iree_hal_command_buffer_release(&command_buffer->base);
      return status;
    }
  }
  *out_command_buffer = &command_buffer->base;
  return iree_ok_status();
}

static void iree_hal_metal_command_buffer_destroy(
    iree_hal_command_buffer_t* base_command_buffer) {
  iree_hal_metal_command_buffer_t* command_buffer =
      iree_hal_metal_command_buffer_cast(base_command_buffer);
  iree_hal_resource_set_free(command_buffer->resource_set);
  iree_arena_deinitialize(&command_buffer->arena);
  iree_allocator_free(command_buffer->host_allocator, command_buffer);
}

iree_hal_metal_command_list_t iree_hal_metal_command_buffer_commands(
    iree_hal_command_buffer_t* command_buffer) {
  return iree_hal_metal_command_buffer_cast(command_buffer)->commands;
}

//===----------------------------------------------------------------------===//
// Recording
//===----------------------------------------------------------------------===//

// Appends a zeroed command.
static iree_status_t iree_hal_metal_command_buffer_append(
    iree_hal_metal_command_buffer_t* command_buffer,
    iree_hal_metal_command_type_t type,
    iree_hal_metal_command_t** out_command) {
  iree_hal_metal_command_t* command = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate(&command_buffer->arena,
                                           sizeof(*command), (void**)&command));
  memset(command, 0, sizeof(*command));
  command->type = type;
  command->needs_barrier = command_buffer->has_pending_barrier;
  command_buffer->has_pending_barrier = false;
  *command_buffer->next_link = command;
  command_buffer->next_link = &command->next;
  ++command_buffer->commands.count;
  *out_command = command;
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_command_buffer_append_transfer(
    iree_hal_metal_command_buffer_t* command_buffer,
    const iree_hal_metal_transfer_t* transfer) {
  if (command_buffer->resource_set) {
    iree_hal_buffer_t* buffers[2] = {transfer->source_ref.buffer,
                                     transfer->target_ref.buffer};
    IREE_RETURN_IF_ERROR(iree_hal_resource_set_insert(
        command_buffer->resource_set, IREE_ARRAYSIZE(buffers), buffers));
  }
  iree_hal_metal_command_t* command = NULL;
  IREE_RETURN_IF_ERROR(iree_hal_metal_command_buffer_append(
      command_buffer, IREE_HAL_METAL_COMMAND_TYPE_TRANSFER, &command));
  command->transfer = *transfer;
  command_buffer->commands.has_transfers = true;
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_command_buffer_begin(
    iree_hal_command_buffer_t* base_command_buffer) {
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_command_buffer_end(
    iree_hal_command_buffer_t* base_command_buffer) {
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_command_buffer_begin_debug_group(
    iree_hal_command_buffer_t* base_command_buffer, iree_string_view_t label,
    iree_hal_label_color_t label_color,
    const iree_hal_label_location_t* location) {
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_command_buffer_end_debug_group(
    iree_hal_command_buffer_t* base_command_buffer) {
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_command_buffer_barrier(
    iree_hal_command_buffer_t* base_command_buffer,
    const iree_hal_barrier_t* barrier) {
  // Native barriers cover all stages and memory. Semaphores order the first
  // command after earlier submissions.
  iree_hal_metal_command_buffer_t* command_buffer =
      iree_hal_metal_command_buffer_cast(base_command_buffer);
  command_buffer->has_pending_barrier = command_buffer->commands.count != 0;
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_command_buffer_atomic_wait(
    iree_hal_command_buffer_t* base_command_buffer,
    iree_hal_execution_stage_t source_stage_mask,
    iree_hal_execution_stage_t target_stage_mask,
    iree_hal_buffer_ref_t target_ref, iree_hal_atomic_wait_params_t params) {
  return iree_make_status(IREE_STATUS_UNIMPLEMENTED,
                          "Metal command buffers do not support atomic waits");
}

static iree_status_t iree_hal_metal_command_buffer_atomic_store(
    iree_hal_command_buffer_t* base_command_buffer,
    iree_hal_execution_stage_t source_stage_mask,
    iree_hal_execution_stage_t target_stage_mask,
    iree_hal_buffer_ref_t target_ref, iree_hal_atomic_store_params_t params) {
  return iree_make_status(IREE_STATUS_UNIMPLEMENTED,
                          "Metal command buffers do not support atomic stores");
}

static iree_status_t iree_hal_metal_command_buffer_atomic_rmw(
    iree_hal_command_buffer_t* base_command_buffer,
    iree_hal_execution_stage_t source_stage_mask,
    iree_hal_execution_stage_t target_stage_mask,
    iree_hal_buffer_ref_t target_ref, iree_hal_atomic_rmw_params_t params) {
  return iree_make_status(
      IREE_STATUS_UNIMPLEMENTED,
      "Metal command buffers do not support atomic read-modify-write");
}

static iree_status_t iree_hal_metal_command_buffer_advise_buffer(
    iree_hal_command_buffer_t* base_command_buffer,
    iree_hal_buffer_ref_t buffer_ref, iree_hal_memory_advise_flags_t flags,
    uint64_t arg0, uint64_t arg1) {
  // The host and the GPU share coherent memory, so there is nothing to advise.
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_command_buffer_fill_buffer(
    iree_hal_command_buffer_t* base_command_buffer,
    iree_hal_buffer_ref_t target_ref, const void* pattern,
    iree_host_size_t pattern_length, const iree_hal_fill_region_t* region,
    iree_hal_fill_flags_t flags) {
  const iree_hal_metal_transfer_t transfer = {
      .source = IREE_HAL_METAL_TRANSFER_SOURCE_PATTERN,
      .pattern =
          iree_hal_metal_transfer_repeat_pattern(pattern, pattern_length),
      .target_ref = target_ref,
      .region =
          {
              .row_length = region->row_length,
              .row_count = region->row_count,
              .slice_count = region->slice_count,
              .target_strides = region->target_strides,
          },
  };
  return iree_hal_metal_command_buffer_append_transfer(
      iree_hal_metal_command_buffer_cast(base_command_buffer), &transfer);
}

static iree_status_t iree_hal_metal_command_buffer_update_buffer(
    iree_hal_command_buffer_t* base_command_buffer, const void* source_buffer,
    iree_host_size_t source_offset, iree_hal_buffer_ref_t target_ref,
    const iree_hal_transfer_region_t* region, iree_hal_update_flags_t flags) {
  iree_hal_metal_command_buffer_t* command_buffer =
      iree_hal_metal_command_buffer_cast(base_command_buffer);
  if (region->row_length == IREE_HAL_WHOLE_BUFFER) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "updates need an explicit length");
  }
  // Keep a packed copy of the source.
  const iree_host_size_t length =
      (iree_host_size_t)iree_hal_transfer_region_length(region);
  uint8_t* data = NULL;
  IREE_RETURN_IF_ERROR(
      iree_arena_allocate(&command_buffer->arena, length, (void**)&data));
  iree_hal_transfer_gather_host((const uint8_t*)source_buffer + source_offset,
                                region, 0, length, data);
  iree_hal_metal_transfer_t transfer = {
      .source = IREE_HAL_METAL_TRANSFER_SOURCE_HOST,
      .source_pointer = data,
      .target_ref = target_ref,
      .region = *region,
  };
  transfer.region.source_strides = (iree_hal_transfer_strides_t){
      .row_stride = region->row_length,
      .slice_stride = region->row_length * region->row_count,
  };
  return iree_hal_metal_command_buffer_append_transfer(command_buffer,
                                                       &transfer);
}

static iree_status_t iree_hal_metal_command_buffer_copy_buffer(
    iree_hal_command_buffer_t* base_command_buffer,
    iree_hal_buffer_ref_t source_ref, iree_hal_buffer_ref_t target_ref,
    const iree_hal_transfer_region_t* region, iree_hal_copy_flags_t flags) {
  const iree_hal_metal_transfer_t transfer = {
      .source = IREE_HAL_METAL_TRANSFER_SOURCE_BUFFER,
      .source_ref = source_ref,
      .target_ref = target_ref,
      .region = *region,
  };
  return iree_hal_metal_command_buffer_append_transfer(
      iree_hal_metal_command_buffer_cast(base_command_buffer), &transfer);
}

static iree_status_t iree_hal_metal_command_buffer_dispatch(
    iree_hal_command_buffer_t* base_command_buffer,
    iree_hal_executable_t* executable, iree_hal_executable_function_t function,
    const iree_hal_dispatch_config_t config, iree_const_byte_span_t constants,
    iree_hal_buffer_ref_list_t bindings, iree_hal_dispatch_flags_t flags) {
  iree_hal_metal_command_buffer_t* command_buffer =
      iree_hal_metal_command_buffer_cast(base_command_buffer);
  iree_hal_metal_dispatch_t dispatch;
  IREE_RETURN_IF_ERROR(iree_hal_metal_dispatch_initialize(
      base_command_buffer->queue_family, executable, function, &config,
      constants, bindings, flags, base_command_buffer->binding_capacity,
      &dispatch));
  if (iree_hal_metal_dispatch_is_empty(&dispatch)) {
    return iree_ok_status();
  }
  if (command_buffer->resource_set) {
    IREE_RETURN_IF_ERROR(iree_hal_metal_dispatch_retain_resources(
        &dispatch, command_buffer->resource_set));
  }
  uint8_t* constant_data = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate(
      &command_buffer->arena, constants.data_length, (void**)&constant_data));
  iree_hal_buffer_ref_t* binding_values = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
      &command_buffer->arena, bindings.count, sizeof(*binding_values),
      (void**)&binding_values));
  if (constants.data_length) {
    memcpy(constant_data, constants.data, constants.data_length);
  }
  if (bindings.count) {
    memcpy(binding_values, bindings.values,
           bindings.count * sizeof(*binding_values));
  }
  dispatch.constants.data = constant_data;
  dispatch.bindings.values = binding_values;
  iree_hal_metal_command_t* command = NULL;
  IREE_RETURN_IF_ERROR(iree_hal_metal_command_buffer_append(
      command_buffer, IREE_HAL_METAL_COMMAND_TYPE_DISPATCH, &command));
  command->dispatch = dispatch;
  return iree_ok_status();
}

static const iree_hal_command_buffer_vtable_t
    iree_hal_metal_command_buffer_vtable = {
        .destroy = iree_hal_metal_command_buffer_destroy,
        .begin = iree_hal_metal_command_buffer_begin,
        .end = iree_hal_metal_command_buffer_end,
        .begin_debug_group = iree_hal_metal_command_buffer_begin_debug_group,
        .end_debug_group = iree_hal_metal_command_buffer_end_debug_group,
        .barrier = iree_hal_metal_command_buffer_barrier,
        .atomic_wait = iree_hal_metal_command_buffer_atomic_wait,
        .atomic_store = iree_hal_metal_command_buffer_atomic_store,
        .atomic_rmw = iree_hal_metal_command_buffer_atomic_rmw,
        .advise_buffer = iree_hal_metal_command_buffer_advise_buffer,
        .fill_buffer = iree_hal_metal_command_buffer_fill_buffer,
        .update_buffer = iree_hal_metal_command_buffer_update_buffer,
        .copy_buffer = iree_hal_metal_command_buffer_copy_buffer,
        .dispatch = iree_hal_metal_command_buffer_dispatch,
};

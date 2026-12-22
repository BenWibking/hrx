// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/transfer.h"

#include "iree/hal/driver/metal/buffer.h"

// Longest row a single dispatch handles. Metal counts threads in 32 bits, and
// this keeps later pieces of a row aligned for any element size.
#define IREE_HAL_METAL_MAX_TRANSFER_ROW_LENGTH (UINT64_C(1) << 31)

uint32_t iree_hal_metal_transfer_repeat_pattern(const void* pattern,
                                                iree_host_size_t length) {
  uint32_t value = 0;
  memcpy(&value, pattern, length);
  if (length == 1) {
    value *= 0x01010101u;
  } else if (length == 2) {
    value *= 0x00010001u;
  }
  return value;
}

// References the bytes of |buffer| that |region| covers with |strides|.
static iree_hal_buffer_ref_t iree_hal_metal_transfer_make_ref(
    iree_hal_buffer_t* buffer, iree_device_size_t offset,
    const iree_hal_transfer_region_t* region,
    const iree_hal_transfer_strides_t* strides) {
  return iree_hal_make_buffer_ref(
      buffer, offset,
      iree_hal_transfer_range_length(region->row_length, region->row_count,
                                     region->slice_count, strides));
}

iree_hal_metal_transfer_t iree_hal_metal_transfer_from_operation(
    const iree_hal_transfer_operation_t* operation) {
  iree_hal_metal_transfer_t transfer = {
      .region = iree_hal_transfer_operation_region(operation),
  };
  const iree_hal_transfer_region_t* region = &transfer.region;
  iree_hal_buffer_t* source_buffer = NULL;
  iree_device_size_t source_offset = 0;
  iree_hal_buffer_t* target_buffer = NULL;
  iree_device_size_t target_offset = 0;
  switch (operation->type) {
    case IREE_HAL_TRANSFER_OPERATION_TYPE_FILL:
      transfer.source = IREE_HAL_METAL_TRANSFER_SOURCE_PATTERN;
      transfer.pattern = iree_hal_metal_transfer_repeat_pattern(
          operation->fill.pattern, operation->fill.pattern_length);
      target_buffer = operation->fill.target_buffer;
      target_offset = operation->fill.target_offset;
      break;
    case IREE_HAL_TRANSFER_OPERATION_TYPE_UPDATE:
      transfer.source = IREE_HAL_METAL_TRANSFER_SOURCE_HOST;
      transfer.source_pointer =
          (const uint8_t*)operation->update.source_buffer +
          operation->update.source_offset;
      target_buffer = operation->update.target_buffer;
      target_offset = operation->update.target_offset;
      break;
    case IREE_HAL_TRANSFER_OPERATION_TYPE_COPY:
      source_buffer = operation->copy.source_buffer;
      source_offset = operation->copy.source_offset;
      target_buffer = operation->copy.target_buffer;
      target_offset = operation->copy.target_offset;
      break;
    case IREE_HAL_TRANSFER_OPERATION_TYPE_UPLOAD:
      transfer.source = IREE_HAL_METAL_TRANSFER_SOURCE_HOST;
      transfer.source_pointer = operation->upload.source;
      target_buffer = operation->upload.target_buffer;
      target_offset = operation->upload.target_offset;
      break;
    case IREE_HAL_TRANSFER_OPERATION_TYPE_DOWNLOAD:
      source_buffer = operation->download.source_buffer;
      source_offset = operation->download.source_offset;
      transfer.target_pointer = operation->download.target;
      break;
  }
  if (source_buffer) {
    transfer.source = IREE_HAL_METAL_TRANSFER_SOURCE_BUFFER;
    transfer.source_ref = iree_hal_metal_transfer_make_ref(
        source_buffer, source_offset, region, &region->source_strides);
  }
  if (target_buffer) {
    transfer.target_ref = iree_hal_metal_transfer_make_ref(
        target_buffer, target_offset, region, &region->target_strides);
  }
  return transfer;
}

static iree_status_t iree_hal_metal_transfer_resolve_ref(
    iree_hal_buffer_binding_table_t binding_table, iree_hal_buffer_ref_t ref,
    iree_hal_metal_buffer_span_t* out_span) {
  iree_hal_buffer_ref_t resolved;
  IREE_RETURN_IF_ERROR(
      iree_hal_buffer_binding_table_resolve_ref(binding_table, ref, &resolved));
  if (!resolved.buffer) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "binding table slot %u has no buffer",
                            (uint32_t)ref.buffer_slot);
  }
  return iree_hal_metal_buffer_resolve(resolved.buffer, resolved.offset,
                                       resolved.length, out_span);
}

// Clears strides that have no meaning and turns packed rectangles into one row.
static void iree_hal_metal_transfer_region_simplify(
    iree_hal_transfer_region_t* region, bool has_source) {
  if (!has_source) {
    region->source_strides = (iree_hal_transfer_strides_t){0};
  }
  if (region->row_count <= 1) {
    region->source_strides.row_stride = 0;
    region->target_strides.row_stride = 0;
  }
  if (region->slice_count <= 1) {
    region->source_strides.slice_stride = 0;
    region->target_strides.slice_stride = 0;
  }
  if (iree_hal_transfer_range_is_linear(region->row_length, region->row_count,
                                        region->slice_count,
                                        &region->target_strides) &&
      (!has_source || iree_hal_transfer_range_is_linear(
                          region->row_length, region->row_count,
                          region->slice_count, &region->source_strides))) {
    *region = (iree_hal_transfer_region_t){
        .row_length = iree_hal_transfer_region_length(region),
        .row_count = 1,
        .slice_count = 1,
    };
  }
}

iree_status_t iree_hal_metal_transfer_resolve(
    const iree_hal_metal_transfer_t* transfer,
    iree_hal_buffer_binding_table_t binding_table,
    iree_hal_metal_resolved_transfer_t* out_resolved) {
  *out_resolved = (iree_hal_metal_resolved_transfer_t){
      .source = transfer->source,
      .pattern = transfer->pattern,
      .source_pointer = transfer->source_pointer,
      .target_pointer = transfer->target_pointer,
      .region = transfer->region,
  };
  iree_hal_metal_buffer_span_t source = {0};
  if (transfer->source == IREE_HAL_METAL_TRANSFER_SOURCE_BUFFER) {
    IREE_RETURN_IF_ERROR(iree_hal_metal_transfer_resolve_ref(
                             binding_table, transfer->source_ref, &source),
                         "transfer source");
    out_resolved->source_pointer = source.host_pointer;
    out_resolved->source_address = source.device_address;
  }
  iree_hal_metal_buffer_span_t target = {0};
  if (!transfer->target_pointer) {
    IREE_RETURN_IF_ERROR(iree_hal_metal_transfer_resolve_ref(
                             binding_table, transfer->target_ref, &target),
                         "transfer target");
    out_resolved->target_pointer = target.host_pointer;
    out_resolved->target_address = target.device_address;
  }
  iree_hal_transfer_region_t* region = &out_resolved->region;
  if (region->row_length == IREE_HAL_WHOLE_BUFFER) {
    if (transfer->source == IREE_HAL_METAL_TRANSFER_SOURCE_BUFFER &&
        source.byte_length != target.byte_length) {
      return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                              "whole-buffer copy from %" PRIdsz
                              " bytes to %" PRIdsz " bytes",
                              source.byte_length, target.byte_length);
    }
    region->row_length = target.byte_length;
  }
  iree_hal_metal_transfer_region_simplify(
      region, transfer->source != IREE_HAL_METAL_TRANSFER_SOURCE_PATTERN);
  return iree_ok_status();
}

void iree_hal_metal_resolved_transfer_run_on_host(
    const iree_hal_metal_resolved_transfer_t* transfer) {
  const iree_hal_transfer_region_t* region = &transfer->region;
  if (transfer->source != IREE_HAL_METAL_TRANSFER_SOURCE_PATTERN) {
    iree_hal_transfer_copy_host(transfer->source_pointer,
                                transfer->target_pointer, region);
    return;
  }
  for (uint64_t z = 0; z < region->slice_count; ++z) {
    for (uint64_t y = 0; y < region->row_count; ++y) {
      uint8_t* row = transfer->target_pointer +
                     z * region->target_strides.slice_stride +
                     y * region->target_strides.row_stride;
      memset_pattern4(row, &transfer->pattern, (size_t)region->row_length);
    }
  }
}

// Returns the most dispatches needed for |transfer|: one or more pieces of each
// row, each split into whole elements and a remainder.
static iree_host_size_t iree_hal_metal_transfer_max_dispatch_count(
    const iree_hal_metal_resolved_transfer_t* transfer) {
  return 2 * (iree_host_size_t)iree_device_size_ceil_div(
                 transfer->region.row_length,
                 IREE_HAL_METAL_MAX_TRANSFER_ROW_LENGTH);
}

iree_status_t iree_hal_metal_resolved_transfer_calculate_requirements(
    const iree_hal_metal_resolved_transfer_t* transfer,
    iree_host_size_t* out_length, iree_host_size_t* out_dispatch_capacity) {
  if (transfer->region.row_count > UINT32_MAX ||
      transfer->region.slice_count > UINT32_MAX) {
    return iree_make_status(IREE_STATUS_OUT_OF_RANGE,
                            "transfer has more than 2^32 rows or slices");
  }
  *out_dispatch_capacity = iree_hal_metal_transfer_max_dispatch_count(transfer);
  *out_length = *out_dispatch_capacity *
                sizeof(iree_hal_metal_native_transfer_arguments_t);
  if (transfer->source == IREE_HAL_METAL_TRANSFER_SOURCE_HOST &&
      !iree_host_size_checked_add(
          *out_length,
          (iree_host_size_t)iree_hal_transfer_region_length(&transfer->region),
          out_length)) {
    return iree_make_status(IREE_STATUS_RESOURCE_EXHAUSTED,
                            "transfer needs too much staging memory");
  }
  return iree_ok_status();
}

// Returns the largest supported element size that divides |bits|, an OR of
// addresses and strides.
static uint32_t iree_hal_metal_transfer_element_size(uint64_t bits) {
  return (bits & 3) ? 1 : (bits & 15) ? 4 : 16;
}

static iree_hal_metal_native_transfer_kernel_t iree_hal_metal_transfer_kernel(
    bool is_fill, uint32_t element_size) {
  switch (element_size) {
    case 16:
      return is_fill ? IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_FILL_16
                     : IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_COPY_16;
    case 4:
      return is_fill ? IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_FILL_4
                     : IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_COPY_4;
    default:
      return is_fill ? IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_FILL_1
                     : IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_COPY_1;
  }
}

iree_host_size_t iree_hal_metal_resolved_transfer_prepare(
    const iree_hal_metal_resolved_transfer_t* transfer, uint8_t* memory,
    uint64_t memory_address,
    iree_hal_metal_transfer_dispatch_t* out_dispatches) {
  const bool is_fill =
      transfer->source == IREE_HAL_METAL_TRANSFER_SOURCE_PATTERN;
  const iree_hal_transfer_region_t* region = &transfer->region;
  uint64_t source_address = transfer->source_address;
  iree_hal_transfer_strides_t source_strides = region->source_strides;
  if (transfer->source == IREE_HAL_METAL_TRANSFER_SOURCE_HOST) {
    // Rows are packed after the arguments.
    const iree_host_size_t data_offset =
        iree_hal_metal_transfer_max_dispatch_count(transfer) *
        sizeof(iree_hal_metal_native_transfer_arguments_t);
    iree_hal_transfer_gather_host(
        transfer->source_pointer, region, 0,
        (iree_host_size_t)iree_hal_transfer_region_length(region),
        memory + data_offset);
    source_address = memory_address + data_offset;
    source_strides.row_stride = region->row_count > 1 ? region->row_length : 0;
    source_strides.slice_stride =
        region->slice_count > 1 ? region->row_length * region->row_count : 0;
  }
  iree_hal_metal_native_transfer_arguments_t* arguments =
      (iree_hal_metal_native_transfer_arguments_t*)memory;
  iree_host_size_t count = 0;
  uint64_t offset = 0;
  while (offset < region->row_length) {
    uint64_t length = iree_min(region->row_length - offset,
                               IREE_HAL_METAL_MAX_TRANSFER_ROW_LENGTH);
    uint32_t element_size = iree_hal_metal_transfer_element_size(
        (is_fill ? 0 : source_address + offset) |
        (transfer->target_address + offset) | source_strides.row_stride |
        source_strides.slice_stride | region->target_strides.row_stride |
        region->target_strides.slice_stride);
    if (length < element_size) {
      element_size = 1;
    }
    length -= length % element_size;
    *arguments = (iree_hal_metal_native_transfer_arguments_t){
        .source_address = is_fill ? 0 : source_address + offset,
        .target_address = transfer->target_address + offset,
        .source_row_stride = source_strides.row_stride,
        .source_slice_stride = source_strides.slice_stride,
        .target_row_stride = region->target_strides.row_stride,
        .target_slice_stride = region->target_strides.slice_stride,
        .pattern = transfer->pattern,
    };
    out_dispatches[count] = (iree_hal_metal_transfer_dispatch_t){
        .kernel = iree_hal_metal_transfer_kernel(is_fill, element_size),
        .argument_address = memory_address + count * sizeof(*arguments),
        .thread_count = {(uint32_t)(length / element_size),
                         (uint32_t)region->row_count,
                         (uint32_t)region->slice_count},
    };
    ++arguments;
    ++count;
    offset += length;
  }
  return count;
}

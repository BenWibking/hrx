// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/image/image.h"

#include <string.h>

enum {
  IREE_HAL_METAL_IMAGE_VERSION = 1,
  IREE_HAL_METAL_IMAGE_HEADER_SIZE = 16,
  IREE_HAL_METAL_IMAGE_KERNEL_SIZE = 24,
  IREE_HAL_METAL_IMAGE_PARAMETER_SIZE = 8,
  IREE_HAL_METAL_IMAGE_FOOTER_SIZE = 16,
};

static const uint8_t kMagic[8] = {'H', 'R', 'X', 'M', 'E', 'T', 'A', 'L'};

//===----------------------------------------------------------------------===//
// Verification
//===----------------------------------------------------------------------===//

static iree_status_t iree_hal_metal_image_verify_kernel(
    const iree_hal_metal_image_kernel_t* kernel) {
  if (iree_string_view_is_empty(kernel->name)) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "Metal image kernel has no name");
  }
  uint64_t thread_count = 1;
  for (iree_host_size_t i = 0; i < 3; ++i) {
    // The running product stays below 2^32, so this cannot overflow.
    thread_count *= kernel->threadgroup_size[i];
    if (thread_count == 0 || thread_count > UINT32_MAX) {
      return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                              "Metal image kernel '%.*s' has an invalid "
                              "threadgroup size",
                              (int)kernel->name.size, kernel->name.data);
    }
  }
  if (kernel->argument_byte_length >
          IREE_HAL_METAL_IMAGE_MAX_ARGUMENT_BYTE_LENGTH ||
      kernel->argument_byte_length % IREE_HAL_METAL_IMAGE_ARGUMENT_ALIGNMENT) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "Metal image kernel '%.*s' has an invalid argument "
                            "block length %u",
                            (int)kernel->name.size, kernel->name.data,
                            kernel->argument_byte_length);
  }
  uint32_t previous_end = 0;
  for (uint32_t i = 0; i < kernel->parameter_count; ++i) {
    const iree_hal_metal_image_parameter_t* parameter = &kernel->parameters[i];
    bool valid = false;
    switch (parameter->kind) {
      case IREE_HAL_METAL_IMAGE_PARAMETER_KIND_BINDING:
        valid = parameter->byte_length == sizeof(uint64_t);
        break;
      case IREE_HAL_METAL_IMAGE_PARAMETER_KIND_CONSTANT:
        valid = parameter->byte_length <= sizeof(uint64_t) &&
                iree_host_size_is_power_of_two(parameter->byte_length);
        break;
    }
    valid = valid && parameter->byte_offset % parameter->byte_length == 0 &&
            parameter->byte_offset >= previous_end &&
            parameter->byte_offset <= kernel->argument_byte_length &&
            parameter->byte_length <=
                kernel->argument_byte_length - parameter->byte_offset;
    if (!valid) {
      return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                              "Metal image kernel '%.*s' has an invalid "
                              "parameter %u",
                              (int)kernel->name.size, kernel->name.data, i);
    }
    previous_end = parameter->byte_offset + parameter->byte_length;
  }
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_image_verify(
    const iree_hal_metal_image_t* image) {
  if (image->library.data_length == 0) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "Metal image has no library");
  }
  if (image->minimum_gpu_family == 0 || image->kernel_count == 0) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "Metal image must name a GPU family and a kernel");
  }
  for (uint32_t i = 0; i < image->kernel_count; ++i) {
    const iree_hal_metal_image_kernel_t* kernel = &image->kernels[i];
    IREE_RETURN_IF_ERROR(iree_hal_metal_image_verify_kernel(kernel));
    for (uint32_t j = 0; j < i; ++j) {
      if (iree_string_view_equal(image->kernels[j].name, kernel->name)) {
        return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                                "Metal image has two kernels named '%.*s'",
                                (int)kernel->name.size, kernel->name.data);
      }
    }
  }
  return iree_ok_status();
}

//===----------------------------------------------------------------------===//
// Writing
//===----------------------------------------------------------------------===//

static uint8_t* iree_hal_metal_image_put_u16(uint8_t* target, uint16_t value) {
  iree_unaligned_store_le_u16((uint16_t*)target, value);
  return target + sizeof(value);
}

static uint8_t* iree_hal_metal_image_put_u32(uint8_t* target, uint32_t value) {
  iree_unaligned_store_le_u32((uint32_t*)target, value);
  return target + sizeof(value);
}

static uint8_t* iree_hal_metal_image_put_bytes(uint8_t* target,
                                               const void* data,
                                               iree_host_size_t length) {
  memcpy(target, data, length);
  return target + length;
}

iree_status_t iree_hal_metal_image_write(const iree_hal_metal_image_t* image,
                                         iree_allocator_t allocator,
                                         iree_byte_span_t* out_contents) {
  *out_contents = iree_byte_span_empty();
  IREE_RETURN_IF_ERROR(iree_hal_metal_image_verify(image));

  // Every counted object is already in memory, so 64-bit sums cannot overflow.
  uint64_t parameter_count = 0;
  uint64_t name_length = 0;
  for (uint32_t i = 0; i < image->kernel_count; ++i) {
    parameter_count += image->kernels[i].parameter_count;
    name_length += image->kernels[i].name.size;
  }
  const uint64_t record_length =
      IREE_HAL_METAL_IMAGE_HEADER_SIZE +
      (uint64_t)image->kernel_count * IREE_HAL_METAL_IMAGE_KERNEL_SIZE +
      parameter_count * IREE_HAL_METAL_IMAGE_PARAMETER_SIZE + name_length;
  if (record_length > UINT32_MAX) {
    return iree_make_status(IREE_STATUS_OUT_OF_RANGE,
                            "Metal image record exceeds 4 GiB");
  }
  const iree_host_size_t total_length = image->library.data_length +
                                        (iree_host_size_t)record_length +
                                        IREE_HAL_METAL_IMAGE_FOOTER_SIZE;
  uint8_t* data = NULL;
  IREE_RETURN_IF_ERROR(iree_allocator_malloc_uninitialized(
      allocator, total_length, (void**)&data));

  uint8_t* target = iree_hal_metal_image_put_bytes(data, image->library.data,
                                                   image->library.data_length);
  target = iree_hal_metal_image_put_u32(target, image->minimum_gpu_family);
  target = iree_hal_metal_image_put_u16(target, image->air_version_major);
  target = iree_hal_metal_image_put_u16(target, image->air_version_minor);
  target = iree_hal_metal_image_put_u32(target, image->kernel_count);
  target = iree_hal_metal_image_put_u32(target, (uint32_t)parameter_count);
  for (uint32_t i = 0; i < image->kernel_count; ++i) {
    const iree_hal_metal_image_kernel_t* kernel = &image->kernels[i];
    target = iree_hal_metal_image_put_u32(target, (uint32_t)kernel->name.size);
    for (iree_host_size_t j = 0; j < 3; ++j) {
      target =
          iree_hal_metal_image_put_u32(target, kernel->threadgroup_size[j]);
    }
    target = iree_hal_metal_image_put_u32(target, kernel->argument_byte_length);
    target = iree_hal_metal_image_put_u32(target, kernel->parameter_count);
  }
  for (uint32_t i = 0; i < image->kernel_count; ++i) {
    const iree_hal_metal_image_kernel_t* kernel = &image->kernels[i];
    for (uint32_t j = 0; j < kernel->parameter_count; ++j) {
      const iree_hal_metal_image_parameter_t* parameter =
          &kernel->parameters[j];
      target = iree_hal_metal_image_put_u16(target, (uint16_t)parameter->kind);
      target = iree_hal_metal_image_put_u16(target, parameter->byte_length);
      target = iree_hal_metal_image_put_u32(target, parameter->byte_offset);
    }
  }
  for (uint32_t i = 0; i < image->kernel_count; ++i) {
    const iree_string_view_t name = image->kernels[i].name;
    target = iree_hal_metal_image_put_bytes(target, name.data, name.size);
  }
  target = iree_hal_metal_image_put_u32(target, (uint32_t)record_length);
  target = iree_hal_metal_image_put_u32(target, IREE_HAL_METAL_IMAGE_VERSION);
  target = iree_hal_metal_image_put_bytes(target, kMagic, sizeof(kMagic));
  IREE_ASSERT_EQ(target, data + total_length);
  *out_contents = iree_make_byte_span(data, total_length);
  return iree_ok_status();
}

//===----------------------------------------------------------------------===//
// Parsing
//===----------------------------------------------------------------------===//

iree_status_t iree_hal_metal_image_parse(iree_const_byte_span_t contents,
                                         iree_allocator_t allocator,
                                         iree_hal_metal_image_t** out_image) {
  *out_image = NULL;
  if (contents.data_length < IREE_HAL_METAL_IMAGE_FOOTER_SIZE) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "Metal image is truncated");
  }
  const iree_host_size_t body_length =
      contents.data_length - IREE_HAL_METAL_IMAGE_FOOTER_SIZE;
  const uint8_t* footer = contents.data + body_length;
  if (memcmp(footer + 8, kMagic, sizeof(kMagic)) != 0) {
    return iree_make_status(
        IREE_STATUS_INVALID_ARGUMENT,
        "Metal image has no kernel record; libraries built by other tools "
        "cannot be loaded");
  }
  const uint32_t record_length = iree_unaligned_load_le_u32(footer);
  const uint32_t version = iree_unaligned_load_le_u32(footer + 4);
  if (version != IREE_HAL_METAL_IMAGE_VERSION) {
    return iree_make_status(IREE_STATUS_INCOMPATIBLE,
                            "Metal image has record version %u; expected %u",
                            version, IREE_HAL_METAL_IMAGE_VERSION);
  }
  if (record_length < IREE_HAL_METAL_IMAGE_HEADER_SIZE ||
      record_length > body_length) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "Metal image has an invalid record length");
  }
  const uint8_t* record = footer - record_length;
  const uint32_t kernel_count = iree_unaligned_load_le_u32(record + 8);
  const uint32_t parameter_count = iree_unaligned_load_le_u32(record + 12);
  const uint64_t fixed_length =
      IREE_HAL_METAL_IMAGE_HEADER_SIZE +
      (uint64_t)kernel_count * IREE_HAL_METAL_IMAGE_KERNEL_SIZE +
      (uint64_t)parameter_count * IREE_HAL_METAL_IMAGE_PARAMETER_SIZE;
  if (fixed_length > record_length) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "Metal image tables exceed the record");
  }

  iree_hal_metal_image_t* image = NULL;
  iree_hal_metal_image_kernel_t* kernels = NULL;
  iree_hal_metal_image_parameter_t* parameters = NULL;
  iree_host_size_t total_size = 0;
  iree_host_size_t kernels_offset = 0;
  iree_host_size_t parameters_offset = 0;
  IREE_RETURN_IF_ERROR(IREE_STRUCT_LAYOUT(
      sizeof(*image), &total_size,
      IREE_STRUCT_FIELD(kernel_count, iree_hal_metal_image_kernel_t,
                        &kernels_offset),
      IREE_STRUCT_FIELD(parameter_count, iree_hal_metal_image_parameter_t,
                        &parameters_offset)));
  IREE_RETURN_IF_ERROR(
      iree_allocator_malloc(allocator, total_size, (void**)&image));
  kernels = (iree_hal_metal_image_kernel_t*)((uint8_t*)image + kernels_offset);
  parameters =
      (iree_hal_metal_image_parameter_t*)((uint8_t*)image + parameters_offset);
  image->library =
      iree_make_const_byte_span(contents.data, body_length - record_length);
  image->minimum_gpu_family = iree_unaligned_load_le_u32(record);
  image->air_version_major = iree_unaligned_load_le_u16(record + 4);
  image->air_version_minor = iree_unaligned_load_le_u16(record + 6);
  image->kernel_count = kernel_count;
  image->kernels = kernels;

  const uint8_t* source = record + IREE_HAL_METAL_IMAGE_HEADER_SIZE;
  const char* name_data = (const char*)record + fixed_length;
  iree_host_size_t remaining_name_length =
      record_length - (iree_host_size_t)fixed_length;
  uint32_t remaining_parameter_count = parameter_count;
  bool valid = true;
  for (uint32_t i = 0; i < kernel_count && valid; ++i) {
    iree_hal_metal_image_kernel_t* kernel = &kernels[i];
    const uint32_t name_length = iree_unaligned_load_le_u32(source);
    for (iree_host_size_t j = 0; j < 3; ++j) {
      kernel->threadgroup_size[j] =
          iree_unaligned_load_le_u32(source + 4 + 4 * j);
    }
    kernel->argument_byte_length = iree_unaligned_load_le_u32(source + 16);
    kernel->parameter_count = iree_unaligned_load_le_u32(source + 20);
    source += IREE_HAL_METAL_IMAGE_KERNEL_SIZE;
    valid = name_length <= remaining_name_length &&
            kernel->parameter_count <= remaining_parameter_count;
    if (valid) {
      kernel->name = iree_make_string_view(name_data, name_length);
      name_data += name_length;
      remaining_name_length -= name_length;
      kernel->parameters =
          parameters + (parameter_count - remaining_parameter_count);
      remaining_parameter_count -= kernel->parameter_count;
    }
  }
  for (uint32_t i = 0; i < parameter_count && valid; ++i) {
    parameters[i] = (iree_hal_metal_image_parameter_t){
        .kind =
            (iree_hal_metal_image_parameter_kind_t)iree_unaligned_load_le_u16(
                source),
        .byte_length = iree_unaligned_load_le_u16(source + 2),
        .byte_offset = iree_unaligned_load_le_u32(source + 4),
    };
    source += IREE_HAL_METAL_IMAGE_PARAMETER_SIZE;
  }
  iree_status_t status = iree_ok_status();
  if (!valid || remaining_name_length != 0 || remaining_parameter_count != 0) {
    status = iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                              "Metal image kernels disagree with its tables");
  }
  if (iree_status_is_ok(status)) {
    status = iree_hal_metal_image_verify(image);
  }
  if (iree_status_is_ok(status)) {
    *out_image = image;
  } else {
    iree_allocator_free(allocator, image);
  }
  return status;
}

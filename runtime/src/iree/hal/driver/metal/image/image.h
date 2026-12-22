// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Metal executable images: a Metal library followed by a kernel record.
//
//   [ Metal library ][ record ][ footer ]
//
// The record carries what Metal reflection cannot: the arguments a kernel reads
// through the single block bound at buffer(0). Compilers append it and the
// driver removes it, so Metal only ever receives the original library bytes.
// All fields are little-endian and may be unaligned.
//
//   record:    u32 minimum_gpu_family
//              u16 air_version_major, air_version_minor
//              u32 kernel_count, u32 parameter_count
//              kernel[kernel_count]
//              parameter[parameter_count]
//              kernel names in order, without separators
//   kernel:    u32 name_length, u32 threadgroup_size[3],
//              u32 argument_byte_length, u32 parameter_count
//   parameter: u16 kind, u16 byte_length, u32 byte_offset
//   footer:    u32 record_length, u32 version, u8 magic[8]

#ifndef IREE_HAL_DRIVER_METAL_IMAGE_IMAGE_H_
#define IREE_HAL_DRIVER_METAL_IMAGE_IMAGE_H_

#include "iree/base/api.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

enum {
  // Largest argument block of one kernel.
  IREE_HAL_METAL_IMAGE_MAX_ARGUMENT_BYTE_LENGTH = 4096,
  // Alignment of an argument block and granularity of its length.
  IREE_HAL_METAL_IMAGE_ARGUMENT_ALIGNMENT = 8,
};

typedef enum iree_hal_metal_image_parameter_kind_e {
  // The 64-bit device address of a buffer range.
  IREE_HAL_METAL_IMAGE_PARAMETER_KIND_BINDING = 0,
  // A scalar of 1, 2, 4 or 8 bytes stored by value.
  IREE_HAL_METAL_IMAGE_PARAMETER_KIND_CONSTANT = 1,
} iree_hal_metal_image_parameter_kind_t;

// One kernel parameter in the argument block.
typedef struct iree_hal_metal_image_parameter_t {
  // What the host stores in the block.
  iree_hal_metal_image_parameter_kind_t kind;
  // Bytes stored by the host.
  uint16_t byte_length;
  // Offset in the block, aligned to |byte_length|.
  uint32_t byte_offset;
} iree_hal_metal_image_parameter_t;

// One kernel exported by the library.
typedef struct iree_hal_metal_image_kernel_t {
  // Function name in the library, unique within the image.
  iree_string_view_t name;
  // Required threads per threadgroup, all nonzero.
  uint32_t threadgroup_size[3];
  // Argument block length, a multiple of the argument alignment. May be zero.
  uint32_t argument_byte_length;
  // Number of |parameters|.
  uint32_t parameter_count;
  // Parameters in signature order, which is also ascending block order.
  const iree_hal_metal_image_parameter_t* parameters;
} iree_hal_metal_image_kernel_t;

// Contents of one image.
typedef struct iree_hal_metal_image_t {
  // Library bytes to pass to Metal.
  iree_const_byte_span_t library;
  // Lowest supported Apple GPU family, such as 7 for MTLGPUFamilyApple7.
  uint32_t minimum_gpu_family;
  // AIR version of the library. Metal does not check it.
  uint16_t air_version_major;
  uint16_t air_version_minor;
  // Number of |kernels|.
  uint32_t kernel_count;
  // Kernels in the compiler's order.
  const iree_hal_metal_image_kernel_t* kernels;
} iree_hal_metal_image_t;

// Verifies and serializes |image|. The caller releases |out_contents| with
// |allocator|.
iree_status_t iree_hal_metal_image_write(const iree_hal_metal_image_t* image,
                                         iree_allocator_t allocator,
                                         iree_byte_span_t* out_contents);

// Parses and verifies untrusted |contents|. The image is one allocation the
// caller releases with |allocator|. Its library and kernel names borrow
// |contents|. Only Metal can determine whether the library is valid and
// defines the named kernels.
iree_status_t iree_hal_metal_image_parse(iree_const_byte_span_t contents,
                                         iree_allocator_t allocator,
                                         iree_hal_metal_image_t** out_image);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_IMAGE_IMAGE_H_

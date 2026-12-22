// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loom/target/emit/air/metallib_writer.h"

#include <string.h>

#include "loom/target/emit/air/module_builder.h"
#include "loom/util/digest.h"

enum {
  LOOM_AIR_METALLIB_HEADER_LENGTH = 88,
  // Container format version written by the Metal 4.0 toolchain.
  LOOM_AIR_METALLIB_FILE_VERSION_MAJOR = 2,
  LOOM_AIR_METALLIB_FILE_VERSION_MINOR = 9,
  LOOM_AIR_METALLIB_PLATFORM_MACOS = 0x8001,
  LOOM_AIR_METALLIB_FILE_TYPE_EXECUTABLE = 0,
  LOOM_AIR_METALLIB_OS_MACOS = 0x81,
  LOOM_AIR_METALLIB_FUNCTION_TYPE_KERNEL = 2,
  // Tag and u16 payload length.
  LOOM_AIR_METALLIB_TAG_HEADER_LENGTH = 6,
  LOOM_AIR_METALLIB_END_TAG_LENGTH = 4,
  LOOM_AIR_METALLIB_HASH_LENGTH = 32,
  LOOM_AIR_METALLIB_UUID_LENGTH = 16,
  // Bytes of one entry excluding its NUL-terminated name.
  LOOM_AIR_METALLIB_ENTRY_FIXED_LENGTH =
      4 + LOOM_AIR_METALLIB_TAG_HEADER_LENGTH +   // NAME
      LOOM_AIR_METALLIB_TAG_HEADER_LENGTH + 1 +   // TYPE
      LOOM_AIR_METALLIB_TAG_HEADER_LENGTH + 32 +  // HASH
      LOOM_AIR_METALLIB_TAG_HEADER_LENGTH + 8 +   // MDSZ
      LOOM_AIR_METALLIB_TAG_HEADER_LENGTH + 24 +  // OFFT
      LOOM_AIR_METALLIB_TAG_HEADER_LENGTH + 8 +   // VERS
      LOOM_AIR_METALLIB_END_TAG_LENGTH,
  // UUID tag followed by the required end tag.
  LOOM_AIR_METALLIB_EXTENSION_LENGTH = LOOM_AIR_METALLIB_TAG_HEADER_LENGTH +
                                       LOOM_AIR_METALLIB_UUID_LENGTH +
                                       LOOM_AIR_METALLIB_END_TAG_LENGTH,
  // One empty tag group: u32 length and end tag.
  LOOM_AIR_METALLIB_EMPTY_METADATA_LENGTH =
      4 + LOOM_AIR_METALLIB_END_TAG_LENGTH,
};

static uint8_t* loom_air_metallib_put_bytes(uint8_t* target, const void* data,
                                            iree_host_size_t length) {
  memcpy(target, data, length);
  return target + length;
}

static uint8_t* loom_air_metallib_put_u16(uint8_t* target, uint16_t value) {
  iree_unaligned_store_le_u16(target, value);
  return target + sizeof(value);
}

static uint8_t* loom_air_metallib_put_u32(uint8_t* target, uint32_t value) {
  iree_unaligned_store_le_u32(target, value);
  return target + sizeof(value);
}

static uint8_t* loom_air_metallib_put_u64(uint8_t* target, uint64_t value) {
  iree_unaligned_store_le_u64(target, value);
  return target + sizeof(value);
}

static uint8_t* loom_air_metallib_put_tag(uint8_t* target, const char tag[4],
                                          uint16_t payload_length) {
  target = loom_air_metallib_put_bytes(target, tag, 4);
  return loom_air_metallib_put_u16(target, payload_length);
}

static uint8_t* loom_air_metallib_put_end(uint8_t* target) {
  return loom_air_metallib_put_bytes(target, "ENDT", 4);
}

static uint8_t* loom_air_metallib_put_entry(uint8_t* target,
                                            iree_string_view_t name,
                                            const uint8_t* hash,
                                            uint64_t bitcode_offset,
                                            uint64_t bitcode_length) {
  target = loom_air_metallib_put_u32(
      target, (uint32_t)(LOOM_AIR_METALLIB_ENTRY_FIXED_LENGTH + name.size + 1));
  target = loom_air_metallib_put_tag(target, "NAME", (uint16_t)(name.size + 1));
  target = loom_air_metallib_put_bytes(target, name.data, name.size);
  *target++ = 0;
  target = loom_air_metallib_put_tag(target, "TYPE", 1);
  *target++ = LOOM_AIR_METALLIB_FUNCTION_TYPE_KERNEL;
  target =
      loom_air_metallib_put_tag(target, "HASH", LOOM_AIR_METALLIB_HASH_LENGTH);
  target =
      loom_air_metallib_put_bytes(target, hash, LOOM_AIR_METALLIB_HASH_LENGTH);
  target = loom_air_metallib_put_tag(target, "MDSZ", 8);
  target = loom_air_metallib_put_u64(target, bitcode_length);
  // Offsets in the public metadata, private metadata, and bitcode sections.
  // Every kernel shares the first, empty, metadata groups.
  target = loom_air_metallib_put_tag(target, "OFFT", 24);
  target = loom_air_metallib_put_u64(target, 0);
  target = loom_air_metallib_put_u64(target, 0);
  target = loom_air_metallib_put_u64(target, bitcode_offset);
  target = loom_air_metallib_put_tag(target, "VERS", 8);
  target = loom_air_metallib_put_u16(target, LOOM_AIR_VERSION_MAJOR);
  target = loom_air_metallib_put_u16(target, LOOM_AIR_VERSION_MINOR);
  target = loom_air_metallib_put_u16(target, LOOM_AIR_LANGUAGE_VERSION_MAJOR);
  target = loom_air_metallib_put_u16(target, LOOM_AIR_LANGUAGE_VERSION_MINOR);
  return loom_air_metallib_put_end(target);
}

// Returns true when |functions[index]| reuses its predecessor's module.
static bool loom_air_metallib_shares_module(
    const loom_air_metallib_function_t* functions, iree_host_size_t index) {
  return index > 0 &&
         functions[index].bitcode.data == functions[index - 1].bitcode.data;
}

iree_status_t loom_air_metallib_write(
    const loom_air_metallib_function_t* functions,
    iree_host_size_t function_count, iree_allocator_t allocator,
    iree_byte_span_t* out_metallib) {
  *out_metallib = iree_byte_span_empty();
  iree_host_size_t entries_length = 0;
  iree_host_size_t bitcode_length = 0;
  for (iree_host_size_t i = 0; i < function_count; ++i) {
    if (!loom_air_metallib_shares_module(functions, i)) {
      bitcode_length += functions[i].bitcode.data_length;
    }
    if (functions[i].name.size >= UINT16_MAX) {
      return iree_make_status(IREE_STATUS_OUT_OF_RANGE,
                              "metallib kernel name exceeds 65534 bytes");
    }
    entries_length +=
        LOOM_AIR_METALLIB_ENTRY_FIXED_LENGTH + functions[i].name.size + 1;
  }
  const uint64_t functions_offset = LOOM_AIR_METALLIB_HEADER_LENGTH;
  const uint64_t public_metadata_offset = functions_offset + 4 +
                                          entries_length +
                                          LOOM_AIR_METALLIB_EXTENSION_LENGTH;
  const uint64_t private_metadata_offset =
      public_metadata_offset + LOOM_AIR_METALLIB_EMPTY_METADATA_LENGTH;
  const uint64_t bitcode_offset =
      private_metadata_offset + LOOM_AIR_METALLIB_EMPTY_METADATA_LENGTH;
  const uint64_t file_length = bitcode_offset + bitcode_length;

  uint8_t* data = NULL;
  IREE_RETURN_IF_ERROR(iree_allocator_malloc(
      allocator, (iree_host_size_t)file_length, (void**)&data));

  uint8_t* target = loom_air_metallib_put_bytes(data, "MTLB", 4);
  target = loom_air_metallib_put_u16(target, LOOM_AIR_METALLIB_PLATFORM_MACOS);
  target =
      loom_air_metallib_put_u16(target, LOOM_AIR_METALLIB_FILE_VERSION_MAJOR);
  target =
      loom_air_metallib_put_u16(target, LOOM_AIR_METALLIB_FILE_VERSION_MINOR);
  *target++ = LOOM_AIR_METALLIB_FILE_TYPE_EXECUTABLE;
  *target++ = LOOM_AIR_METALLIB_OS_MACOS;
  target = loom_air_metallib_put_u16(target, LOOM_AIR_DEPLOYMENT_VERSION_MAJOR);
  target = loom_air_metallib_put_u16(target, LOOM_AIR_DEPLOYMENT_VERSION_MINOR);
  target = loom_air_metallib_put_u64(target, file_length);
  target = loom_air_metallib_put_u64(target, functions_offset);
  // The function list length excludes its leading entry count.
  target = loom_air_metallib_put_u64(target, entries_length);
  target = loom_air_metallib_put_u64(target, public_metadata_offset);
  target = loom_air_metallib_put_u64(target,
                                     LOOM_AIR_METALLIB_EMPTY_METADATA_LENGTH);
  target = loom_air_metallib_put_u64(target, private_metadata_offset);
  target = loom_air_metallib_put_u64(target,
                                     LOOM_AIR_METALLIB_EMPTY_METADATA_LENGTH);
  target = loom_air_metallib_put_u64(target, bitcode_offset);
  target = loom_air_metallib_put_u64(target, bitcode_length);
  IREE_ASSERT_EQ(target, data + functions_offset);

  target = loom_air_metallib_put_u32(target, (uint32_t)function_count);
  uint8_t* bitcode_target = data + bitcode_offset;
  uint64_t module_offset = 0;
  loom_sha256_t hash = {0};
  for (iree_host_size_t i = 0; i < function_count; ++i) {
    const iree_const_byte_span_t bitcode = functions[i].bitcode;
    if (!loom_air_metallib_shares_module(functions, i)) {
      module_offset = (uint64_t)(bitcode_target - data) - bitcode_offset;
      bitcode_target = loom_air_metallib_put_bytes(bitcode_target, bitcode.data,
                                                   bitcode.data_length);
      loom_sha256_compute(bitcode, &hash);
    }
    target = loom_air_metallib_put_entry(target, functions[i].name, hash.bytes,
                                         module_offset, bitcode.data_length);
  }
  IREE_ASSERT_EQ(bitcode_target, data + file_length);
  // The entries hash every module, so a library UUID derived from them keeps
  // output deterministic.
  loom_sha256_compute(
      iree_make_const_byte_span(data + functions_offset,
                                (iree_host_size_t)(target - data) -
                                    (iree_host_size_t)functions_offset),
      &hash);
  target =
      loom_air_metallib_put_tag(target, "UUID", LOOM_AIR_METALLIB_UUID_LENGTH);
  target = loom_air_metallib_put_bytes(target, hash.bytes,
                                       LOOM_AIR_METALLIB_UUID_LENGTH);
  target = loom_air_metallib_put_end(target);
  for (iree_host_size_t i = 0; i < 2; ++i) {
    target =
        loom_air_metallib_put_u32(target, LOOM_AIR_METALLIB_END_TAG_LENGTH);
    target = loom_air_metallib_put_end(target);
  }
  IREE_ASSERT_EQ(target, data + bitcode_offset);
  *out_metallib = iree_make_byte_span(data, (iree_host_size_t)file_length);
  return iree_ok_status();
}

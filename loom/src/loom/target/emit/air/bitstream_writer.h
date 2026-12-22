// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// LLVM bitstream container writer used for AIR modules.
//
// Implements only what an AIR module needs: nested blocks, unabbreviated
// records, and one blob record form. The writer owns 32-bit little-endian word
// storage. Callers provide well-formed nesting.

#ifndef LOOM_TARGET_EMIT_AIR_BITSTREAM_WRITER_H_
#define LOOM_TARGET_EMIT_AIR_BITSTREAM_WRITER_H_

#include "iree/base/api.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
  // Maximum supported block nesting depth.
  LOOM_AIR_BITSTREAM_MAX_BLOCK_DEPTH = 4,
};

typedef struct loom_air_bitstream_block_t {
  // Abbreviation ID width of the enclosing scope, restored on exit.
  uint32_t outer_abbreviation_width;
  // Index of the block-length word patched on exit.
  iree_host_size_t length_word_index;
} loom_air_bitstream_block_t;

typedef struct loom_air_bitstream_writer_t {
  // Allocator used for word storage.
  iree_allocator_t allocator;
  // Completed 32-bit words.
  uint32_t* words;
  // Number of completed words.
  iree_host_size_t word_count;
  // Allocated word capacity.
  iree_host_size_t word_capacity;
  // Low |pending_bit_count| bits not yet forming a complete word.
  uint64_t pending_bits;
  // Number of valid bits in |pending_bits|, always below 32 between calls.
  uint32_t pending_bit_count;
  // Abbreviation ID width of the current scope.
  uint32_t abbreviation_width;
  // Open blocks, outermost first.
  loom_air_bitstream_block_t blocks[LOOM_AIR_BITSTREAM_MAX_BLOCK_DEPTH];
  // Number of open blocks.
  uint32_t block_depth;
} loom_air_bitstream_writer_t;

// Initializes an empty bitstream at top-level scope.
void loom_air_bitstream_initialize(iree_allocator_t allocator,
                                   loom_air_bitstream_writer_t* out_writer);

// Releases word storage. Safe on a zero-initialized writer.
void loom_air_bitstream_deinitialize(loom_air_bitstream_writer_t* writer);

// Writes the 'BC' 0xC0DE stream magic.
iree_status_t loom_air_bitstream_write_magic(
    loom_air_bitstream_writer_t* writer);

// Opens block |block_id| using |abbreviation_width|-bit abbreviation IDs.
iree_status_t loom_air_bitstream_enter_block(
    loom_air_bitstream_writer_t* writer, uint32_t block_id,
    uint32_t abbreviation_width);

// Closes the innermost block and patches its length.
iree_status_t loom_air_bitstream_exit_block(
    loom_air_bitstream_writer_t* writer);

// Writes one unabbreviated record.
iree_status_t loom_air_bitstream_write_record(
    loom_air_bitstream_writer_t* writer, uint32_t code,
    const uint64_t* operands, iree_host_size_t operand_count);

// Writes one unabbreviated record whose operands are |prefix| followed by the
// unsigned characters of |string|.
iree_status_t loom_air_bitstream_write_string_record(
    loom_air_bitstream_writer_t* writer, uint32_t code, const uint64_t* prefix,
    iree_host_size_t prefix_count, iree_string_view_t string);

// Defines a local blob abbreviation and writes one record using it. At most one
// blob record may be written per block.
iree_status_t loom_air_bitstream_write_blob_record(
    loom_air_bitstream_writer_t* writer, uint32_t code,
    iree_const_byte_span_t blob);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // LOOM_TARGET_EMIT_AIR_BITSTREAM_WRITER_H_

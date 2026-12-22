// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loom/target/emit/air/bitstream_writer.h"

enum {
  // Abbreviation IDs reserved by the bitstream container.
  LOOM_AIR_ABBREVIATION_END_BLOCK = 0,
  LOOM_AIR_ABBREVIATION_ENTER_SUBBLOCK = 1,
  LOOM_AIR_ABBREVIATION_DEFINE = 2,
  LOOM_AIR_ABBREVIATION_UNABBREVIATED_RECORD = 3,
  LOOM_AIR_ABBREVIATION_FIRST_APPLICATION = 4,
  // Abbreviation operand encoding for a trailing blob.
  LOOM_AIR_ABBREVIATION_ENCODING_BLOB = 5,
  // Abbreviation ID width outside any block.
  LOOM_AIR_TOP_LEVEL_ABBREVIATION_WIDTH = 2,
  // A 64-bit VBR6 value spans at most ceil(64 / 5) six-bit chunks.
  LOOM_AIR_MAX_VBR6_BITS = 78,
};

void loom_air_bitstream_initialize(iree_allocator_t allocator,
                                   loom_air_bitstream_writer_t* out_writer) {
  *out_writer = (loom_air_bitstream_writer_t){
      .allocator = allocator,
      .abbreviation_width = LOOM_AIR_TOP_LEVEL_ABBREVIATION_WIDTH,
  };
}

void loom_air_bitstream_deinitialize(loom_air_bitstream_writer_t* writer) {
  iree_allocator_free(writer->allocator, writer->words);
  *writer = (loom_air_bitstream_writer_t){0};
}

// Reserves room for |bit_count| more bits so subsequent emission is infallible.
static iree_status_t loom_air_bitstream_reserve_bits(
    loom_air_bitstream_writer_t* writer, iree_host_size_t bit_count) {
  const iree_host_size_t required =
      writer->word_count + (writer->pending_bit_count + bit_count + 31) / 32 +
      1;
  if (required <= writer->word_capacity) {
    return iree_ok_status();
  }
  const iree_host_size_t capacity =
      iree_max(iree_max(required, writer->word_capacity * 2), 256);
  IREE_RETURN_IF_ERROR(iree_allocator_realloc_array(writer->allocator, capacity,
                                                    sizeof(*writer->words),
                                                    (void**)&writer->words));
  writer->word_capacity = capacity;
  return iree_ok_status();
}

static void loom_air_bitstream_append_word(loom_air_bitstream_writer_t* writer,
                                           uint32_t word) {
  iree_unaligned_store_le_u32(&writer->words[writer->word_count++], word);
}

static void loom_air_bitstream_emit_fixed(loom_air_bitstream_writer_t* writer,
                                          uint32_t value, uint32_t bit_count) {
  writer->pending_bits |= (uint64_t)value << writer->pending_bit_count;
  writer->pending_bit_count += bit_count;
  if (writer->pending_bit_count >= 32) {
    loom_air_bitstream_append_word(writer, (uint32_t)writer->pending_bits);
    writer->pending_bits >>= 32;
    writer->pending_bit_count -= 32;
  }
}

static void loom_air_bitstream_emit_vbr(loom_air_bitstream_writer_t* writer,
                                        uint64_t value, uint32_t bit_count) {
  const uint32_t continuation = 1u << (bit_count - 1);
  while (value >= continuation) {
    loom_air_bitstream_emit_fixed(
        writer, (uint32_t)(value & (continuation - 1)) | continuation,
        bit_count);
    value >>= bit_count - 1;
  }
  loom_air_bitstream_emit_fixed(writer, (uint32_t)value, bit_count);
}

static void loom_air_bitstream_align32(loom_air_bitstream_writer_t* writer) {
  if (writer->pending_bit_count != 0) {
    loom_air_bitstream_append_word(writer, (uint32_t)writer->pending_bits);
    writer->pending_bits = 0;
    writer->pending_bit_count = 0;
  }
}

iree_status_t loom_air_bitstream_write_magic(
    loom_air_bitstream_writer_t* writer) {
  IREE_RETURN_IF_ERROR(loom_air_bitstream_reserve_bits(writer, 32));
  loom_air_bitstream_emit_fixed(writer, 0xDEC04342u, 32);
  return iree_ok_status();
}

iree_status_t loom_air_bitstream_enter_block(
    loom_air_bitstream_writer_t* writer, uint32_t block_id,
    uint32_t abbreviation_width) {
  IREE_ASSERT_LT(writer->block_depth, LOOM_AIR_BITSTREAM_MAX_BLOCK_DEPTH);
  IREE_RETURN_IF_ERROR(loom_air_bitstream_reserve_bits(writer, 128));
  loom_air_bitstream_emit_fixed(writer, LOOM_AIR_ABBREVIATION_ENTER_SUBBLOCK,
                                writer->abbreviation_width);
  loom_air_bitstream_emit_vbr(writer, block_id, 8);
  loom_air_bitstream_emit_vbr(writer, abbreviation_width, 4);
  loom_air_bitstream_align32(writer);
  writer->blocks[writer->block_depth++] = (loom_air_bitstream_block_t){
      .outer_abbreviation_width = writer->abbreviation_width,
      .length_word_index = writer->word_count,
  };
  loom_air_bitstream_append_word(writer, 0);
  writer->abbreviation_width = abbreviation_width;
  return iree_ok_status();
}

iree_status_t loom_air_bitstream_exit_block(
    loom_air_bitstream_writer_t* writer) {
  IREE_ASSERT_GT(writer->block_depth, 0u);
  IREE_RETURN_IF_ERROR(loom_air_bitstream_reserve_bits(writer, 64));
  loom_air_bitstream_emit_fixed(writer, LOOM_AIR_ABBREVIATION_END_BLOCK,
                                writer->abbreviation_width);
  loom_air_bitstream_align32(writer);
  const loom_air_bitstream_block_t block =
      writer->blocks[--writer->block_depth];
  iree_unaligned_store_le_u32(
      &writer->words[block.length_word_index],
      (uint32_t)(writer->word_count - block.length_word_index - 1));
  writer->abbreviation_width = block.outer_abbreviation_width;
  return iree_ok_status();
}

iree_status_t loom_air_bitstream_write_record(
    loom_air_bitstream_writer_t* writer, uint32_t code,
    const uint64_t* operands, iree_host_size_t operand_count) {
  IREE_RETURN_IF_ERROR(loom_air_bitstream_reserve_bits(
      writer, (operand_count + 3) * LOOM_AIR_MAX_VBR6_BITS));
  loom_air_bitstream_emit_fixed(writer,
                                LOOM_AIR_ABBREVIATION_UNABBREVIATED_RECORD,
                                writer->abbreviation_width);
  loom_air_bitstream_emit_vbr(writer, code, 6);
  loom_air_bitstream_emit_vbr(writer, operand_count, 6);
  for (iree_host_size_t i = 0; i < operand_count; ++i) {
    loom_air_bitstream_emit_vbr(writer, operands[i], 6);
  }
  return iree_ok_status();
}

iree_status_t loom_air_bitstream_write_string_record(
    loom_air_bitstream_writer_t* writer, uint32_t code, const uint64_t* prefix,
    iree_host_size_t prefix_count, iree_string_view_t string) {
  IREE_RETURN_IF_ERROR(loom_air_bitstream_reserve_bits(
      writer, (prefix_count + string.size + 3) * LOOM_AIR_MAX_VBR6_BITS));
  loom_air_bitstream_emit_fixed(writer,
                                LOOM_AIR_ABBREVIATION_UNABBREVIATED_RECORD,
                                writer->abbreviation_width);
  loom_air_bitstream_emit_vbr(writer, code, 6);
  loom_air_bitstream_emit_vbr(writer, prefix_count + string.size, 6);
  for (iree_host_size_t i = 0; i < prefix_count; ++i) {
    loom_air_bitstream_emit_vbr(writer, prefix[i], 6);
  }
  for (iree_host_size_t i = 0; i < string.size; ++i) {
    loom_air_bitstream_emit_vbr(writer, (uint8_t)string.data[i], 6);
  }
  return iree_ok_status();
}

iree_status_t loom_air_bitstream_write_blob_record(
    loom_air_bitstream_writer_t* writer, uint32_t code,
    iree_const_byte_span_t blob) {
  IREE_RETURN_IF_ERROR(
      loom_air_bitstream_reserve_bits(writer, 512 + blob.data_length * 8));
  // Define abbreviation: one literal record code followed by one blob.
  loom_air_bitstream_emit_fixed(writer, LOOM_AIR_ABBREVIATION_DEFINE,
                                writer->abbreviation_width);
  loom_air_bitstream_emit_vbr(writer, 2, 5);
  loom_air_bitstream_emit_fixed(writer, 1, 1);
  loom_air_bitstream_emit_vbr(writer, code, 8);
  loom_air_bitstream_emit_fixed(writer, 0, 1);
  loom_air_bitstream_emit_fixed(writer, LOOM_AIR_ABBREVIATION_ENCODING_BLOB, 3);

  loom_air_bitstream_emit_fixed(writer, LOOM_AIR_ABBREVIATION_FIRST_APPLICATION,
                                writer->abbreviation_width);
  loom_air_bitstream_emit_vbr(writer, blob.data_length, 6);
  loom_air_bitstream_align32(writer);
  for (iree_host_size_t i = 0; i < blob.data_length; ++i) {
    loom_air_bitstream_emit_fixed(writer, blob.data[i], 8);
  }
  loom_air_bitstream_align32(writer);
  return iree_ok_status();
}

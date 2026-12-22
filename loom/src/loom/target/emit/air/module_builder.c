// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loom/target/emit/air/module_builder.h"

#include <string.h>

#include "iree/base/internal/math.h"
#include "loom/target/emit/air/bitstream_writer.h"

//===----------------------------------------------------------------------===//
// LLVM bitcode vocabulary
//===----------------------------------------------------------------------===//

enum {
  LOOM_AIR_BLOCK_ID_MODULE = 8,
  LOOM_AIR_BLOCK_ID_PARAMATTR = 9,
  LOOM_AIR_BLOCK_ID_PARAMATTR_GROUP = 10,
  LOOM_AIR_BLOCK_ID_CONSTANTS = 11,
  LOOM_AIR_BLOCK_ID_FUNCTION = 12,
  LOOM_AIR_BLOCK_ID_IDENTIFICATION = 13,
  LOOM_AIR_BLOCK_ID_METADATA = 15,
  LOOM_AIR_BLOCK_ID_TYPE = 17,
  LOOM_AIR_BLOCK_ID_STRTAB = 23,
};

enum {
  LOOM_AIR_MODULE_CODE_VERSION = 1,
  LOOM_AIR_MODULE_CODE_TRIPLE = 2,
  LOOM_AIR_MODULE_CODE_DATALAYOUT = 3,
  LOOM_AIR_MODULE_CODE_GLOBALVAR = 7,
  LOOM_AIR_MODULE_CODE_FUNCTION = 8,

  LOOM_AIR_IDENTIFICATION_CODE_STRING = 1,
  LOOM_AIR_IDENTIFICATION_CODE_EPOCH = 2,

  LOOM_AIR_STRTAB_CODE_BLOB = 1,

  LOOM_AIR_PARAMATTR_CODE_ENTRY = 2,
  LOOM_AIR_PARAMATTR_GROUP_CODE_ENTRY = 3,

  LOOM_AIR_TYPE_CODE_NUMENTRY = 1,
  LOOM_AIR_TYPE_CODE_VOID = 2,
  LOOM_AIR_TYPE_CODE_FLOAT = 3,
  LOOM_AIR_TYPE_CODE_INTEGER = 7,
  LOOM_AIR_TYPE_CODE_POINTER = 8,
  LOOM_AIR_TYPE_CODE_HALF = 10,
  LOOM_AIR_TYPE_CODE_ARRAY = 11,
  LOOM_AIR_TYPE_CODE_VECTOR = 12,
  LOOM_AIR_TYPE_CODE_METADATA = 16,
  LOOM_AIR_TYPE_CODE_FUNCTION = 21,

  LOOM_AIR_CONSTANT_CODE_SETTYPE = 1,
  LOOM_AIR_CONSTANT_CODE_NULL = 2,
  LOOM_AIR_CONSTANT_CODE_UNDEF = 3,
  LOOM_AIR_CONSTANT_CODE_INTEGER = 4,
  LOOM_AIR_CONSTANT_CODE_FLOAT = 6,

  LOOM_AIR_METADATA_CODE_STRING = 1,
  LOOM_AIR_METADATA_CODE_VALUE = 2,
  LOOM_AIR_METADATA_CODE_NODE = 3,
  LOOM_AIR_METADATA_CODE_NAME = 4,
  LOOM_AIR_METADATA_CODE_NAMED_NODE = 10,

  LOOM_AIR_FUNCTION_CODE_DECLAREBLOCKS = 1,
  LOOM_AIR_FUNCTION_CODE_BINOP = 2,
  LOOM_AIR_FUNCTION_CODE_CAST = 3,
  LOOM_AIR_FUNCTION_CODE_EXTRACTELT = 6,
  LOOM_AIR_FUNCTION_CODE_RET = 10,
  LOOM_AIR_FUNCTION_CODE_BR = 11,
  LOOM_AIR_FUNCTION_CODE_UNREACHABLE = 15,
  LOOM_AIR_FUNCTION_CODE_PHI = 16,
  LOOM_AIR_FUNCTION_CODE_ALLOCA = 19,
  LOOM_AIR_FUNCTION_CODE_LOAD = 20,
  LOOM_AIR_FUNCTION_CODE_CMP2 = 28,
  LOOM_AIR_FUNCTION_CODE_VSELECT = 29,
  LOOM_AIR_FUNCTION_CODE_CALL = 34,
  LOOM_AIR_FUNCTION_CODE_GEP = 43,
  LOOM_AIR_FUNCTION_CODE_STORE = 44,
  LOOM_AIR_FUNCTION_CODE_UNOP = 56,
};

enum {
  LOOM_AIR_LINKAGE_EXTERNAL = 0,
  LOOM_AIR_LINKAGE_INTERNAL = 3,
  LOOM_AIR_UNNAMED_ADDR_GLOBAL = 1,
  LOOM_AIR_PREEMPTION_DSO_LOCAL = 1,
};

enum {
  LOOM_AIR_ATTRIBUTE_NO_UNWIND = 18,
  LOOM_AIR_ATTRIBUTE_READ_NONE = 20,
  LOOM_AIR_ATTRIBUTE_CONVERGENT = 43,
  LOOM_AIR_ATTRIBUTE_WILL_RETURN = 61,
  // Attribute payload kinds.
  LOOM_AIR_ATTRIBUTE_FORM_ENUM = 0,
  LOOM_AIR_ATTRIBUTE_FORM_KEY_VALUE = 4,
};
#define LOOM_AIR_ATTRIBUTE_INDEX_FUNCTION 0xFFFFFFFFull

// Attribute lists shared by every function, one-based as records name them.
// Lists following the shared ones belong to kernels in definition order.
enum {
  LOOM_AIR_ATTRIBUTE_LIST_PURE = 1,
  LOOM_AIR_ATTRIBUTE_LIST_MEMORY = 2,
  LOOM_AIR_ATTRIBUTE_LIST_CONVERGENT = 3,
  LOOM_AIR_ATTRIBUTE_LIST_FIRST_KERNEL = 4,
};

#define LOOM_AIR_CALL_FLAG_EXPLICIT_TYPE (1ull << 15)
#define LOOM_AIR_CALL_FLAG_FASTMATH (1ull << 17)
#define LOOM_AIR_ALLOCA_FLAG_EXPLICIT_TYPE (1ull << 6)

static const char kDataLayout[] =
    "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-"
    "f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-"
    "v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-"
    "n8:16:32";
static const char kTriple[] = "air64-apple-macosx26.0.0";

//===----------------------------------------------------------------------===//
// Retained module contents
//===----------------------------------------------------------------------===//

struct loom_air_type_entry_t {
  // LLVM type record code.
  uint32_t code;
  // Bit width, element count, or pointee, by type code.
  uint64_t operand0;
  // Element type or address space, by type code.
  uint64_t operand1;
  // Function parameter types.
  const loom_air_type_t* parameters;
  // Number of function parameters.
  iree_host_size_t parameter_count;
};

struct loom_air_constant_entry_t {
  // Constant type.
  loom_air_type_t type;
  // LLVM constant record code.
  uint32_t code;
  // Sign-extended integer value or floating-point bits.
  uint64_t bits;
  // Next constant index + 1 in the same hash bucket.
  uint32_t next;
};

typedef enum loom_air_global_kind_e {
  LOOM_AIR_GLOBAL_KIND_VARIABLE = 0,
  LOOM_AIR_GLOBAL_KIND_DECLARATION = 1,
  LOOM_AIR_GLOBAL_KIND_FUNCTION = 2,
  LOOM_AIR_GLOBAL_KIND_KERNEL = 3,
} loom_air_global_kind_t;

struct loom_air_global_entry_t {
  // Selects the active fields.
  loom_air_global_kind_t kind;
  // Linkage name.
  iree_string_view_t name;
  // Value type of a variable or function type of a function.
  loom_air_type_t type;
  // Variable alignment.
  uint32_t alignment;
  // Undefined initializer of a variable.
  loom_air_value_t initializer;
  // Attribute list applied to a declaration and its calls.
  uint32_t attribute_list;
  // Kernel options.
  loom_air_kernel_options_t kernel;
  // Pointer-to-function type of a kernel, named by its metadata.
  loom_air_type_t function_pointer_type;
  // Completed function body.
  const uint64_t* operands;
  iree_host_size_t operand_count;
  uint32_t value_count;
  uint32_t parameter_count;
  const uint32_t* block_positions;
  uint32_t block_count;
};

typedef struct loom_air_kernel_builtin_info_t {
  // Metal kernel argument metadata name.
  iree_string_view_t metadata_name;
  // Source type name read by Metal's reflection. Omitting it crashes Metal.
  iree_string_view_t type_name;
  // True for a 3 x i32 value and false for a scalar i32.
  bool is_vector;
} loom_air_kernel_builtin_info_t;

static const loom_air_kernel_builtin_info_t
    kKernelBuiltins[LOOM_AIR_KERNEL_BUILTIN_COUNT_] = {
        [LOOM_AIR_KERNEL_BUILTIN_THREADGROUP_POSITION] =
            {IREE_SVL("air.threadgroup_position_in_grid"), IREE_SVL("uint3"),
             true},
        [LOOM_AIR_KERNEL_BUILTIN_THREAD_POSITION_IN_THREADGROUP] =
            {IREE_SVL("air.thread_position_in_threadgroup"), IREE_SVL("uint3"),
             true},
        [LOOM_AIR_KERNEL_BUILTIN_THREAD_POSITION_IN_GRID] =
            {IREE_SVL("air.thread_position_in_grid"), IREE_SVL("uint3"), true},
        [LOOM_AIR_KERNEL_BUILTIN_THREADGROUP_COUNT] =
            {IREE_SVL("air.threadgroups_per_grid"), IREE_SVL("uint3"), true},
        [LOOM_AIR_KERNEL_BUILTIN_SIMDGROUP_LANE] =
            {IREE_SVL("air.thread_index_in_simdgroup"), IREE_SVL("uint"),
             false},
        [LOOM_AIR_KERNEL_BUILTIN_SIMDGROUP_SIZE] =
            {IREE_SVL("air.threads_per_simdgroup"), IREE_SVL("uint"), false},
        [LOOM_AIR_KERNEL_BUILTIN_SIMDGROUP_INDEX] =
            {IREE_SVL("air.simdgroup_index_in_threadgroup"), IREE_SVL("uint"),
             false},
        [LOOM_AIR_KERNEL_BUILTIN_SIMDGROUP_COUNT] =
            {IREE_SVL("air.simdgroups_per_threadgroup"), IREE_SVL("uint"),
             false},
};

//===----------------------------------------------------------------------===//
// Value handles and instruction operands
//===----------------------------------------------------------------------===//

enum {
  LOOM_AIR_VALUE_INDEX_BITS = 30,
  LOOM_AIR_VALUE_KIND_GLOBAL = 1,
  LOOM_AIR_VALUE_KIND_CONSTANT = 2,
  LOOM_AIR_VALUE_KIND_LOCAL = 3,
};

static loom_air_value_t loom_air_value_make(uint32_t kind, uint32_t index) {
  return (kind << LOOM_AIR_VALUE_INDEX_BITS) | index;
}
static uint32_t loom_air_value_kind(loom_air_value_t value) {
  return value >> LOOM_AIR_VALUE_INDEX_BITS;
}
static uint32_t loom_air_value_index(loom_air_value_t value) {
  return value & ((1u << LOOM_AIR_VALUE_INDEX_BITS) - 1);
}

// Retained instruction operands carry how serialization resolves them in their
// high bits. All other operands are literals below 2^61.
#define LOOM_AIR_OPERAND_TAG_SHIFT 61
enum {
  LOOM_AIR_OPERAND_TAG_LITERAL = 0,
  // Unsigned distance from the current instruction to a value.
  LOOM_AIR_OPERAND_TAG_VALUE = 1,
  // Signed distance from the current instruction to a value.
  LOOM_AIR_OPERAND_TAG_PHI_VALUE = 2,
  // Absolute value number.
  LOOM_AIR_OPERAND_TAG_ABSOLUTE_VALUE = 3,
  // Block layout position.
  LOOM_AIR_OPERAND_TAG_BLOCK = 4,
};

static uint64_t loom_air_operand(uint32_t tag, uint32_t payload) {
  return ((uint64_t)tag << LOOM_AIR_OPERAND_TAG_SHIFT) | payload;
}
static uint64_t loom_air_value_operand(loom_air_value_t value) {
  IREE_ASSERT_NE(value, 0u);
  return loom_air_operand(LOOM_AIR_OPERAND_TAG_VALUE, value);
}

static uint64_t loom_air_encode_signed(int64_t value) {
  return value >= 0 ? (uint64_t)value << 1
                    : ((0ull - (uint64_t)value) << 1) | 1ull;
}

static uint64_t loom_air_encode_alignment(uint32_t alignment) {
  IREE_ASSERT(alignment != 0 && (alignment & (alignment - 1)) == 0);
  return (uint64_t)iree_math_count_trailing_zeros_u32(alignment) + 1;
}

void loom_air_module_builder_initialize(
    iree_arena_allocator_t* arena, loom_air_module_builder_t* out_builder) {
  *out_builder = (loom_air_module_builder_t){.arena = arena};
}

//===----------------------------------------------------------------------===//
// Types
//===----------------------------------------------------------------------===//

static iree_status_t loom_air_type_intern(loom_air_module_builder_t* builder,
                                          const loom_air_type_entry_t* entry,
                                          loom_air_type_t* out_type) {
  for (iree_host_size_t i = 0; i < builder->type_count; ++i) {
    const loom_air_type_entry_t* existing = &builder->types[i];
    if (existing->code == entry->code &&
        existing->operand0 == entry->operand0 &&
        existing->operand1 == entry->operand1 &&
        existing->parameter_count == entry->parameter_count &&
        (entry->parameter_count == 0 ||
         memcmp(existing->parameters, entry->parameters,
                entry->parameter_count * sizeof(*entry->parameters)) == 0)) {
      *out_type = (loom_air_type_t)i;
      return iree_ok_status();
    }
  }
  loom_air_type_t* parameters = NULL;
  if (entry->parameter_count != 0) {
    IREE_RETURN_IF_ERROR(
        iree_arena_allocate_array(builder->arena, entry->parameter_count,
                                  sizeof(*parameters), (void**)&parameters));
    memcpy(parameters, entry->parameters,
           entry->parameter_count * sizeof(*parameters));
  }
  IREE_RETURN_IF_ERROR(
      iree_arena_grow_array(builder->arena, builder->type_count,
                            builder->type_count + 1, sizeof(*builder->types),
                            &builder->type_capacity, (void**)&builder->types));
  builder->types[builder->type_count] = *entry;
  builder->types[builder->type_count].parameters = parameters;
  *out_type = (loom_air_type_t)builder->type_count++;
  return iree_ok_status();
}

iree_status_t loom_air_type_void(loom_air_module_builder_t* builder,
                                 loom_air_type_t* out_type) {
  return loom_air_type_intern(
      builder, &(loom_air_type_entry_t){.code = LOOM_AIR_TYPE_CODE_VOID},
      out_type);
}

iree_status_t loom_air_type_integer(loom_air_module_builder_t* builder,
                                    uint32_t bit_width,
                                    loom_air_type_t* out_type) {
  IREE_ASSERT(bit_width == 1 || bit_width == 8 || bit_width == 16 ||
              bit_width == 32 || bit_width == 64);
  return loom_air_type_intern(
      builder,
      &(loom_air_type_entry_t){.code = LOOM_AIR_TYPE_CODE_INTEGER,
                               .operand0 = bit_width},
      out_type);
}

iree_status_t loom_air_type_f16(loom_air_module_builder_t* builder,
                                loom_air_type_t* out_type) {
  return loom_air_type_intern(
      builder, &(loom_air_type_entry_t){.code = LOOM_AIR_TYPE_CODE_HALF},
      out_type);
}

iree_status_t loom_air_type_f32(loom_air_module_builder_t* builder,
                                loom_air_type_t* out_type) {
  return loom_air_type_intern(
      builder, &(loom_air_type_entry_t){.code = LOOM_AIR_TYPE_CODE_FLOAT},
      out_type);
}

iree_status_t loom_air_type_vector(loom_air_module_builder_t* builder,
                                   uint32_t count, loom_air_type_t element,
                                   loom_air_type_t* out_type) {
  return loom_air_type_intern(
      builder,
      &(loom_air_type_entry_t){.code = LOOM_AIR_TYPE_CODE_VECTOR,
                               .operand0 = count,
                               .operand1 = element},
      out_type);
}

iree_status_t loom_air_type_array(loom_air_module_builder_t* builder,
                                  uint64_t count, loom_air_type_t element,
                                  loom_air_type_t* out_type) {
  return loom_air_type_intern(
      builder,
      &(loom_air_type_entry_t){.code = LOOM_AIR_TYPE_CODE_ARRAY,
                               .operand0 = count,
                               .operand1 = element},
      out_type);
}

iree_status_t loom_air_type_pointer(loom_air_module_builder_t* builder,
                                    loom_air_type_t pointee,
                                    loom_air_address_space_t address_space,
                                    loom_air_type_t* out_type) {
  return loom_air_type_intern(
      builder,
      &(loom_air_type_entry_t){.code = LOOM_AIR_TYPE_CODE_POINTER,
                               .operand0 = pointee,
                               .operand1 = address_space},
      out_type);
}

iree_status_t loom_air_type_function(loom_air_module_builder_t* builder,
                                     loom_air_type_t result,
                                     const loom_air_type_t* parameters,
                                     iree_host_size_t parameter_count,
                                     loom_air_type_t* out_type) {
  return loom_air_type_intern(
      builder,
      &(loom_air_type_entry_t){.code = LOOM_AIR_TYPE_CODE_FUNCTION,
                               .operand0 = result,
                               .parameters = parameters,
                               .parameter_count = parameter_count},
      out_type);
}

//===----------------------------------------------------------------------===//
// Constants and globals
//===----------------------------------------------------------------------===//

static iree_status_t loom_air_constant_intern(
    loom_air_module_builder_t* builder, loom_air_type_t type, uint32_t code,
    uint64_t bits, loom_air_value_t* out_value) {
  uint64_t hash = (bits ^ ((uint64_t)type << 7) ^ code) * 0x9E3779B97F4A7C15ull;
  uint32_t* bucket =
      &builder->constant_buckets[(hash >> 32) % LOOM_AIR_CONSTANT_BUCKET_COUNT];
  for (uint32_t i = *bucket; i != 0; i = builder->constants[i - 1].next) {
    const loom_air_constant_entry_t* existing = &builder->constants[i - 1];
    if (existing->type == type && existing->code == code &&
        existing->bits == bits) {
      *out_value = loom_air_value_make(LOOM_AIR_VALUE_KIND_CONSTANT, i - 1);
      return iree_ok_status();
    }
  }
  IREE_RETURN_IF_ERROR(iree_arena_grow_array(
      builder->arena, builder->constant_count, builder->constant_count + 1,
      sizeof(*builder->constants), &builder->constant_capacity,
      (void**)&builder->constants));
  const uint32_t index = (uint32_t)builder->constant_count++;
  builder->constants[index] = (loom_air_constant_entry_t){
      .type = type,
      .code = code,
      .bits = bits,
      .next = *bucket,
  };
  *bucket = index + 1;
  *out_value = loom_air_value_make(LOOM_AIR_VALUE_KIND_CONSTANT, index);
  return iree_ok_status();
}

iree_status_t loom_air_constant_integer(loom_air_module_builder_t* builder,
                                        loom_air_type_t type, int64_t value,
                                        loom_air_value_t* out_value) {
  IREE_ASSERT_EQ(builder->types[type].code, LOOM_AIR_TYPE_CODE_INTEGER);
  const uint32_t shift = 64 - (uint32_t)builder->types[type].operand0;
  const int64_t extended = (int64_t)((uint64_t)value << shift) >> shift;
  return loom_air_constant_intern(builder, type, LOOM_AIR_CONSTANT_CODE_INTEGER,
                                  (uint64_t)extended, out_value);
}

iree_status_t loom_air_constant_float(loom_air_module_builder_t* builder,
                                      loom_air_type_t type, uint32_t bits,
                                      loom_air_value_t* out_value) {
  IREE_ASSERT(builder->types[type].code == LOOM_AIR_TYPE_CODE_HALF ||
              builder->types[type].code == LOOM_AIR_TYPE_CODE_FLOAT);
  return loom_air_constant_intern(builder, type, LOOM_AIR_CONSTANT_CODE_FLOAT,
                                  bits, out_value);
}

static iree_status_t loom_air_global_append(
    loom_air_module_builder_t* builder, const loom_air_global_entry_t* entry,
    uint32_t* out_index) {
  char* name = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate(
      builder->arena, iree_max(entry->name.size, 1), (void**)&name));
  memcpy(name, entry->name.data, entry->name.size);
  IREE_RETURN_IF_ERROR(iree_arena_grow_array(
      builder->arena, builder->global_count, builder->global_count + 1,
      sizeof(*builder->globals), &builder->global_capacity,
      (void**)&builder->globals));
  const uint32_t index = (uint32_t)builder->global_count++;
  builder->globals[index] = *entry;
  builder->globals[index].name = iree_make_string_view(name, entry->name.size);
  *out_index = index;
  return iree_ok_status();
}

iree_status_t loom_air_global_threadgroup_bytes(
    loom_air_module_builder_t* builder, iree_string_view_t name,
    uint64_t byte_length, uint32_t alignment, loom_air_value_t* out_value) {
  loom_air_type_t i8_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_integer(builder, 8, &i8_type));
  loom_air_type_t array_type = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_type_array(builder, byte_length, i8_type, &array_type));
  loom_air_value_t undefined = 0;
  IREE_RETURN_IF_ERROR(loom_air_constant_intern(
      builder, array_type, LOOM_AIR_CONSTANT_CODE_UNDEF, 0, &undefined));
  uint32_t index = 0;
  IREE_RETURN_IF_ERROR(loom_air_global_append(
      builder,
      &(loom_air_global_entry_t){.kind = LOOM_AIR_GLOBAL_KIND_VARIABLE,
                                 .name = name,
                                 .type = array_type,
                                 .alignment = alignment,
                                 .initializer = undefined},
      &index));
  *out_value = loom_air_value_make(LOOM_AIR_VALUE_KIND_GLOBAL, index);
  return iree_ok_status();
}

iree_status_t loom_air_declare_function(loom_air_module_builder_t* builder,
                                        iree_string_view_t name,
                                        loom_air_type_t function_type,
                                        loom_air_function_effects_t effects,
                                        loom_air_value_t* out_value) {
  for (iree_host_size_t i = 0; i < builder->global_count; ++i) {
    const loom_air_global_entry_t* existing = &builder->globals[i];
    if (existing->kind == LOOM_AIR_GLOBAL_KIND_DECLARATION &&
        iree_string_view_equal(existing->name, name)) {
      IREE_ASSERT_EQ(existing->type, function_type);
      *out_value = loom_air_value_make(LOOM_AIR_VALUE_KIND_GLOBAL, (uint32_t)i);
      return iree_ok_status();
    }
  }
  uint32_t attribute_list = LOOM_AIR_ATTRIBUTE_LIST_PURE;
  if (effects == LOOM_AIR_FUNCTION_EFFECTS_MEMORY) {
    attribute_list = LOOM_AIR_ATTRIBUTE_LIST_MEMORY;
  } else if (effects == LOOM_AIR_FUNCTION_EFFECTS_CONVERGENT) {
    attribute_list = LOOM_AIR_ATTRIBUTE_LIST_CONVERGENT;
  }
  uint32_t index = 0;
  IREE_RETURN_IF_ERROR(loom_air_global_append(
      builder,
      &(loom_air_global_entry_t){.kind = LOOM_AIR_GLOBAL_KIND_DECLARATION,
                                 .name = name,
                                 .type = function_type,
                                 .attribute_list = attribute_list},
      &index));
  *out_value = loom_air_value_make(LOOM_AIR_VALUE_KIND_GLOBAL, index);
  return iree_ok_status();
}

//===----------------------------------------------------------------------===//
// Functions
//===----------------------------------------------------------------------===//

static iree_status_t loom_air_function_initialize(
    loom_air_module_builder_t* builder, uint32_t global_index,
    uint32_t parameter_count, loom_air_function_builder_t* out_function) {
  *out_function = (loom_air_function_builder_t){
      .module = builder,
      .global_index = global_index,
      .value_count = parameter_count,
      .first_parameter = loom_air_value_make(LOOM_AIR_VALUE_KIND_LOCAL, 0),
  };
  builder->globals[global_index].parameter_count = parameter_count;
  loom_air_block_t entry_block = 0;
  IREE_RETURN_IF_ERROR(loom_air_block_create(out_function, &entry_block));
  loom_air_block_place(out_function, entry_block);
  return iree_ok_status();
}

iree_status_t loom_air_kernel_begin(loom_air_module_builder_t* builder,
                                    const loom_air_kernel_options_t* options,
                                    loom_air_function_builder_t* out_function) {
  loom_air_type_t void_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_void(builder, &void_type));
  loom_air_type_t i32_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_integer(builder, 32, &i32_type));
  loom_air_type_t i64_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_integer(builder, 64, &i64_type));
  loom_air_type_t vector_type = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_type_vector(builder, 3, i32_type, &vector_type));

  loom_air_type_t parameters[1 + LOOM_AIR_KERNEL_BUILTIN_COUNT_] = {0};
  uint32_t parameter_count = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_pointer(builder, i64_type,
                                             LOOM_AIR_ADDRESS_SPACE_CONSTANT,
                                             &parameters[parameter_count++]));
  for (uint32_t i = 0; i < LOOM_AIR_KERNEL_BUILTIN_COUNT_; ++i) {
    if (options->builtin_mask & (1u << i)) {
      parameters[parameter_count++] =
          kKernelBuiltins[i].is_vector ? vector_type : i32_type;
    }
  }
  loom_air_type_t function_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_function(builder, void_type, parameters,
                                              parameter_count, &function_type));
  loom_air_type_t function_pointer_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_pointer(builder, function_type,
                                             LOOM_AIR_ADDRESS_SPACE_PRIVATE,
                                             &function_pointer_type));
  uint32_t global_index = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_global_append(builder,
                             &(loom_air_global_entry_t){
                                 .kind = LOOM_AIR_GLOBAL_KIND_KERNEL,
                                 .name = options->name,
                                 .type = function_type,
                                 .kernel = *options,
                                 .function_pointer_type = function_pointer_type,
                             },
                             &global_index));
  IREE_RETURN_IF_ERROR(loom_air_function_initialize(
      builder, global_index, parameter_count, out_function));
  uint32_t ordinal = 1;
  for (uint32_t i = 0; i < LOOM_AIR_KERNEL_BUILTIN_COUNT_; ++i) {
    if (options->builtin_mask & (1u << i)) {
      out_function->builtins[i] =
          loom_air_function_parameter(out_function, ordinal++);
    }
  }
  return iree_ok_status();
}

iree_status_t loom_air_function_begin(loom_air_module_builder_t* builder,
                                      iree_string_view_t name,
                                      loom_air_type_t function_type,
                                      loom_air_function_builder_t* out_function,
                                      loom_air_value_t* out_value) {
  uint32_t global_index = 0;
  IREE_RETURN_IF_ERROR(loom_air_global_append(
      builder,
      &(loom_air_global_entry_t){
          .kind = LOOM_AIR_GLOBAL_KIND_FUNCTION,
          .name = name,
          .type = function_type,
          .attribute_list = LOOM_AIR_ATTRIBUTE_LIST_CONVERGENT},
      &global_index));
  *out_value = loom_air_value_make(LOOM_AIR_VALUE_KIND_GLOBAL, global_index);
  return loom_air_function_initialize(
      builder, global_index,
      (uint32_t)builder->types[function_type].parameter_count, out_function);
}

void loom_air_function_end(loom_air_function_builder_t* function) {
  IREE_ASSERT_EQ(function->placed_block_count, function->block_count);
  IREE_ASSERT(function->block_terminated);
  loom_air_global_entry_t* entry =
      &function->module->globals[function->global_index];
  entry->operands = function->operands;
  entry->operand_count = function->operand_count;
  entry->value_count = function->value_count;
  entry->block_positions = function->block_positions;
  entry->block_count = function->placed_block_count;
}

iree_status_t loom_air_block_create(loom_air_function_builder_t* function,
                                    loom_air_block_t* out_block) {
  IREE_RETURN_IF_ERROR(iree_arena_grow_array(
      function->module->arena, function->block_count, function->block_count + 1,
      sizeof(*function->block_positions), &function->block_capacity,
      (void**)&function->block_positions));
  function->block_positions[function->block_count] = UINT32_MAX;
  *out_block = (loom_air_block_t)function->block_count++;
  return iree_ok_status();
}

void loom_air_block_place(loom_air_function_builder_t* function,
                          loom_air_block_t block) {
  IREE_ASSERT_EQ(function->block_positions[block], UINT32_MAX);
  IREE_ASSERT(function->placed_block_count == 0 || function->block_terminated,
              "a block must end before the next begins");
  function->block_terminated = false;
  function->block_positions[block] = function->placed_block_count++;
  function->current_block = block;
}

loom_air_value_t loom_air_value_reserve(loom_air_function_builder_t* function) {
  return loom_air_value_make(LOOM_AIR_VALUE_KIND_LOCAL,
                             function->value_count++);
}

// Appends one instruction as [code | count << 32, result slot + 1, operands].
static iree_status_t loom_air_append_instruction(
    loom_air_function_builder_t* function, uint32_t code,
    const uint64_t* prefix, iree_host_size_t prefix_count,
    iree_host_size_t suffix_count, loom_air_value_t* inout_value,
    uint64_t** out_suffix) {
  IREE_ASSERT(!function->block_terminated, "the block has already ended");
  function->block_terminated = code == LOOM_AIR_FUNCTION_CODE_BR ||
                               code == LOOM_AIR_FUNCTION_CODE_RET ||
                               code == LOOM_AIR_FUNCTION_CODE_UNREACHABLE;
  const iree_host_size_t operand_count = prefix_count + suffix_count;
  const iree_host_size_t new_count =
      function->operand_count + 2 + operand_count;
  IREE_RETURN_IF_ERROR(iree_arena_grow_array(
      function->module->arena, function->operand_count, new_count,
      sizeof(*function->operands), &function->operand_capacity,
      (void**)&function->operands));
  uint64_t* target = &function->operands[function->operand_count];
  function->operand_count = new_count;
  target[0] = code | ((uint64_t)operand_count << 32);
  target[1] = 0;
  if (inout_value != NULL) {
    if (*inout_value == 0) {
      *inout_value = loom_air_value_reserve(function);
    }
    target[1] = (uint64_t)loom_air_value_index(*inout_value) + 1;
  }
  if (prefix_count != 0) {
    memcpy(&target[2], prefix, prefix_count * sizeof(*prefix));
  }
  if (out_suffix != NULL) {
    *out_suffix = &target[2 + prefix_count];
  }
  return iree_ok_status();
}

static iree_status_t loom_air_append_fixed(
    loom_air_function_builder_t* function, uint32_t code,
    const uint64_t* operands, iree_host_size_t operand_count,
    loom_air_value_t* inout_value) {
  return loom_air_append_instruction(function, code, operands, operand_count,
                                     /*suffix_count=*/0, inout_value,
                                     /*out_suffix=*/NULL);
}

iree_status_t loom_air_build_binary(loom_air_function_builder_t* function,
                                    loom_air_binary_opcode_t opcode,
                                    loom_air_value_t lhs, loom_air_value_t rhs,
                                    uint32_t flags,
                                    loom_air_value_t* inout_value) {
  const uint64_t operands[] = {loom_air_value_operand(lhs),
                               loom_air_value_operand(rhs), opcode, flags};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_BINOP, operands,
                               flags != 0 ? 4 : 3, inout_value);
}

iree_status_t loom_air_build_fneg(loom_air_function_builder_t* function,
                                  loom_air_value_t operand,
                                  loom_air_fastmath_flags_t fastmath,
                                  loom_air_value_t* inout_value) {
  const uint64_t operands[] = {loom_air_value_operand(operand), 0, fastmath};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_UNOP, operands,
                               fastmath != 0 ? 3 : 2, inout_value);
}

iree_status_t loom_air_build_cast(loom_air_function_builder_t* function,
                                  loom_air_cast_opcode_t opcode,
                                  loom_air_value_t operand,
                                  loom_air_type_t result_type,
                                  loom_air_value_t* inout_value) {
  const uint64_t operands[] = {loom_air_value_operand(operand), result_type,
                               opcode};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_CAST, operands,
                               IREE_ARRAYSIZE(operands), inout_value);
}

iree_status_t loom_air_build_compare(loom_air_function_builder_t* function,
                                     loom_air_predicate_t predicate,
                                     loom_air_value_t lhs, loom_air_value_t rhs,
                                     loom_air_value_t* inout_value) {
  const uint64_t operands[] = {loom_air_value_operand(lhs),
                               loom_air_value_operand(rhs), predicate};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_CMP2, operands,
                               IREE_ARRAYSIZE(operands), inout_value);
}

iree_status_t loom_air_build_select(loom_air_function_builder_t* function,
                                    loom_air_value_t condition,
                                    loom_air_value_t true_value,
                                    loom_air_value_t false_value,
                                    loom_air_value_t* inout_value) {
  const uint64_t operands[] = {loom_air_value_operand(true_value),
                               loom_air_value_operand(false_value),
                               loom_air_value_operand(condition)};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_VSELECT,
                               operands, IREE_ARRAYSIZE(operands), inout_value);
}

iree_status_t loom_air_build_extract_element(
    loom_air_function_builder_t* function, loom_air_value_t vector,
    loom_air_value_t index, loom_air_value_t* inout_value) {
  const uint64_t operands[] = {loom_air_value_operand(vector),
                               loom_air_value_operand(index)};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_EXTRACTELT,
                               operands, IREE_ARRAYSIZE(operands), inout_value);
}

iree_status_t loom_air_build_gep(loom_air_function_builder_t* function,
                                 loom_air_type_t element_type,
                                 loom_air_value_t base,
                                 const loom_air_value_t* indices,
                                 iree_host_size_t index_count,
                                 loom_air_value_t* inout_value) {
  const uint64_t prefix[] = {/*inbounds=*/0, element_type,
                             loom_air_value_operand(base)};
  uint64_t* suffix = NULL;
  IREE_RETURN_IF_ERROR(loom_air_append_instruction(
      function, LOOM_AIR_FUNCTION_CODE_GEP, prefix, IREE_ARRAYSIZE(prefix),
      index_count, inout_value, &suffix));
  for (iree_host_size_t i = 0; i < index_count; ++i) {
    suffix[i] = loom_air_value_operand(indices[i]);
  }
  return iree_ok_status();
}

iree_status_t loom_air_build_load(loom_air_function_builder_t* function,
                                  loom_air_type_t type,
                                  loom_air_value_t pointer, uint32_t alignment,
                                  loom_air_value_t* inout_value) {
  const uint64_t operands[] = {loom_air_value_operand(pointer), type,
                               loom_air_encode_alignment(alignment),
                               /*volatile=*/0};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_LOAD, operands,
                               IREE_ARRAYSIZE(operands), inout_value);
}

iree_status_t loom_air_build_store(loom_air_function_builder_t* function,
                                   loom_air_value_t value,
                                   loom_air_value_t pointer,
                                   uint32_t alignment) {
  const uint64_t operands[] = {
      loom_air_value_operand(pointer), loom_air_value_operand(value),
      loom_air_encode_alignment(alignment), /*volatile=*/0};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_STORE, operands,
                               IREE_ARRAYSIZE(operands), NULL);
}

iree_status_t loom_air_build_slot_store(loom_air_function_builder_t* function,
                                        loom_air_value_t value,
                                        loom_air_value_t slot) {
  const uint64_t operands[] = {
      loom_air_value_operand(slot), loom_air_value_operand(value),
      loom_air_encode_alignment(sizeof(uint64_t)), /*volatile=*/1};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_STORE, operands,
                               IREE_ARRAYSIZE(operands), NULL);
}

iree_status_t loom_air_build_slot_load(loom_air_function_builder_t* function,
                                       loom_air_type_t i64_type,
                                       loom_air_value_t slot,
                                       loom_air_value_t* inout_value) {
  const uint64_t operands[] = {loom_air_value_operand(slot), i64_type,
                               loom_air_encode_alignment(sizeof(uint64_t)),
                               /*volatile=*/1};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_LOAD, operands,
                               IREE_ARRAYSIZE(operands), inout_value);
}

iree_status_t loom_air_build_alloca(loom_air_function_builder_t* function,
                                    loom_air_type_t type, uint32_t alignment,
                                    loom_air_value_t* inout_value) {
  loom_air_type_t i32_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_integer(function->module, 32, &i32_type));
  loom_air_value_t one = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_constant_integer(function->module, i32_type, 1, &one));
  const uint64_t operands[] = {
      type, i32_type,
      loom_air_operand(LOOM_AIR_OPERAND_TAG_ABSOLUTE_VALUE, one),
      loom_air_encode_alignment(alignment) |
          LOOM_AIR_ALLOCA_FLAG_EXPLICIT_TYPE};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_ALLOCA,
                               operands, IREE_ARRAYSIZE(operands), inout_value);
}

iree_status_t loom_air_build_call(loom_air_function_builder_t* function,
                                  loom_air_type_t function_type,
                                  loom_air_value_t callee,
                                  const loom_air_value_t* arguments,
                                  iree_host_size_t argument_count,
                                  loom_air_fastmath_flags_t fastmath,
                                  loom_air_value_t* inout_value) {
  const loom_air_global_entry_t* entry =
      &function->module->globals[loom_air_value_index(callee)];
  uint64_t prefix[5] = {0};
  iree_host_size_t prefix_count = 0;
  prefix[prefix_count++] = entry->attribute_list;
  prefix[prefix_count++] = LOOM_AIR_CALL_FLAG_EXPLICIT_TYPE |
                           (fastmath != 0 ? LOOM_AIR_CALL_FLAG_FASTMATH : 0);
  if (fastmath != 0) {
    prefix[prefix_count++] = fastmath;
  }
  prefix[prefix_count++] = function_type;
  prefix[prefix_count++] = loom_air_value_operand(callee);
  uint64_t* suffix = NULL;
  IREE_RETURN_IF_ERROR(loom_air_append_instruction(
      function, LOOM_AIR_FUNCTION_CODE_CALL, prefix, prefix_count,
      argument_count, inout_value, &suffix));
  for (iree_host_size_t i = 0; i < argument_count; ++i) {
    suffix[i] = loom_air_value_operand(arguments[i]);
  }
  return iree_ok_status();
}

iree_status_t loom_air_build_phi(loom_air_function_builder_t* function,
                                 loom_air_type_t type,
                                 const loom_air_phi_incoming_t* incoming,
                                 iree_host_size_t incoming_count,
                                 loom_air_value_t* inout_value) {
  const uint64_t prefix[] = {type};
  uint64_t* suffix = NULL;
  IREE_RETURN_IF_ERROR(loom_air_append_instruction(
      function, LOOM_AIR_FUNCTION_CODE_PHI, prefix, IREE_ARRAYSIZE(prefix),
      incoming_count * 2, inout_value, &suffix));
  for (iree_host_size_t i = 0; i < incoming_count; ++i) {
    IREE_ASSERT_NE(incoming[i].value, 0u);
    suffix[i * 2 + 0] =
        loom_air_operand(LOOM_AIR_OPERAND_TAG_PHI_VALUE, incoming[i].value);
    suffix[i * 2 + 1] =
        loom_air_operand(LOOM_AIR_OPERAND_TAG_BLOCK, incoming[i].block);
  }
  return iree_ok_status();
}

iree_status_t loom_air_build_loop_phi(loom_air_function_builder_t* function,
                                      loom_air_type_t type,
                                      loom_air_value_t initial,
                                      loom_air_block_t preheader,
                                      loom_air_loop_phi_t* out_phi,
                                      loom_air_value_t* inout_value) {
  const uint64_t prefix[] = {type};
  uint64_t* suffix = NULL;
  IREE_RETURN_IF_ERROR(loom_air_append_instruction(
      function, LOOM_AIR_FUNCTION_CODE_PHI, prefix, IREE_ARRAYSIZE(prefix), 4,
      inout_value, &suffix));
  suffix[0] = loom_air_operand(LOOM_AIR_OPERAND_TAG_PHI_VALUE, initial);
  suffix[1] = loom_air_operand(LOOM_AIR_OPERAND_TAG_BLOCK, preheader);
  suffix[2] = suffix[0];
  suffix[3] = suffix[1];
  *out_phi = (iree_host_size_t)(suffix + 2 - function->operands);
  return iree_ok_status();
}

void loom_air_loop_phi_close(loom_air_function_builder_t* function,
                             loom_air_loop_phi_t phi, loom_air_value_t next,
                             loom_air_block_t latch) {
  IREE_ASSERT_NE(next, 0u);
  function->operands[phi + 0] =
      loom_air_operand(LOOM_AIR_OPERAND_TAG_PHI_VALUE, next);
  function->operands[phi + 1] =
      loom_air_operand(LOOM_AIR_OPERAND_TAG_BLOCK, latch);
}

iree_status_t loom_air_build_branch(loom_air_function_builder_t* function,
                                    loom_air_block_t target) {
  const uint64_t operands[] = {
      loom_air_operand(LOOM_AIR_OPERAND_TAG_BLOCK, target)};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_BR, operands,
                               IREE_ARRAYSIZE(operands), NULL);
}

iree_status_t loom_air_build_conditional_branch(
    loom_air_function_builder_t* function, loom_air_value_t condition,
    loom_air_block_t true_block, loom_air_block_t false_block) {
  const uint64_t operands[] = {
      loom_air_operand(LOOM_AIR_OPERAND_TAG_BLOCK, true_block),
      loom_air_operand(LOOM_AIR_OPERAND_TAG_BLOCK, false_block),
      loom_air_value_operand(condition)};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_BR, operands,
                               IREE_ARRAYSIZE(operands), NULL);
}

iree_status_t loom_air_build_return_void(
    loom_air_function_builder_t* function) {
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_RET, NULL, 0,
                               NULL);
}

iree_status_t loom_air_build_return(loom_air_function_builder_t* function,
                                    loom_air_value_t value) {
  const uint64_t operands[] = {loom_air_value_operand(value)};
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_RET, operands,
                               IREE_ARRAYSIZE(operands), NULL);
}

iree_status_t loom_air_build_unreachable(
    loom_air_function_builder_t* function) {
  return loom_air_append_fixed(function, LOOM_AIR_FUNCTION_CODE_UNREACHABLE,
                               NULL, 0, NULL);
}

//===----------------------------------------------------------------------===//
// Serialization
//===----------------------------------------------------------------------===//

typedef struct loom_air_serializer_t {
  // Module being serialized.
  const loom_air_module_builder_t* module;
  // Destination bitstream.
  loom_air_bitstream_writer_t writer;
  // Next unassigned metadata ID.
  uint32_t metadata_count;
} loom_air_serializer_t;

static iree_status_t loom_air_record(loom_air_serializer_t* serializer,
                                     uint32_t code, const uint64_t* operands,
                                     iree_host_size_t operand_count) {
  return loom_air_bitstream_write_record(&serializer->writer, code, operands,
                                         operand_count);
}

static iree_status_t loom_air_serialize_identification(
    loom_air_serializer_t* serializer) {
  loom_air_bitstream_writer_t* writer = &serializer->writer;
  IREE_RETURN_IF_ERROR(loom_air_bitstream_enter_block(
      writer, LOOM_AIR_BLOCK_ID_IDENTIFICATION, 3));
  IREE_RETURN_IF_ERROR(loom_air_bitstream_write_string_record(
      writer, LOOM_AIR_IDENTIFICATION_CODE_STRING, NULL, 0, IREE_SV("Loom")));
  const uint64_t epoch[] = {0};
  IREE_RETURN_IF_ERROR(loom_air_record(serializer,
                                       LOOM_AIR_IDENTIFICATION_CODE_EPOCH,
                                       epoch, IREE_ARRAYSIZE(epoch)));
  return loom_air_bitstream_exit_block(writer);
}

static iree_status_t loom_air_serialize_types(
    loom_air_serializer_t* serializer) {
  const loom_air_module_builder_t* module = serializer->module;
  loom_air_bitstream_writer_t* writer = &serializer->writer;
  IREE_RETURN_IF_ERROR(
      loom_air_bitstream_enter_block(writer, LOOM_AIR_BLOCK_ID_TYPE, 3));
  // Readers require the metadata type once metadata is present.
  const uint64_t type_count[] = {module->type_count + 1};
  IREE_RETURN_IF_ERROR(loom_air_record(serializer, LOOM_AIR_TYPE_CODE_NUMENTRY,
                                       type_count, IREE_ARRAYSIZE(type_count)));
  for (iree_host_size_t i = 0; i < module->type_count; ++i) {
    const loom_air_type_entry_t* type = &module->types[i];
    uint64_t inline_operands[18] = {type->operand0, type->operand1};
    uint64_t* operands = inline_operands;
    iree_host_size_t operand_count = 0;
    switch (type->code) {
      case LOOM_AIR_TYPE_CODE_INTEGER:
        operand_count = 1;
        break;
      case LOOM_AIR_TYPE_CODE_POINTER:
      case LOOM_AIR_TYPE_CODE_VECTOR:
      case LOOM_AIR_TYPE_CODE_ARRAY:
        operand_count = 2;
        break;
      case LOOM_AIR_TYPE_CODE_FUNCTION:
        operand_count = 2 + type->parameter_count;
        if (operand_count > IREE_ARRAYSIZE(inline_operands)) {
          IREE_RETURN_IF_ERROR(
              iree_arena_allocate_array(module->arena, operand_count,
                                        sizeof(*operands), (void**)&operands));
        }
        operands[0] = /*vararg=*/0;
        operands[1] = type->operand0;
        for (iree_host_size_t j = 0; j < type->parameter_count; ++j) {
          operands[2 + j] = type->parameters[j];
        }
        break;
      default:
        break;
    }
    IREE_RETURN_IF_ERROR(
        loom_air_record(serializer, type->code, operands, operand_count));
  }
  IREE_RETURN_IF_ERROR(
      loom_air_record(serializer, LOOM_AIR_TYPE_CODE_METADATA, NULL, 0));
  return loom_air_bitstream_exit_block(writer);
}

// Writes a decimal value into |operands| as characters, returning the count.
static iree_host_size_t loom_air_append_decimal(uint32_t value,
                                                uint64_t* operands) {
  char digits[10];
  iree_host_size_t count = 0;
  do {
    digits[count++] = (char)('0' + value % 10);
    value /= 10;
  } while (value != 0);
  for (iree_host_size_t i = 0; i < count; ++i) {
    operands[i] = (uint8_t)digits[count - 1 - i];
  }
  return count;
}

static iree_status_t loom_air_serialize_attributes(
    loom_air_serializer_t* serializer) {
  const loom_air_module_builder_t* module = serializer->module;
  loom_air_bitstream_writer_t* writer = &serializer->writer;
  IREE_RETURN_IF_ERROR(loom_air_bitstream_enter_block(
      writer, LOOM_AIR_BLOCK_ID_PARAMATTR_GROUP, 3));
  const uint64_t pure[] = {
      LOOM_AIR_ATTRIBUTE_LIST_PURE, LOOM_AIR_ATTRIBUTE_INDEX_FUNCTION,
      LOOM_AIR_ATTRIBUTE_FORM_ENUM, LOOM_AIR_ATTRIBUTE_NO_UNWIND,
      LOOM_AIR_ATTRIBUTE_FORM_ENUM, LOOM_AIR_ATTRIBUTE_READ_NONE,
      LOOM_AIR_ATTRIBUTE_FORM_ENUM, LOOM_AIR_ATTRIBUTE_WILL_RETURN};
  IREE_RETURN_IF_ERROR(loom_air_record(serializer,
                                       LOOM_AIR_PARAMATTR_GROUP_CODE_ENTRY,
                                       pure, IREE_ARRAYSIZE(pure)));
  const uint64_t memory[] = {
      LOOM_AIR_ATTRIBUTE_LIST_MEMORY, LOOM_AIR_ATTRIBUTE_INDEX_FUNCTION,
      LOOM_AIR_ATTRIBUTE_FORM_ENUM, LOOM_AIR_ATTRIBUTE_NO_UNWIND};
  IREE_RETURN_IF_ERROR(loom_air_record(serializer,
                                       LOOM_AIR_PARAMATTR_GROUP_CODE_ENTRY,
                                       memory, IREE_ARRAYSIZE(memory)));
  const uint64_t convergent[] = {
      LOOM_AIR_ATTRIBUTE_LIST_CONVERGENT, LOOM_AIR_ATTRIBUTE_INDEX_FUNCTION,
      LOOM_AIR_ATTRIBUTE_FORM_ENUM,       LOOM_AIR_ATTRIBUTE_CONVERGENT,
      LOOM_AIR_ATTRIBUTE_FORM_ENUM,       LOOM_AIR_ATTRIBUTE_NO_UNWIND};
  IREE_RETURN_IF_ERROR(loom_air_record(serializer,
                                       LOOM_AIR_PARAMATTR_GROUP_CODE_ENTRY,
                                       convergent, IREE_ARRAYSIZE(convergent)));
  uint32_t list_count = LOOM_AIR_ATTRIBUTE_LIST_FIRST_KERNEL;
  for (iree_host_size_t i = 0; i < module->global_count; ++i) {
    const loom_air_global_entry_t* global = &module->globals[i];
    if (global->kind != LOOM_AIR_GLOBAL_KIND_KERNEL) {
      continue;
    }
    // [group, function index, convergent, nounwind,
    //  key/value "work-group-size"="X,Y,Z"]
    uint64_t operands[64] = {
        list_count++,
        LOOM_AIR_ATTRIBUTE_INDEX_FUNCTION,
        LOOM_AIR_ATTRIBUTE_FORM_ENUM,
        LOOM_AIR_ATTRIBUTE_CONVERGENT,
        LOOM_AIR_ATTRIBUTE_FORM_ENUM,
        LOOM_AIR_ATTRIBUTE_NO_UNWIND,
        LOOM_AIR_ATTRIBUTE_FORM_KEY_VALUE,
    };
    iree_host_size_t count = 7;
    static const char kKey[] = "work-group-size";
    for (iree_host_size_t j = 0; j < sizeof(kKey); ++j) {
      operands[count++] = (uint8_t)kKey[j];
    }
    for (iree_host_size_t j = 0; j < 3; ++j) {
      if (j != 0) {
        operands[count++] = ',';
      }
      count += loom_air_append_decimal(global->kernel.threadgroup_size[j],
                                       &operands[count]);
    }
    operands[count++] = 0;
    IREE_RETURN_IF_ERROR(loom_air_record(
        serializer, LOOM_AIR_PARAMATTR_GROUP_CODE_ENTRY, operands, count));
  }
  IREE_RETURN_IF_ERROR(loom_air_bitstream_exit_block(writer));
  IREE_RETURN_IF_ERROR(
      loom_air_bitstream_enter_block(writer, LOOM_AIR_BLOCK_ID_PARAMATTR, 3));
  for (uint64_t i = LOOM_AIR_ATTRIBUTE_LIST_PURE; i < list_count; ++i) {
    IREE_RETURN_IF_ERROR(
        loom_air_record(serializer, LOOM_AIR_PARAMATTR_CODE_ENTRY, &i, 1));
  }
  return loom_air_bitstream_exit_block(writer);
}

// Returns the absolute number of a module-scope value.
static uint32_t loom_air_module_value_number(
    const loom_air_module_builder_t* module, loom_air_value_t value) {
  const uint32_t index = loom_air_value_index(value);
  return loom_air_value_kind(value) == LOOM_AIR_VALUE_KIND_CONSTANT
             ? (uint32_t)module->global_count + index
             : index;
}

static iree_status_t loom_air_serialize_globals(
    loom_air_serializer_t* serializer) {
  const loom_air_module_builder_t* module = serializer->module;
  uint64_t name_offset = 0;
  uint32_t kernel_attribute_list = LOOM_AIR_ATTRIBUTE_LIST_FIRST_KERNEL;
  for (iree_host_size_t i = 0; i < module->global_count; ++i) {
    const loom_air_global_entry_t* global = &module->globals[i];
    if (global->kind == LOOM_AIR_GLOBAL_KIND_VARIABLE) {
      const uint64_t operands[] = {
          name_offset,
          global->name.size,
          global->type,
          // Explicit value type in the threadgroup address space.
          (1u << 1) | (LOOM_AIR_ADDRESS_SPACE_THREADGROUP << 2),
          loom_air_module_value_number(module, global->initializer) + 1,
          LOOM_AIR_LINKAGE_INTERNAL,
          loom_air_encode_alignment(global->alignment),
          /*section=*/0,
          /*visibility=*/0,
          /*thread_local=*/0,
          LOOM_AIR_UNNAMED_ADDR_GLOBAL,
          /*externally_initialized=*/0,
          /*dll_storage_class=*/0,
          /*comdat=*/0,
          /*attributes=*/0,
          LOOM_AIR_PREEMPTION_DSO_LOCAL,
      };
      IREE_RETURN_IF_ERROR(loom_air_record(serializer,
                                           LOOM_AIR_MODULE_CODE_GLOBALVAR,
                                           operands, IREE_ARRAYSIZE(operands)));
    } else {
      const bool is_kernel = global->kind == LOOM_AIR_GLOBAL_KIND_KERNEL;
      const uint64_t operands[] = {
          name_offset,
          global->name.size,
          global->type,
          /*calling_convention=*/0,
          /*is_prototype=*/global->kind == LOOM_AIR_GLOBAL_KIND_DECLARATION,
          global->kind == LOOM_AIR_GLOBAL_KIND_FUNCTION
              ? LOOM_AIR_LINKAGE_INTERNAL
              : LOOM_AIR_LINKAGE_EXTERNAL,
          is_kernel ? kernel_attribute_list++ : global->attribute_list,
          /*alignment=*/0,
          /*section=*/0,
          /*visibility=*/0,
          /*gc=*/0,
          /*unnamed_addr=*/0,
          /*prologue_data=*/0,
          /*dll_storage_class=*/0,
          /*comdat=*/0,
          /*prefix_data=*/0,
          /*personality=*/0,
          /*preemption=*/global->kind == LOOM_AIR_GLOBAL_KIND_FUNCTION,
      };
      IREE_RETURN_IF_ERROR(loom_air_record(serializer,
                                           LOOM_AIR_MODULE_CODE_FUNCTION,
                                           operands, IREE_ARRAYSIZE(operands)));
    }
    name_offset += global->name.size;
  }
  return iree_ok_status();
}

static iree_status_t loom_air_serialize_constants(
    loom_air_serializer_t* serializer) {
  const loom_air_module_builder_t* module = serializer->module;
  if (module->constant_count == 0) {
    return iree_ok_status();
  }
  IREE_RETURN_IF_ERROR(loom_air_bitstream_enter_block(
      &serializer->writer, LOOM_AIR_BLOCK_ID_CONSTANTS, 3));
  uint64_t current_type = UINT64_MAX;
  for (iree_host_size_t i = 0; i < module->constant_count; ++i) {
    const loom_air_constant_entry_t* constant = &module->constants[i];
    if (constant->type != current_type) {
      current_type = constant->type;
      IREE_RETURN_IF_ERROR(loom_air_record(
          serializer, LOOM_AIR_CONSTANT_CODE_SETTYPE, &current_type, 1));
    }
    uint64_t payload = constant->bits;
    uint32_t code = constant->code;
    if (code == LOOM_AIR_CONSTANT_CODE_INTEGER) {
      payload = loom_air_encode_signed((int64_t)constant->bits);
      if (constant->bits == 0) {
        code = LOOM_AIR_CONSTANT_CODE_NULL;
      }
    }
    const bool has_payload = code == LOOM_AIR_CONSTANT_CODE_INTEGER ||
                             code == LOOM_AIR_CONSTANT_CODE_FLOAT;
    IREE_RETURN_IF_ERROR(
        loom_air_record(serializer, code, &payload, has_payload ? 1 : 0));
  }
  return loom_air_bitstream_exit_block(&serializer->writer);
}

//===----------------------------------------------------------------------===//
// Metadata
//===----------------------------------------------------------------------===//

static iree_status_t loom_air_metadata_string(loom_air_serializer_t* serializer,
                                              iree_string_view_t string,
                                              uint64_t* out_reference) {
  IREE_RETURN_IF_ERROR(loom_air_bitstream_write_string_record(
      &serializer->writer, LOOM_AIR_METADATA_CODE_STRING, NULL, 0, string));
  // Nodes reference metadata by ID + 1.
  *out_reference = ++serializer->metadata_count;
  return iree_ok_status();
}

static iree_status_t loom_air_metadata_value(loom_air_serializer_t* serializer,
                                             loom_air_type_t type,
                                             uint32_t value_number,
                                             uint64_t* out_reference) {
  const uint64_t operands[] = {type, value_number};
  IREE_RETURN_IF_ERROR(loom_air_record(serializer, LOOM_AIR_METADATA_CODE_VALUE,
                                       operands, IREE_ARRAYSIZE(operands)));
  *out_reference = ++serializer->metadata_count;
  return iree_ok_status();
}

static iree_status_t loom_air_metadata_node(loom_air_serializer_t* serializer,
                                            const uint64_t* references,
                                            iree_host_size_t reference_count,
                                            uint64_t* out_reference) {
  IREE_RETURN_IF_ERROR(loom_air_record(serializer, LOOM_AIR_METADATA_CODE_NODE,
                                       references, reference_count));
  *out_reference = ++serializer->metadata_count;
  return iree_ok_status();
}

static iree_status_t loom_air_metadata_named(loom_air_serializer_t* serializer,
                                             iree_string_view_t name,
                                             const uint64_t* references,
                                             iree_host_size_t reference_count) {
  IREE_RETURN_IF_ERROR(loom_air_bitstream_write_string_record(
      &serializer->writer, LOOM_AIR_METADATA_CODE_NAME, NULL, 0, name));
  // Named nodes reference metadata by ID.
  uint64_t inline_ids[8];
  uint64_t* ids = inline_ids;
  if (reference_count > IREE_ARRAYSIZE(inline_ids)) {
    IREE_RETURN_IF_ERROR(iree_arena_allocate_array(serializer->module->arena,
                                                   reference_count,
                                                   sizeof(*ids), (void**)&ids));
  }
  for (iree_host_size_t i = 0; i < reference_count; ++i) {
    ids[i] = references[i] - 1;
  }
  return loom_air_record(serializer, LOOM_AIR_METADATA_CODE_NAMED_NODE, ids,
                         reference_count);
}

enum {
  // Metadata needs every argument index, version component, and byte size.
  LOOM_AIR_METADATA_SMALL_CONSTANT_COUNT = 9,
};
static_assert(LOOM_AIR_KERNEL_BUILTIN_COUNT_ <
                  LOOM_AIR_METADATA_SMALL_CONSTANT_COUNT,
              "every kernel argument index needs a prepared constant");

// Integer constants named by metadata, interned before serialization.
typedef struct loom_air_metadata_constants_t {
  // Type of every constant.
  loom_air_type_t i32_type;
  // Constants 0 through 8.
  loom_air_value_t small[LOOM_AIR_METADATA_SMALL_CONSTANT_COUNT];
} loom_air_metadata_constants_t;

static iree_status_t loom_air_metadata_i32(
    loom_air_serializer_t* serializer,
    const loom_air_metadata_constants_t* constants, loom_air_value_t value,
    uint64_t* out_reference) {
  return loom_air_metadata_value(
      serializer, constants->i32_type,
      loom_air_module_value_number(serializer->module, value), out_reference);
}

typedef struct loom_air_kernel_metadata_strings_t {
  uint64_t buffer;
  uint64_t location_index;
  uint64_t read;
  uint64_t address_space;
  uint64_t arg_type_size;
  uint64_t arg_type_align_size;
  uint64_t arg_type_name;
  uint64_t max_work_group_size;
} loom_air_kernel_metadata_strings_t;

static iree_status_t loom_air_serialize_kernel_metadata(
    loom_air_serializer_t* serializer,
    const loom_air_metadata_constants_t* constants,
    const loom_air_kernel_metadata_strings_t* strings, const uint64_t* small,
    const loom_air_global_entry_t* kernel, uint32_t function_number,
    loom_air_value_t flat_size, uint64_t* out_reference) {
  uint64_t arguments[1 + LOOM_AIR_KERNEL_BUILTIN_COUNT_] = {0};
  iree_host_size_t argument_count = 0;
  const uint64_t root[] = {
      small[0],
      strings->buffer,
      strings->location_index,
      small[0],
      small[1],
      strings->read,
      strings->address_space,
      small[LOOM_AIR_ADDRESS_SPACE_CONSTANT],
      strings->arg_type_size,
      small[8],
      strings->arg_type_align_size,
      small[8],
  };
  IREE_RETURN_IF_ERROR(loom_air_metadata_node(
      serializer, root, IREE_ARRAYSIZE(root), &arguments[argument_count++]));
  for (uint32_t i = 0; i < LOOM_AIR_KERNEL_BUILTIN_COUNT_; ++i) {
    if (!(kernel->kernel.builtin_mask & (1u << i))) {
      continue;
    }
    uint64_t builtin[4] = {small[argument_count], 0, strings->arg_type_name, 0};
    IREE_RETURN_IF_ERROR(loom_air_metadata_string(
        serializer, kKernelBuiltins[i].metadata_name, &builtin[1]));
    IREE_RETURN_IF_ERROR(loom_air_metadata_string(
        serializer, kKernelBuiltins[i].type_name, &builtin[3]));
    IREE_RETURN_IF_ERROR(loom_air_metadata_node(serializer, builtin,
                                                IREE_ARRAYSIZE(builtin),
                                                &arguments[argument_count++]));
  }
  uint64_t arguments_node = 0;
  IREE_RETURN_IF_ERROR(loom_air_metadata_node(serializer, arguments,
                                              argument_count, &arguments_node));
  uint64_t results_node = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_metadata_node(serializer, NULL, 0, &results_node));
  uint64_t size_operands[2] = {strings->max_work_group_size, 0};
  IREE_RETURN_IF_ERROR(loom_air_metadata_i32(serializer, constants, flat_size,
                                             &size_operands[1]));
  uint64_t kernel_operands[4] = {0, results_node, arguments_node, 0};
  IREE_RETURN_IF_ERROR(loom_air_metadata_node(serializer, size_operands,
                                              IREE_ARRAYSIZE(size_operands),
                                              &kernel_operands[3]));
  IREE_RETURN_IF_ERROR(
      loom_air_metadata_value(serializer, kernel->function_pointer_type,
                              function_number, &kernel_operands[0]));
  return loom_air_metadata_node(serializer, kernel_operands,
                                IREE_ARRAYSIZE(kernel_operands), out_reference);
}

static iree_status_t loom_air_serialize_metadata(
    loom_air_serializer_t* serializer,
    const loom_air_metadata_constants_t* constants,
    const loom_air_value_t* flat_sizes) {
  const loom_air_module_builder_t* module = serializer->module;
  IREE_RETURN_IF_ERROR(loom_air_bitstream_enter_block(
      &serializer->writer, LOOM_AIR_BLOCK_ID_METADATA, 3));
  uint64_t small[IREE_ARRAYSIZE(constants->small)] = {0};
  for (iree_host_size_t i = 0; i < IREE_ARRAYSIZE(small); ++i) {
    IREE_RETURN_IF_ERROR(loom_air_metadata_i32(serializer, constants,
                                               constants->small[i], &small[i]));
  }
  loom_air_kernel_metadata_strings_t strings = {0};
  const struct {
    iree_string_view_t value;
    uint64_t* reference;
  } string_table[] = {
      {IREE_SV("air.buffer"), &strings.buffer},
      {IREE_SV("air.location_index"), &strings.location_index},
      {IREE_SV("air.read"), &strings.read},
      {IREE_SV("air.address_space"), &strings.address_space},
      {IREE_SV("air.arg_type_size"), &strings.arg_type_size},
      {IREE_SV("air.arg_type_align_size"), &strings.arg_type_align_size},
      {IREE_SV("air.arg_type_name"), &strings.arg_type_name},
      {IREE_SV("air.max_work_group_size"), &strings.max_work_group_size},
  };
  for (iree_host_size_t i = 0; i < IREE_ARRAYSIZE(string_table); ++i) {
    IREE_RETURN_IF_ERROR(loom_air_metadata_string(
        serializer, string_table[i].value, string_table[i].reference));
  }

  uint64_t* kernels = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
      module->arena, module->global_count, sizeof(*kernels), (void**)&kernels));
  iree_host_size_t kernel_count = 0;
  for (iree_host_size_t i = 0; i < module->global_count; ++i) {
    if (module->globals[i].kind != LOOM_AIR_GLOBAL_KIND_KERNEL) {
      continue;
    }
    IREE_RETURN_IF_ERROR(loom_air_serialize_kernel_metadata(
        serializer, constants, &strings, small, &module->globals[i],
        (uint32_t)i, flat_sizes[kernel_count], &kernels[kernel_count]));
    ++kernel_count;
  }
  IREE_RETURN_IF_ERROR(loom_air_metadata_named(
      serializer, IREE_SV("air.kernel"), kernels, kernel_count));

  const uint64_t version[] = {small[LOOM_AIR_VERSION_MAJOR],
                              small[LOOM_AIR_VERSION_MINOR], small[0]};
  uint64_t node = 0;
  IREE_RETURN_IF_ERROR(loom_air_metadata_node(serializer, version,
                                              IREE_ARRAYSIZE(version), &node));
  IREE_RETURN_IF_ERROR(
      loom_air_metadata_named(serializer, IREE_SV("air.version"), &node, 1));
  uint64_t language[] = {0, small[LOOM_AIR_LANGUAGE_VERSION_MAJOR],
                         small[LOOM_AIR_LANGUAGE_VERSION_MINOR], small[0]};
  IREE_RETURN_IF_ERROR(
      loom_air_metadata_string(serializer, IREE_SV("Metal"), &language[0]));
  IREE_RETURN_IF_ERROR(loom_air_metadata_node(serializer, language,
                                              IREE_ARRAYSIZE(language), &node));
  IREE_RETURN_IF_ERROR(loom_air_metadata_named(
      serializer, IREE_SV("air.language_version"), &node, 1));
  // Apple GPUs flush f32 denormals in arithmetic; declare that explicitly.
  uint64_t option = 0;
  IREE_RETURN_IF_ERROR(loom_air_metadata_string(
      serializer, IREE_SV("air.compile.denorms_disable"), &option));
  IREE_RETURN_IF_ERROR(loom_air_metadata_node(serializer, &option, 1, &node));
  IREE_RETURN_IF_ERROR(loom_air_metadata_named(
      serializer, IREE_SV("air.compile_options"), &node, 1));
  return loom_air_bitstream_exit_block(&serializer->writer);
}

//===----------------------------------------------------------------------===//
// Function bodies
//===----------------------------------------------------------------------===//

static iree_status_t loom_air_serialize_function(
    loom_air_serializer_t* serializer, const loom_air_global_entry_t* global) {
  const loom_air_module_builder_t* module = serializer->module;
  const uint32_t first_local =
      (uint32_t)(module->global_count + module->constant_count);
  // Assign final numbers in definition order before resolving references.
  uint32_t* value_numbers = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
      module->arena, iree_max(global->value_count, 1), sizeof(*value_numbers),
      (void**)&value_numbers));
  uint32_t next_value = first_local;
  for (uint32_t i = 0; i < global->value_count; ++i) {
    value_numbers[i] = i < global->parameter_count ? next_value++ : UINT32_MAX;
  }
  iree_host_size_t maximum_operand_count = 0;
  for (iree_host_size_t i = 0; i < global->operand_count;) {
    const iree_host_size_t count =
        (iree_host_size_t)(global->operands[i] >> 32);
    const uint64_t slot = global->operands[i + 1];
    if (slot != 0) {
      IREE_ASSERT_EQ(value_numbers[slot - 1], UINT32_MAX,
                     "AIR value must have exactly one definition");
      value_numbers[slot - 1] = next_value++;
    }
    maximum_operand_count = iree_max(maximum_operand_count, count);
    i += 2 + count;
  }
  uint64_t* resolved = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
      module->arena, iree_max(maximum_operand_count, 1), sizeof(*resolved),
      (void**)&resolved));

  IREE_RETURN_IF_ERROR(loom_air_bitstream_enter_block(
      &serializer->writer, LOOM_AIR_BLOCK_ID_FUNCTION, 4));
  const uint64_t block_count[] = {global->block_count};
  IREE_RETURN_IF_ERROR(loom_air_record(
      serializer, LOOM_AIR_FUNCTION_CODE_DECLAREBLOCKS, block_count, 1));
  uint32_t instruction_value = first_local + global->parameter_count;
  for (iree_host_size_t i = 0; i < global->operand_count;) {
    const uint32_t code = (uint32_t)global->operands[i];
    const iree_host_size_t count =
        (iree_host_size_t)(global->operands[i] >> 32);
    const uint64_t slot = global->operands[i + 1];
    const uint64_t* operands = &global->operands[i + 2];
    for (iree_host_size_t j = 0; j < count; ++j) {
      const uint32_t tag =
          (uint32_t)(operands[j] >> LOOM_AIR_OPERAND_TAG_SHIFT);
      const uint32_t payload = (uint32_t)operands[j];
      if (tag == LOOM_AIR_OPERAND_TAG_LITERAL) {
        resolved[j] = operands[j];
        continue;
      }
      if (tag == LOOM_AIR_OPERAND_TAG_BLOCK) {
        resolved[j] = global->block_positions[payload];
        continue;
      }
      const uint32_t number =
          loom_air_value_kind(payload) == LOOM_AIR_VALUE_KIND_LOCAL
              ? value_numbers[loom_air_value_index(payload)]
              : loom_air_module_value_number(module, payload);
      IREE_ASSERT_NE(number, UINT32_MAX, "AIR value was never defined");
      if (tag == LOOM_AIR_OPERAND_TAG_ABSOLUTE_VALUE) {
        resolved[j] = number;
      } else if (tag == LOOM_AIR_OPERAND_TAG_PHI_VALUE) {
        resolved[j] = loom_air_encode_signed((int64_t)instruction_value -
                                             (int64_t)number);
      } else {
        IREE_ASSERT_LT(number, instruction_value,
                       "only phi operands may precede their definition");
        resolved[j] = instruction_value - number;
      }
    }
    IREE_RETURN_IF_ERROR(loom_air_record(serializer, code, resolved, count));
    if (slot != 0) {
      ++instruction_value;
    }
    i += 2 + count;
  }
  return loom_air_bitstream_exit_block(&serializer->writer);
}

static iree_status_t loom_air_serialize_module(
    loom_air_serializer_t* serializer,
    const loom_air_metadata_constants_t* constants,
    const loom_air_value_t* flat_sizes) {
  const loom_air_module_builder_t* module = serializer->module;
  loom_air_bitstream_writer_t* writer = &serializer->writer;
  IREE_RETURN_IF_ERROR(loom_air_bitstream_write_magic(writer));
  IREE_RETURN_IF_ERROR(loom_air_serialize_identification(serializer));
  IREE_RETURN_IF_ERROR(
      loom_air_bitstream_enter_block(writer, LOOM_AIR_BLOCK_ID_MODULE, 3));
  // Version 2 names globals in a string table and uses relative operands.
  const uint64_t version[] = {2};
  IREE_RETURN_IF_ERROR(
      loom_air_record(serializer, LOOM_AIR_MODULE_CODE_VERSION, version, 1));
  IREE_RETURN_IF_ERROR(loom_air_serialize_types(serializer));
  IREE_RETURN_IF_ERROR(loom_air_serialize_attributes(serializer));
  IREE_RETURN_IF_ERROR(loom_air_bitstream_write_string_record(
      writer, LOOM_AIR_MODULE_CODE_TRIPLE, NULL, 0,
      iree_make_cstring_view(kTriple)));
  IREE_RETURN_IF_ERROR(loom_air_bitstream_write_string_record(
      writer, LOOM_AIR_MODULE_CODE_DATALAYOUT, NULL, 0,
      iree_make_cstring_view(kDataLayout)));
  IREE_RETURN_IF_ERROR(loom_air_serialize_globals(serializer));
  IREE_RETURN_IF_ERROR(loom_air_serialize_constants(serializer));
  IREE_RETURN_IF_ERROR(
      loom_air_serialize_metadata(serializer, constants, flat_sizes));
  for (iree_host_size_t i = 0; i < module->global_count; ++i) {
    if (module->globals[i].kind == LOOM_AIR_GLOBAL_KIND_KERNEL ||
        module->globals[i].kind == LOOM_AIR_GLOBAL_KIND_FUNCTION) {
      IREE_RETURN_IF_ERROR(
          loom_air_serialize_function(serializer, &module->globals[i]));
    }
  }
  IREE_RETURN_IF_ERROR(loom_air_bitstream_exit_block(writer));

  iree_host_size_t name_length = 0;
  for (iree_host_size_t i = 0; i < module->global_count; ++i) {
    name_length += module->globals[i].name.size;
  }
  uint8_t* names = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate(
      module->arena, iree_max(name_length, 1), (void**)&names));
  iree_host_size_t name_offset = 0;
  for (iree_host_size_t i = 0; i < module->global_count; ++i) {
    const iree_string_view_t name = module->globals[i].name;
    memcpy(names + name_offset, name.data, name.size);
    name_offset += name.size;
  }
  IREE_RETURN_IF_ERROR(
      loom_air_bitstream_enter_block(writer, LOOM_AIR_BLOCK_ID_STRTAB, 3));
  IREE_RETURN_IF_ERROR(loom_air_bitstream_write_blob_record(
      writer, LOOM_AIR_STRTAB_CODE_BLOB,
      iree_make_const_byte_span(names, name_length)));
  return loom_air_bitstream_exit_block(writer);
}

iree_status_t loom_air_module_builder_serialize(
    const loom_air_module_builder_t* builder, iree_allocator_t allocator,
    iree_byte_span_t* out_bitcode) {
  *out_bitcode = iree_byte_span_empty();

  // Metadata names constants by value number, so intern them into a shallow
  // copy before any number is assigned. Appends never alter existing entries.
  loom_air_module_builder_t module = *builder;
  loom_air_metadata_constants_t constants = {0};
  IREE_RETURN_IF_ERROR(loom_air_type_integer(&module, 32, &constants.i32_type));
  for (iree_host_size_t i = 0; i < IREE_ARRAYSIZE(constants.small); ++i) {
    IREE_RETURN_IF_ERROR(loom_air_constant_integer(
        &module, constants.i32_type, (int64_t)i, &constants.small[i]));
  }
  loom_air_value_t* flat_sizes = NULL;
  IREE_RETURN_IF_ERROR(
      iree_arena_allocate_array(module.arena, iree_max(module.global_count, 1),
                                sizeof(*flat_sizes), (void**)&flat_sizes));
  iree_host_size_t kernel_count = 0;
  for (iree_host_size_t i = 0; i < module.global_count; ++i) {
    if (module.globals[i].kind == LOOM_AIR_GLOBAL_KIND_KERNEL) {
      const uint32_t* size = module.globals[i].kernel.threadgroup_size;
      IREE_RETURN_IF_ERROR(loom_air_constant_integer(
          &module, constants.i32_type,
          (int64_t)size[0] * (int64_t)size[1] * (int64_t)size[2],
          &flat_sizes[kernel_count++]));
    }
  }

  loom_air_serializer_t serializer = {.module = &module};
  loom_air_bitstream_initialize(allocator, &serializer.writer);
  iree_status_t status =
      loom_air_serialize_module(&serializer, &constants, flat_sizes);

  // Apple tools emit the Darwin bitcode wrapper around the raw stream. Metal
  // loads unpadded wrappers but Apple's binary tools reject them as truncated.
  enum { WRAPPER_WORD_COUNT = 5, WRAPPER_ALIGNMENT = 16 };
  const iree_host_size_t bitcode_length =
      serializer.writer.word_count * sizeof(uint32_t);
  const iree_host_size_t wrapped_length =
      iree_host_align(WRAPPER_WORD_COUNT * sizeof(uint32_t) + bitcode_length,
                      WRAPPER_ALIGNMENT);
  uint8_t* data = NULL;
  if (iree_status_is_ok(status)) {
    // Zero-initialized so the trailing padding is deterministic.
    status = iree_allocator_malloc(allocator, wrapped_length, (void**)&data);
  }
  if (iree_status_is_ok(status)) {
    const uint32_t wrapper[WRAPPER_WORD_COUNT] = {
        0x0B17C0DEu, 0, sizeof(wrapper), (uint32_t)bitcode_length, 0xFFFFFFFFu};
    for (iree_host_size_t i = 0; i < WRAPPER_WORD_COUNT; ++i) {
      iree_unaligned_store_le_u32(data + i * sizeof(uint32_t), wrapper[i]);
    }
    memcpy(data + sizeof(wrapper), serializer.writer.words, bitcode_length);
    *out_bitcode = iree_make_byte_span(data, wrapped_length);
  }
  loom_air_bitstream_deinitialize(&serializer.writer);
  return status;
}

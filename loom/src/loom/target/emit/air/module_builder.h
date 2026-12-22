// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// AIR module construction and bitcode serialization.
//
// AIR is LLVM bitcode using typed pointers. The builder exposes exactly the
// module shape Loom emits: scalar and pointer types, interned constants,
// threadgroup globals, declared `air.*` functions, and functions whose bodies
// are built one instruction at a time. Kernel metadata is derived entirely
// from |loom_air_kernel_options_t|: Apple's reflection pass crashes on missing
// fields, so callers cannot author metadata directly.
//
// Building retains instructions in the caller's arena. Serialization assigns
// final value numbers, so values and blocks are referenced through handles.
//
// The builder deliberately offers no f64 or i128 type. Live arithmetic on
// either crashes Apple's compiler service.

#ifndef LOOM_TARGET_EMIT_AIR_MODULE_BUILDER_H_
#define LOOM_TARGET_EMIT_AIR_MODULE_BUILDER_H_

#include "iree/base/api.h"
#include "iree/base/internal/arena.h"

#ifdef __cplusplus
extern "C" {
#endif

// AIR and Metal language versions written to every module and container.
enum {
  LOOM_AIR_VERSION_MAJOR = 2,
  LOOM_AIR_VERSION_MINOR = 8,
  LOOM_AIR_LANGUAGE_VERSION_MAJOR = 4,
  LOOM_AIR_LANGUAGE_VERSION_MINOR = 0,
  LOOM_AIR_DEPLOYMENT_VERSION_MAJOR = 26,
  LOOM_AIR_DEPLOYMENT_VERSION_MINOR = 0,
};

// Index into the module type table.
typedef uint32_t loom_air_type_t;

// Opaque value handle. Zero is never a valid value.
typedef uint32_t loom_air_value_t;

// Opaque basic-block handle local to one function.
typedef uint32_t loom_air_block_t;

enum loom_air_address_space_e {
  LOOM_AIR_ADDRESS_SPACE_PRIVATE = 0,
  LOOM_AIR_ADDRESS_SPACE_DEVICE = 1,
  LOOM_AIR_ADDRESS_SPACE_CONSTANT = 2,
  LOOM_AIR_ADDRESS_SPACE_THREADGROUP = 3,
};
typedef uint32_t loom_air_address_space_t;

// LLVM bitcode binary opcodes. Floating types reuse the integer numbering.
enum loom_air_binary_opcode_e {
  LOOM_AIR_BINARY_ADD = 0,
  LOOM_AIR_BINARY_SUB = 1,
  LOOM_AIR_BINARY_MUL = 2,
  LOOM_AIR_BINARY_UDIV = 3,
  // Signed integer division, or floating-point division.
  LOOM_AIR_BINARY_SDIV = 4,
  LOOM_AIR_BINARY_UREM = 5,
  LOOM_AIR_BINARY_SREM = 6,
  LOOM_AIR_BINARY_SHL = 7,
  LOOM_AIR_BINARY_LSHR = 8,
  LOOM_AIR_BINARY_ASHR = 9,
  LOOM_AIR_BINARY_AND = 10,
  LOOM_AIR_BINARY_OR = 11,
  LOOM_AIR_BINARY_XOR = 12,
};
typedef uint32_t loom_air_binary_opcode_t;

// LLVM bitcode cast opcodes.
enum loom_air_cast_opcode_e {
  LOOM_AIR_CAST_TRUNC = 0,
  LOOM_AIR_CAST_ZEXT = 1,
  LOOM_AIR_CAST_SEXT = 2,
  LOOM_AIR_CAST_PTRTOINT = 9,
  LOOM_AIR_CAST_INTTOPTR = 10,
  LOOM_AIR_CAST_BITCAST = 11,
};
typedef uint32_t loom_air_cast_opcode_t;

// LLVM comparison predicates.
enum loom_air_predicate_e {
  LOOM_AIR_PREDICATE_FCMP_OEQ = 1,
  LOOM_AIR_PREDICATE_FCMP_OGT = 2,
  LOOM_AIR_PREDICATE_FCMP_OGE = 3,
  LOOM_AIR_PREDICATE_FCMP_OLT = 4,
  LOOM_AIR_PREDICATE_FCMP_OLE = 5,
  LOOM_AIR_PREDICATE_FCMP_ONE = 6,
  LOOM_AIR_PREDICATE_FCMP_ORD = 7,
  LOOM_AIR_PREDICATE_FCMP_UNO = 8,
  LOOM_AIR_PREDICATE_FCMP_UEQ = 9,
  LOOM_AIR_PREDICATE_FCMP_UGT = 10,
  LOOM_AIR_PREDICATE_FCMP_UGE = 11,
  LOOM_AIR_PREDICATE_FCMP_ULT = 12,
  LOOM_AIR_PREDICATE_FCMP_ULE = 13,
  LOOM_AIR_PREDICATE_FCMP_UNE = 14,
  LOOM_AIR_PREDICATE_ICMP_EQ = 32,
  LOOM_AIR_PREDICATE_ICMP_NE = 33,
  LOOM_AIR_PREDICATE_ICMP_UGT = 34,
  LOOM_AIR_PREDICATE_ICMP_UGE = 35,
  LOOM_AIR_PREDICATE_ICMP_ULT = 36,
  LOOM_AIR_PREDICATE_ICMP_ULE = 37,
  LOOM_AIR_PREDICATE_ICMP_SGT = 38,
  LOOM_AIR_PREDICATE_ICMP_SGE = 39,
  LOOM_AIR_PREDICATE_ICMP_SLT = 40,
  LOOM_AIR_PREDICATE_ICMP_SLE = 41,
};
typedef uint32_t loom_air_predicate_t;

// Per-instruction fast-math flags in LLVM bitcode encoding.
enum loom_air_fastmath_flag_bits_e {
  LOOM_AIR_FASTMATH_FLAG_NONE = 0u,
  LOOM_AIR_FASTMATH_FLAG_NNAN = 1u << 1,
  LOOM_AIR_FASTMATH_FLAG_NINF = 1u << 2,
  LOOM_AIR_FASTMATH_FLAG_NSZ = 1u << 3,
  LOOM_AIR_FASTMATH_FLAG_ARCP = 1u << 4,
  LOOM_AIR_FASTMATH_FLAG_CONTRACT = 1u << 5,
  LOOM_AIR_FASTMATH_FLAG_AFN = 1u << 6,
  LOOM_AIR_FASTMATH_FLAG_REASSOC = 1u << 7,
};
typedef uint32_t loom_air_fastmath_flags_t;

// No-wrap flags of integer binary operations in LLVM bitcode encoding.
enum loom_air_nowrap_flag_bits_e {
  LOOM_AIR_NOWRAP_FLAG_NONE = 0u,
  LOOM_AIR_NOWRAP_FLAG_UNSIGNED = 1u << 0,
  LOOM_AIR_NOWRAP_FLAG_SIGNED = 1u << 1,
};

// Effects of a declared function, selecting its LLVM attributes.
typedef enum loom_air_function_effects_e {
  // Pure function of its operands.
  LOOM_AIR_FUNCTION_EFFECTS_NONE = 0,
  // Reads or writes memory.
  LOOM_AIR_FUNCTION_EFFECTS_MEMORY = 1,
  // Communicates between invocations; must not change control dependence.
  LOOM_AIR_FUNCTION_EFFECTS_CONVERGENT = 2,
} loom_air_function_effects_t;

// Kernel parameters Metal materializes. Values index the metadata table.
enum loom_air_kernel_builtin_e {
  LOOM_AIR_KERNEL_BUILTIN_THREADGROUP_POSITION = 0,
  LOOM_AIR_KERNEL_BUILTIN_THREAD_POSITION_IN_THREADGROUP = 1,
  LOOM_AIR_KERNEL_BUILTIN_THREAD_POSITION_IN_GRID = 2,
  LOOM_AIR_KERNEL_BUILTIN_THREADGROUP_COUNT = 3,
  LOOM_AIR_KERNEL_BUILTIN_SIMDGROUP_LANE = 4,
  LOOM_AIR_KERNEL_BUILTIN_SIMDGROUP_SIZE = 5,
  LOOM_AIR_KERNEL_BUILTIN_SIMDGROUP_INDEX = 6,
  LOOM_AIR_KERNEL_BUILTIN_SIMDGROUP_COUNT = 7,
  LOOM_AIR_KERNEL_BUILTIN_COUNT_ = 8,
};
typedef uint8_t loom_air_kernel_builtin_t;

typedef struct loom_air_kernel_options_t {
  // Exported function name. Borrowed for the builder's lifetime.
  iree_string_view_t name;
  // Required threads per threadgroup in each dimension. All nonzero.
  uint32_t threadgroup_size[3];
  // Builtins materialized as parameters following the argument block, as a bit
  // set indexed by loom_air_kernel_builtin_t.
  uint32_t builtin_mask;
} loom_air_kernel_options_t;

typedef struct loom_air_type_entry_t loom_air_type_entry_t;
typedef struct loom_air_constant_entry_t loom_air_constant_entry_t;
typedef struct loom_air_global_entry_t loom_air_global_entry_t;

enum {
  LOOM_AIR_CONSTANT_BUCKET_COUNT = 64,
};

typedef struct loom_air_module_builder_t {
  // Arena retaining all module contents.
  iree_arena_allocator_t* arena;
  // Interned types in table order.
  loom_air_type_entry_t* types;
  iree_host_size_t type_count;
  iree_host_size_t type_capacity;
  // Interned module constants in value order.
  loom_air_constant_entry_t* constants;
  iree_host_size_t constant_count;
  iree_host_size_t constant_capacity;
  // Constant hash buckets holding index + 1.
  uint32_t constant_buckets[LOOM_AIR_CONSTANT_BUCKET_COUNT];
  // Global variables and functions in value order.
  loom_air_global_entry_t* globals;
  iree_host_size_t global_count;
  iree_host_size_t global_capacity;
} loom_air_module_builder_t;

typedef struct loom_air_function_builder_t {
  // Module owning the function.
  loom_air_module_builder_t* module;
  // Function's index in the module global table.
  uint32_t global_index;
  // Encoded instruction stream.
  uint64_t* operands;
  iree_host_size_t operand_count;
  iree_host_size_t operand_capacity;
  // Number of allocated local value slots, including parameters.
  uint32_t value_count;
  // Block layout position by block handle, or UINT32_MAX before placement.
  uint32_t* block_positions;
  iree_host_size_t block_count;
  iree_host_size_t block_capacity;
  // Number of placed blocks.
  uint32_t placed_block_count;
  // Block currently receiving instructions.
  loom_air_block_t current_block;
  // The current block ends in a terminator and accepts no more instructions.
  bool block_terminated;
  // Value of each builtin parameter, or zero when not requested.
  loom_air_value_t builtins[LOOM_AIR_KERNEL_BUILTIN_COUNT_];
  // First parameter value: the argument block pointer (i64 addrspace(2)*) of a
  // kernel, or parameter zero of an internal function.
  loom_air_value_t first_parameter;
} loom_air_function_builder_t;

// Initializes an empty module retaining its contents in |arena|.
void loom_air_module_builder_initialize(iree_arena_allocator_t* arena,
                                        loom_air_module_builder_t* out_builder);

//===----------------------------------------------------------------------===//
// Types
//===----------------------------------------------------------------------===//

iree_status_t loom_air_type_void(loom_air_module_builder_t* builder,
                                 loom_air_type_t* out_type);
// |bit_width| is one of 1, 8, 16, 32 or 64.
iree_status_t loom_air_type_integer(loom_air_module_builder_t* builder,
                                    uint32_t bit_width,
                                    loom_air_type_t* out_type);
iree_status_t loom_air_type_f16(loom_air_module_builder_t* builder,
                                loom_air_type_t* out_type);
iree_status_t loom_air_type_f32(loom_air_module_builder_t* builder,
                                loom_air_type_t* out_type);
iree_status_t loom_air_type_vector(loom_air_module_builder_t* builder,
                                   uint32_t count, loom_air_type_t element,
                                   loom_air_type_t* out_type);
iree_status_t loom_air_type_array(loom_air_module_builder_t* builder,
                                  uint64_t count, loom_air_type_t element,
                                  loom_air_type_t* out_type);
iree_status_t loom_air_type_pointer(loom_air_module_builder_t* builder,
                                    loom_air_type_t pointee,
                                    loom_air_address_space_t address_space,
                                    loom_air_type_t* out_type);
iree_status_t loom_air_type_function(loom_air_module_builder_t* builder,
                                     loom_air_type_t result,
                                     const loom_air_type_t* parameters,
                                     iree_host_size_t parameter_count,
                                     loom_air_type_t* out_type);

//===----------------------------------------------------------------------===//
// Constants and globals
//===----------------------------------------------------------------------===//

// Interns an integer constant. |value| is sign-extended from the type width.
iree_status_t loom_air_constant_integer(loom_air_module_builder_t* builder,
                                        loom_air_type_t type, int64_t value,
                                        loom_air_value_t* out_value);
// Interns a constant of the floating-point |type| from its bit pattern.
iree_status_t loom_air_constant_float(loom_air_module_builder_t* builder,
                                      loom_air_type_t type, uint32_t bits,
                                      loom_air_value_t* out_value);

// Defines an uninitialized internal threadgroup array with exact
// |byte_length|. The value has type [N x i8] addrspace(3)*.
iree_status_t loom_air_global_threadgroup_bytes(
    loom_air_module_builder_t* builder, iree_string_view_t name,
    uint64_t byte_length, uint32_t alignment, loom_air_value_t* out_value);

// Declares an external function, returning the existing value when |name| was
// already declared. |name| is copied.
iree_status_t loom_air_declare_function(loom_air_module_builder_t* builder,
                                        iree_string_view_t name,
                                        loom_air_type_t function_type,
                                        loom_air_function_effects_t effects,
                                        loom_air_value_t* out_value);

//===----------------------------------------------------------------------===//
// Functions
//===----------------------------------------------------------------------===//

// Begins an exported kernel whose first parameter is the argument block at
// buffer(0). The entry block is created and placed.
iree_status_t loom_air_kernel_begin(loom_air_module_builder_t* builder,
                                    const loom_air_kernel_options_t* options,
                                    loom_air_function_builder_t* out_function);

// Begins a private function. The entry block is created and placed.
iree_status_t loom_air_function_begin(loom_air_module_builder_t* builder,
                                      iree_string_view_t name,
                                      loom_air_type_t function_type,
                                      loom_air_function_builder_t* out_function,
                                      loom_air_value_t* out_value);

// Completes a function. Every created block must be placed and terminated.
void loom_air_function_end(loom_air_function_builder_t* function);

// Returns function parameter |ordinal|.
static inline loom_air_value_t loom_air_function_parameter(
    const loom_air_function_builder_t* function, uint32_t ordinal) {
  return function->first_parameter + ordinal;
}

// Creates an unplaced block.
iree_status_t loom_air_block_create(loom_air_function_builder_t* function,
                                    loom_air_block_t* out_block);

// Places |block| next in layout and directs instructions into it. The
// preceding block must already have a terminator.
void loom_air_block_place(loom_air_function_builder_t* function,
                          loom_air_block_t block);

// Reserves a handle for a result defined later. Only phi operands may use a
// reserved handle before its definition.
loom_air_value_t loom_air_value_reserve(loom_air_function_builder_t* function);

// Instruction builders. When |inout_value| holds a reserved handle on entry
// the instruction defines it. Otherwise it must be zero and receives a new one.
// |flags| holds fast-math flags for floating-point operands and no-wrap flags
// for integer add, sub, mul and shl.
iree_status_t loom_air_build_binary(loom_air_function_builder_t* function,
                                    loom_air_binary_opcode_t opcode,
                                    loom_air_value_t lhs, loom_air_value_t rhs,
                                    uint32_t flags,
                                    loom_air_value_t* inout_value);
iree_status_t loom_air_build_fneg(loom_air_function_builder_t* function,
                                  loom_air_value_t operand,
                                  loom_air_fastmath_flags_t fastmath,
                                  loom_air_value_t* inout_value);
iree_status_t loom_air_build_cast(loom_air_function_builder_t* function,
                                  loom_air_cast_opcode_t opcode,
                                  loom_air_value_t operand,
                                  loom_air_type_t result_type,
                                  loom_air_value_t* inout_value);
iree_status_t loom_air_build_compare(loom_air_function_builder_t* function,
                                     loom_air_predicate_t predicate,
                                     loom_air_value_t lhs, loom_air_value_t rhs,
                                     loom_air_value_t* inout_value);
iree_status_t loom_air_build_select(loom_air_function_builder_t* function,
                                    loom_air_value_t condition,
                                    loom_air_value_t true_value,
                                    loom_air_value_t false_value,
                                    loom_air_value_t* inout_value);
iree_status_t loom_air_build_extract_element(
    loom_air_function_builder_t* function, loom_air_value_t vector,
    loom_air_value_t index, loom_air_value_t* inout_value);
// Computes an element address. |element_type| is the pointee of |base|.
iree_status_t loom_air_build_gep(loom_air_function_builder_t* function,
                                 loom_air_type_t element_type,
                                 loom_air_value_t base,
                                 const loom_air_value_t* indices,
                                 iree_host_size_t index_count,
                                 loom_air_value_t* inout_value);
// |alignment| is a nonzero power of two.
iree_status_t loom_air_build_load(loom_air_function_builder_t* function,
                                  loom_air_type_t type,
                                  loom_air_value_t pointer, uint32_t alignment,
                                  loom_air_value_t* inout_value);
iree_status_t loom_air_build_store(loom_air_function_builder_t* function,
                                   loom_air_value_t value,
                                   loom_air_value_t pointer,
                                   uint32_t alignment);
// Accesses |slot|, an i64 alloca. The accesses are volatile, so compilers
// cannot relate a loaded value to the one that was stored.
iree_status_t loom_air_build_slot_store(loom_air_function_builder_t* function,
                                        loom_air_value_t value,
                                        loom_air_value_t slot);
iree_status_t loom_air_build_slot_load(loom_air_function_builder_t* function,
                                       loom_air_type_t i64_type,
                                       loom_air_value_t slot,
                                       loom_air_value_t* inout_value);
// Allocates |type| in the invocation's private memory. Entry block only.
iree_status_t loom_air_build_alloca(loom_air_function_builder_t* function,
                                    loom_air_type_t type, uint32_t alignment,
                                    loom_air_value_t* inout_value);
// Calls |callee|. |inout_value| must be NULL exactly for void results.
iree_status_t loom_air_build_call(loom_air_function_builder_t* function,
                                  loom_air_type_t function_type,
                                  loom_air_value_t callee,
                                  const loom_air_value_t* arguments,
                                  iree_host_size_t argument_count,
                                  loom_air_fastmath_flags_t fastmath,
                                  loom_air_value_t* inout_value);

typedef struct loom_air_phi_incoming_t {
  // Incoming value, possibly reserved.
  loom_air_value_t value;
  // Predecessor block.
  loom_air_block_t block;
} loom_air_phi_incoming_t;

iree_status_t loom_air_build_phi(loom_air_function_builder_t* function,
                                 loom_air_type_t type,
                                 const loom_air_phi_incoming_t* incoming,
                                 iree_host_size_t incoming_count,
                                 loom_air_value_t* inout_value);

// Position of a loop phi whose backedge is not yet known.
typedef iree_host_size_t loom_air_loop_phi_t;

// Builds a loop-header phi entered with |initial| from |preheader|. Every loop
// phi must be closed before the function ends.
iree_status_t loom_air_build_loop_phi(loom_air_function_builder_t* function,
                                      loom_air_type_t type,
                                      loom_air_value_t initial,
                                      loom_air_block_t preheader,
                                      loom_air_loop_phi_t* out_phi,
                                      loom_air_value_t* inout_value);
// Supplies the value |next| carried along the backedge from |latch|.
void loom_air_loop_phi_close(loom_air_function_builder_t* function,
                             loom_air_loop_phi_t phi, loom_air_value_t next,
                             loom_air_block_t latch);

iree_status_t loom_air_build_branch(loom_air_function_builder_t* function,
                                    loom_air_block_t target);
iree_status_t loom_air_build_conditional_branch(
    loom_air_function_builder_t* function, loom_air_value_t condition,
    loom_air_block_t true_block, loom_air_block_t false_block);
iree_status_t loom_air_build_return_void(loom_air_function_builder_t* function);
iree_status_t loom_air_build_return(loom_air_function_builder_t* function,
                                    loom_air_value_t value);
iree_status_t loom_air_build_unreachable(loom_air_function_builder_t* function);

//===----------------------------------------------------------------------===//
// Serialization
//===----------------------------------------------------------------------===//

// Serializes the module as wrapped LLVM bitcode. The caller releases
// |out_bitcode| with |allocator|.
iree_status_t loom_air_module_builder_serialize(
    const loom_air_module_builder_t* builder, iree_allocator_t allocator,
    iree_byte_span_t* out_bitcode);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // LOOM_TARGET_EMIT_AIR_MODULE_BUILDER_H_

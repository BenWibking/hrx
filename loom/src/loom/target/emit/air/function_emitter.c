// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loom/target/emit/air/function_emitter.h"

#include <string.h>

#include "loom/codegen/low/descriptors.h"
#include "loom/codegen/low/function.h"
#include "loom/codegen/low/representation_binding.h"
#include "loom/codegen/low/storage_layout.h"
#include "loom/ir/local_value_domain.h"
#include "loom/ir/module.h"
#include "loom/ops/low/ops.h"
#include "loom/ops/op_defs.h"
#include "loom/target/arch/air/descriptors/descriptors.h"
#include "loom/target/artifact_diagnostics.h"
#include "loom/target/registers.h"

enum {
  // Barrier encoding ids hold memory flags below the scope.
  LOOM_AIR_BARRIER_SCOPE_SHIFT = 8,
  // Scope of a barrier between the lanes of one SIMD-group.
  LOOM_AIR_BARRIER_SCOPE_SIMDGROUP = 4,
  // Builtin encoding ids hold the builtin below the vector component.
  LOOM_AIR_BUILTIN_COMPONENT_SHIFT = 8,
  // Largest call operand list of any descriptor, with implicit arguments.
  LOOM_AIR_MAX_CALL_ARGUMENTS = 8,
  // Memory order and scope operands of atomic library calls.
  LOOM_AIR_MEMORY_ORDER_RELAXED = 0,
  LOOM_AIR_MEMORY_ORDER_SEQ_CST = 5,
  LOOM_AIR_THREAD_SCOPE_THREADGROUP = 1,
  LOOM_AIR_THREAD_SCOPE_DEVICE = 2,
  // Device and threadgroup memory, in barrier and fence operands.
  LOOM_AIR_MEMORY_FLAGS_ALL = 3,
};

typedef struct loom_air_emit_state_t {
  loom_module_t* module;
  const loom_low_descriptor_set_t* descriptor_set;
  const loom_op_t* kernel_op;
  iree_string_view_t name;
  iree_diagnostic_emitter_t diagnostic_emitter;
  iree_arena_allocator_t* arena;
  loom_air_module_builder_t* builder;
  loom_air_function_builder_t function;
  // Dense ordinals of every value in the kernel body.
  loom_local_value_domain_t value_domain;
  // Emitted value by domain ordinal. Zero before definition.
  loom_air_value_t* values;
  // Argument block offset by HAL binding ordinal.
  uint32_t* binding_offsets;
  uint32_t binding_count;
  // LLVM type by register class id.
  loom_air_type_t register_types[AIR_CORE_REG_CLASS_ID_PRIVATE_PTR + 1];
  loom_air_type_t i1_type;
  loom_air_type_t i8_type;
  loom_air_type_t i32_type;
  loom_air_type_t i64_type;
  // Workgroup reservations emitted so far, naming their globals.
  uint32_t threadgroup_global_count;
  // Private i64 variables that loop results pass through.
  loom_air_value_t* loop_result_slots;
  // Number of enclosing loops.
  uint32_t loop_depth;
  // Private i64 variable through which compare-exchange calls return the value
  // they observed. Zero when the kernel has none.
  loom_air_value_t observed_slot;
  // Accesses to device memory must be coherent across threadgroups.
  bool device_coherent;
  // The current block already ends in unreachable.
  bool terminated;
  // False after a diagnostic rejected the kernel.
  bool accepted;
} loom_air_emit_state_t;

static iree_status_t loom_air_emit_low_op(loom_air_emit_state_t* state,
                                          const loom_op_t* op);

static iree_status_t loom_air_emit_reject(loom_air_emit_state_t* state,
                                          const loom_op_t* op,
                                          iree_string_view_t constraint) {
  state->accepted = false;
  return loom_target_artifact_emit_requirement(state->diagnostic_emitter, op,
                                               IREE_SV("AIR"), constraint);
}

// Returns the storage for the emitted value of |value_id|.
static loom_air_value_t* loom_air_emit_slot(const loom_air_emit_state_t* state,
                                            loom_value_id_t value_id) {
  return &state->values[loom_local_value_domain_ordinal(&state->value_domain,
                                                        value_id)];
}

static loom_air_value_t loom_air_emit_lookup(const loom_air_emit_state_t* state,
                                             loom_value_id_t value_id) {
  const loom_air_value_t value = *loom_air_emit_slot(state, value_id);
  IREE_ASSERT_NE(value, 0u, "Low verification orders definitions before uses");
  return value;
}

static uint16_t loom_air_emit_register_class(const loom_air_emit_state_t* state,
                                             loom_value_id_t value_id) {
  return loom_low_register_type_class_id(
      loom_module_value_type(state->module, value_id));
}

static loom_air_type_t loom_air_emit_value_type(
    const loom_air_emit_state_t* state, loom_value_id_t value_id) {
  return state->register_types[loom_air_emit_register_class(state, value_id)];
}

static iree_status_t loom_air_emit_integer(loom_air_emit_state_t* state,
                                           loom_air_type_t type, int64_t value,
                                           loom_air_value_t* out_value) {
  return loom_air_constant_integer(state->builder, type, value, out_value);
}

//===----------------------------------------------------------------------===//
// Descriptor packets
//===----------------------------------------------------------------------===//

// Returns the packet's only immediate, or zero when it is defaulted.
static int64_t loom_air_emit_immediate(
    const loom_low_descriptor_packet_t* packet) {
  const loom_named_attr_slice_t attrs =
      loom_low_descriptor_packet_attrs(packet->op, packet->kind);
  return attrs.count != 0 ? attrs.entries[0].value.i64 : 0;
}

// Loom and LLVM agree on every fast-math bit but reassociation.
static loom_air_fastmath_flags_t loom_air_emit_fastmath(int64_t source_flags) {
  const uint32_t flags = (uint32_t)source_flags;
  return (flags & 0x7Eu) | ((flags & 1u) ? LOOM_AIR_FASTMATH_FLAG_REASSOC : 0u);
}

static uint32_t loom_air_emit_nowrap(int64_t source_flags) {
  return ((source_flags & 1) ? LOOM_AIR_NOWRAP_FLAG_SIGNED : 0u) |
         ((source_flags & 2) ? LOOM_AIR_NOWRAP_FLAG_UNSIGNED : 0u);
}

// Calls the library function |name|. |out_value| is NULL for void results.
static iree_status_t loom_air_emit_library_call(
    loom_air_emit_state_t* state, iree_string_view_t name,
    loom_air_function_effects_t effects, loom_air_type_t result_type,
    const loom_air_type_t* types, const loom_air_value_t* arguments,
    iree_host_size_t count, loom_air_value_t* out_value) {
  loom_air_type_t function_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_function(state->builder, result_type,
                                              types, count, &function_type));
  loom_air_value_t callee = 0;
  IREE_RETURN_IF_ERROR(loom_air_declare_function(
      state->builder, name, function_type, effects, &callee));
  return loom_air_build_call(&state->function, function_type, callee, arguments,
                             count, LOOM_AIR_FASTMATH_FLAG_NONE, out_value);
}

static iree_status_t loom_air_emit_call(
    loom_air_emit_state_t* state, const loom_low_descriptor_packet_t* packet,
    loom_air_function_effects_t effects, bool zero_is_defined,
    loom_air_value_t* out_value) {
  const loom_op_t* op = packet->op;
  const loom_value_id_t* operands = loom_op_const_operands(op);
  IREE_ASSERT_LT(op->operand_count, LOOM_AIR_MAX_CALL_ARGUMENTS);
  loom_air_type_t types[LOOM_AIR_MAX_CALL_ARGUMENTS];
  loom_air_value_t arguments[LOOM_AIR_MAX_CALL_ARGUMENTS];
  iree_host_size_t count = 0;
  for (; count < op->operand_count; ++count) {
    types[count] = loom_air_emit_value_type(state, operands[count]);
    arguments[count] = loom_air_emit_lookup(state, operands[count]);
  }
  if (zero_is_defined) {
    types[count] = state->i1_type;
    IREE_RETURN_IF_ERROR(
        loom_air_emit_integer(state, state->i1_type, 0, &arguments[count++]));
  }
  return loom_air_emit_library_call(
      state,
      loom_low_descriptor_set_string(state->descriptor_set,
                                     packet->descriptor->mnemonic_string_ref),
      effects, loom_air_emit_value_type(state, loom_op_const_results(op)[0]),
      types, arguments, count, out_value);
}

// Synchronizes |scope| and makes the memory named by |memory_flags| visible.
static iree_status_t loom_air_emit_barrier(loom_air_emit_state_t* state,
                                           uint32_t scope,
                                           uint32_t memory_flags) {
  loom_air_value_t arguments[2] = {0};
  IREE_RETURN_IF_ERROR(loom_air_emit_integer(state, state->i32_type,
                                             memory_flags, &arguments[0]));
  IREE_RETURN_IF_ERROR(
      loom_air_emit_integer(state, state->i32_type, scope, &arguments[1]));
  const loom_air_type_t types[2] = {state->i32_type, state->i32_type};
  loom_air_type_t void_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_void(state->builder, &void_type));
  return loom_air_emit_library_call(state,
                                    scope == LOOM_AIR_BARRIER_SCOPE_SIMDGROUP
                                        ? IREE_SV("air.simdgroup.barrier")
                                        : IREE_SV("air.wg.barrier"),
                                    LOOM_AIR_FUNCTION_EFFECTS_CONVERGENT,
                                    void_type, types, arguments,
                                    IREE_ARRAYSIZE(arguments), NULL);
}

static iree_status_t loom_air_emit_builtin(
    loom_air_emit_state_t* state, const loom_low_descriptor_packet_t* packet,
    loom_air_value_t* out_value) {
  const uint32_t encoding = (uint32_t)packet->descriptor->encoding_id;
  const uint32_t builtin =
      encoding & ((1u << LOOM_AIR_BUILTIN_COMPONENT_SHIFT) - 1);
  const loom_air_value_t parameter = state->function.builtins[builtin];
  if (builtin >= LOOM_AIR_KERNEL_BUILTIN_SIMDGROUP_LANE) {
    *out_value = parameter;
    return iree_ok_status();
  }
  loom_air_value_t component = 0;
  IREE_RETURN_IF_ERROR(loom_air_emit_integer(
      state, state->i32_type, encoding >> LOOM_AIR_BUILTIN_COMPONENT_SHIFT,
      &component));
  return loom_air_build_extract_element(&state->function, parameter, component,
                                        out_value);
}

static loom_air_address_space_t loom_air_emit_pointer_space(
    const loom_air_emit_state_t* state, loom_value_id_t pointer_id) {
  switch (loom_air_emit_register_class(state, pointer_id)) {
    case AIR_CORE_REG_CLASS_ID_THREADGROUP_PTR:
      return LOOM_AIR_ADDRESS_SPACE_THREADGROUP;
    case AIR_CORE_REG_CLASS_ID_PRIVATE_PTR:
      return LOOM_AIR_ADDRESS_SPACE_PRIVATE;
    default:
      return LOOM_AIR_ADDRESS_SPACE_DEVICE;
  }
}

// Byte length of the scalar held by |value_id|.
static uint32_t loom_air_emit_scalar_byte_length(
    const loom_air_emit_state_t* state, loom_value_id_t value_id) {
  switch (loom_air_emit_register_class(state, value_id)) {
    case AIR_CORE_REG_CLASS_ID_I1:
    case AIR_CORE_REG_CLASS_ID_I8:
      return 1;
    case AIR_CORE_REG_CLASS_ID_I16:
    case AIR_CORE_REG_CLASS_ID_F16:
      return 2;
    case AIR_CORE_REG_CLASS_ID_I32:
    case AIR_CORE_REG_CLASS_ID_F32:
      return 4;
    default:
      return 8;
  }
}

// Integer type holding the bit pattern of the float |value_id|.
static loom_air_type_t loom_air_emit_float_bits_type(
    const loom_air_emit_state_t* state, loom_value_id_t value_id) {
  return loom_air_emit_register_class(state, value_id) ==
                 AIR_CORE_REG_CLASS_ID_F16
             ? state->register_types[AIR_CORE_REG_CLASS_ID_I16]
             : state->i32_type;
}

static iree_status_t loom_air_emit_typed_pointer(
    loom_air_emit_state_t* state, loom_value_id_t pointer_id,
    loom_value_id_t payload_id, loom_air_value_t* out_pointer) {
  loom_air_type_t pointer_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_pointer(
      state->builder, loom_air_emit_value_type(state, payload_id),
      loom_air_emit_pointer_space(state, pointer_id), &pointer_type));
  return loom_air_build_cast(&state->function, LOOM_AIR_CAST_BITCAST,
                             loom_air_emit_lookup(state, pointer_id),
                             pointer_type, out_pointer);
}

static bool loom_air_emit_is_coherent(const loom_air_emit_state_t* state,
                                      loom_value_id_t pointer_id) {
  return state->device_coherent &&
         loom_air_emit_pointer_space(state, pointer_id) ==
             LOOM_AIR_ADDRESS_SPACE_DEVICE;
}

// Loads or stores the scalar |payload_id| so that threads of other threadgroups
// can observe it. Device memory is otherwise coherent within one threadgroup
// only, and fences do not order what is not coherent.
static iree_status_t loom_air_emit_coherent_access(
    loom_air_emit_state_t* state, loom_value_id_t payload_id,
    loom_air_value_t pointer, loom_air_value_t value,
    loom_air_value_t* out_value) {
  static const iree_string_view_t kLoads[] = {
      [AIR_CORE_REG_CLASS_ID_I8] = IREE_SVL("air.load.device_coherent.i8.p1i8"),
      [AIR_CORE_REG_CLASS_ID_I16] =
          IREE_SVL("air.load.device_coherent.i16.p1i16"),
      [AIR_CORE_REG_CLASS_ID_I32] =
          IREE_SVL("air.load.device_coherent.i32.p1i32"),
      [AIR_CORE_REG_CLASS_ID_I64] =
          IREE_SVL("air.load.device_coherent.i64.p1i64"),
      [AIR_CORE_REG_CLASS_ID_F16] =
          IREE_SVL("air.load.device_coherent.f16.p1f16"),
      [AIR_CORE_REG_CLASS_ID_F32] =
          IREE_SVL("air.load.device_coherent.f32.p1f32"),
  };
  static const iree_string_view_t kStores[] = {
      [AIR_CORE_REG_CLASS_ID_I8] =
          IREE_SVL("air.store.device_coherent.i8.p1i8"),
      [AIR_CORE_REG_CLASS_ID_I16] =
          IREE_SVL("air.store.device_coherent.i16.p1i16"),
      [AIR_CORE_REG_CLASS_ID_I32] =
          IREE_SVL("air.store.device_coherent.i32.p1i32"),
      [AIR_CORE_REG_CLASS_ID_I64] =
          IREE_SVL("air.store.device_coherent.i64.p1i64"),
      [AIR_CORE_REG_CLASS_ID_F16] =
          IREE_SVL("air.store.device_coherent.f16.p1f16"),
      [AIR_CORE_REG_CLASS_ID_F32] =
          IREE_SVL("air.store.device_coherent.f32.p1f32"),
  };
  const uint16_t register_class =
      loom_air_emit_register_class(state, payload_id);
  const loom_air_type_t payload_type = state->register_types[register_class];
  loom_air_type_t pointer_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_pointer(state->builder, payload_type,
                                             LOOM_AIR_ADDRESS_SPACE_DEVICE,
                                             &pointer_type));
  if (out_value != NULL) {
    return loom_air_emit_library_call(
        state, kLoads[register_class], LOOM_AIR_FUNCTION_EFFECTS_MEMORY,
        payload_type, &pointer_type, &pointer, 1, out_value);
  }
  loom_air_type_t void_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_void(state->builder, &void_type));
  const loom_air_type_t types[] = {payload_type, pointer_type};
  const loom_air_value_t arguments[] = {value, pointer};
  return loom_air_emit_library_call(
      state, kStores[register_class], LOOM_AIR_FUNCTION_EFFECTS_MEMORY,
      void_type, types, arguments, IREE_ARRAYSIZE(arguments), NULL);
}

// Calls the atomic library function of |packet|, whose first operand is the
// address. A compare-exchange passes its second operand in memory instead,
// through the pointer |expected|, which is zero for other calls.
static iree_status_t loom_air_emit_atomic_call(
    loom_air_emit_state_t* state, const loom_low_descriptor_packet_t* packet,
    loom_air_value_t pointer, loom_air_value_t expected,
    loom_air_value_t* out_value) {
  const loom_op_t* op = packet->op;
  const loom_value_id_t* operands = loom_op_const_operands(op);
  const loom_air_address_space_t space =
      loom_air_emit_pointer_space(state, operands[0]);
  loom_air_type_t types[LOOM_AIR_MAX_CALL_ARGUMENTS];
  loom_air_value_t arguments[LOOM_AIR_MAX_CALL_ARGUMENTS];
  const loom_air_type_t payload_type = loom_air_emit_value_type(
      state, op->result_count ? loom_op_const_results(op)[0] : operands[1]);
  IREE_RETURN_IF_ERROR(
      loom_air_type_pointer(state->builder, payload_type, space, &types[0]));
  arguments[0] = pointer;
  iree_host_size_t count = 1;
  for (uint16_t i = 1; i < op->operand_count; ++i, ++count) {
    types[count] = loom_air_emit_value_type(state, operands[i]);
    arguments[count] = loom_air_emit_lookup(state, operands[i]);
  }
  // Every call takes an order, a scope and whether the access is volatile. AIR
  // 2.9 adds memory flags; loading a 2.8 module that passes them crashes the
  // compiler service.
  uint32_t order_count = 1;
  if (expected != 0) {
    IREE_RETURN_IF_ERROR(loom_air_type_pointer(state->builder, payload_type,
                                               LOOM_AIR_ADDRESS_SPACE_PRIVATE,
                                               &types[1]));
    arguments[1] = expected;
    // One for success and one for failure.
    order_count = 2;
  }
  IREE_ASSERT_LE(count + order_count + 2, LOOM_AIR_MAX_CALL_ARGUMENTS);
  for (uint32_t i = 0; i < order_count; ++i, ++count) {
    types[count] = state->i32_type;
    IREE_RETURN_IF_ERROR(loom_air_emit_integer(state, state->i32_type,
                                               LOOM_AIR_MEMORY_ORDER_RELAXED,
                                               &arguments[count]));
  }
  types[count] = state->i32_type;
  IREE_RETURN_IF_ERROR(
      loom_air_emit_integer(state, state->i32_type,
                            space == LOOM_AIR_ADDRESS_SPACE_THREADGROUP
                                ? LOOM_AIR_THREAD_SCOPE_THREADGROUP
                                : LOOM_AIR_THREAD_SCOPE_DEVICE,
                            &arguments[count++]));
  types[count] = state->i1_type;
  IREE_RETURN_IF_ERROR(
      loom_air_emit_integer(state, state->i1_type, 1, &arguments[count++]));
  loom_air_type_t result_type = payload_type;
  if (out_value == NULL) {
    IREE_RETURN_IF_ERROR(loom_air_type_void(state->builder, &result_type));
  }
  return loom_air_emit_library_call(
      state,
      loom_low_descriptor_set_string(state->descriptor_set,
                                     packet->descriptor->mnemonic_string_ref),
      LOOM_AIR_FUNCTION_EFFECTS_MEMORY, result_type, types, arguments, count,
      out_value);
}

// Emits a strong compare-exchange. The library call is weak: it may fail even
// though it observes the expected value, which is then tried again. It returns
// the expected value exactly when it exchanged, and otherwise replaces the
// expected value in memory with the one it observed.
static iree_status_t loom_air_emit_compare_exchange(
    loom_air_emit_state_t* state, const loom_low_descriptor_packet_t* packet,
    loom_air_value_t pointer, loom_air_value_t* out_observed) {
  loom_air_function_builder_t* function = &state->function;
  const loom_value_id_t expected_id = loom_op_const_operands(packet->op)[1];
  const loom_air_value_t expected = loom_air_emit_lookup(state, expected_id);
  const loom_air_type_t type = loom_air_emit_value_type(state, expected_id);
  loom_air_type_t pointer_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_pointer(
      state->builder, type, LOOM_AIR_ADDRESS_SPACE_PRIVATE, &pointer_type));
  loom_air_value_t wide_expected = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_cast(
      function, LOOM_AIR_CAST_ZEXT, expected, state->i64_type, &wide_expected));
  IREE_RETURN_IF_ERROR(
      loom_air_build_slot_store(function, wide_expected, state->observed_slot));
  // The value occupies the low half of the slot.
  loom_air_value_t slot = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_cast(function, LOOM_AIR_CAST_BITCAST,
                                           state->observed_slot, pointer_type,
                                           &slot));
  loom_air_block_t retry_block = 0;
  loom_air_block_t done_block = 0;
  IREE_RETURN_IF_ERROR(loom_air_block_create(function, &retry_block));
  IREE_RETURN_IF_ERROR(loom_air_block_create(function, &done_block));
  IREE_RETURN_IF_ERROR(loom_air_build_branch(function, retry_block));

  loom_air_block_place(function, retry_block);
  loom_air_value_t returned = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_emit_atomic_call(state, packet, pointer, slot, &returned));
  loom_air_value_t wide_observed = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_slot_load(
      function, state->i64_type, state->observed_slot, &wide_observed));
  loom_air_value_t failed = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_compare(
      function, LOOM_AIR_PREDICATE_ICMP_NE, returned, expected, &failed));
  loom_air_value_t unchanged = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_build_compare(function, LOOM_AIR_PREDICATE_ICMP_EQ,
                             wide_observed, wide_expected, &unchanged));
  loom_air_value_t retry = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_binary(function, LOOM_AIR_BINARY_AND,
                                             failed, unchanged, 0, &retry));
  IREE_RETURN_IF_ERROR(loom_air_build_conditional_branch(
      function, retry, retry_block, done_block));

  // Read again, as for any value used after a loop.
  loom_air_block_place(function, done_block);
  loom_air_value_t wide_result = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_slot_load(
      function, state->i64_type, state->observed_slot, &wide_result));
  return loom_air_build_cast(function, LOOM_AIR_CAST_TRUNC, wide_result, type,
                             out_observed);
}

static iree_status_t loom_air_emit_fence(loom_air_emit_state_t* state,
                                         int64_t scope) {
  const int64_t values[] = {LOOM_AIR_MEMORY_FLAGS_ALL,
                            LOOM_AIR_MEMORY_ORDER_SEQ_CST, scope};
  loom_air_type_t types[IREE_ARRAYSIZE(values)];
  loom_air_value_t arguments[IREE_ARRAYSIZE(values)];
  for (iree_host_size_t i = 0; i < IREE_ARRAYSIZE(values); ++i) {
    types[i] = state->i32_type;
    arguments[i] = 0;
    IREE_RETURN_IF_ERROR(loom_air_emit_integer(state, state->i32_type,
                                               values[i], &arguments[i]));
  }
  loom_air_type_t void_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_void(state->builder, &void_type));
  return loom_air_emit_library_call(
      state, IREE_SV("air.atomic.fence"), LOOM_AIR_FUNCTION_EFFECTS_MEMORY,
      void_type, types, arguments, IREE_ARRAYSIZE(values), NULL);
}

static iree_status_t loom_air_emit_packet(
    loom_air_emit_state_t* state, const loom_low_descriptor_packet_t* packet) {
  const loom_op_t* op = packet->op;
  const uint16_t format =
      loom_low_descriptor_layout(state->descriptor_set, packet->descriptor)
          ->encoding_format_id;
  const uint32_t encoding = (uint32_t)packet->descriptor->encoding_id;
  const loom_value_id_t* operand_ids = loom_op_const_operands(op);
  loom_air_function_builder_t* function = &state->function;
  loom_air_value_t operands[3] = {0};
  for (uint16_t i = 0; i < op->operand_count; ++i) {
    operands[i] = loom_air_emit_lookup(state, operand_ids[i]);
  }
  const loom_value_id_t result_id =
      op->result_count ? loom_op_const_results(op)[0] : LOOM_VALUE_ID_INVALID;
  loom_air_value_t result = 0;
  iree_status_t status = iree_ok_status();
  switch (format) {
    case AIR_CORE_FORMAT_BINARY:
      status = loom_air_build_binary(function, encoding, operands[0],
                                     operands[1], 0, &result);
      break;
    case AIR_CORE_FORMAT_OVERFLOW_BINARY:
      status = loom_air_build_binary(
          function, encoding, operands[0], operands[1],
          loom_air_emit_nowrap(loom_air_emit_immediate(packet)), &result);
      break;
    case AIR_CORE_FORMAT_FLOAT_BINARY:
      status = loom_air_build_binary(
          function, encoding, operands[0], operands[1],
          loom_air_emit_fastmath(loom_air_emit_immediate(packet)), &result);
      break;
    case AIR_CORE_FORMAT_FLOAT_NEGATE:
      status = loom_air_build_fneg(function, operands[0],
                                   LOOM_AIR_FASTMATH_FLAG_NONE, &result);
      break;
    case AIR_CORE_FORMAT_CAST:
      status = loom_air_build_cast(function, encoding, operands[0],
                                   loom_air_emit_value_type(state, result_id),
                                   &result);
      break;
    case AIR_CORE_FORMAT_COMPARE:
      status = loom_air_build_compare(function, encoding, operands[0],
                                      operands[1], &result);
      break;
    case AIR_CORE_FORMAT_SELECT:
      status = loom_air_build_select(function, operands[0], operands[1],
                                     operands[2], &result);
      break;
    case AIR_CORE_FORMAT_INTEGER_CONSTANT:
      status = loom_air_emit_integer(state,
                                     loom_air_emit_value_type(state, result_id),
                                     loom_air_emit_immediate(packet), &result);
      break;
    case AIR_CORE_FORMAT_FLOAT_CONSTANT:
      status = loom_air_constant_float(
          state->builder, loom_air_emit_value_type(state, result_id),
          (uint32_t)loom_air_emit_immediate(packet), &result);
      break;
    case AIR_CORE_FORMAT_CALL:
      status = loom_air_emit_call(state, packet, LOOM_AIR_FUNCTION_EFFECTS_NONE,
                                  /*zero_is_defined=*/false, &result);
      break;
    case AIR_CORE_FORMAT_CALL_ZERO_DEFINED:
      status = loom_air_emit_call(state, packet, LOOM_AIR_FUNCTION_EFFECTS_NONE,
                                  /*zero_is_defined=*/true, &result);
      break;
    case AIR_CORE_FORMAT_BARRIER:
      return loom_air_emit_barrier(
          state, encoding >> LOOM_AIR_BARRIER_SCOPE_SHIFT,
          encoding & ((1u << LOOM_AIR_BARRIER_SCOPE_SHIFT) - 1));
    case AIR_CORE_FORMAT_CONVERGENT_CALL:
      status = loom_air_emit_call(state, packet,
                                  LOOM_AIR_FUNCTION_EFFECTS_CONVERGENT,
                                  /*zero_is_defined=*/false, &result);
      break;
    case AIR_CORE_FORMAT_BUILTIN:
      status = loom_air_emit_builtin(state, packet, &result);
      break;
    case AIR_CORE_FORMAT_ADDRESS:
      status = loom_air_build_gep(function, state->i8_type, operands[0],
                                  &operands[1], 1, &result);
      break;
    case AIR_CORE_FORMAT_LOAD: {
      loom_air_value_t pointer = 0;
      IREE_RETURN_IF_ERROR(loom_air_emit_typed_pointer(state, operand_ids[0],
                                                       result_id, &pointer));
      if (loom_air_emit_is_coherent(state, operand_ids[0])) {
        status = loom_air_emit_coherent_access(state, result_id, pointer,
                                               /*value=*/0, &result);
        break;
      }
      status = loom_air_build_load(
          function, loom_air_emit_value_type(state, result_id), pointer,
          loom_air_emit_scalar_byte_length(state, result_id), &result);
      break;
    }
    case AIR_CORE_FORMAT_STORE: {
      loom_air_value_t pointer = 0;
      IREE_RETURN_IF_ERROR(loom_air_emit_typed_pointer(
          state, operand_ids[0], operand_ids[1], &pointer));
      if (loom_air_emit_is_coherent(state, operand_ids[0])) {
        return loom_air_emit_coherent_access(state, operand_ids[1], pointer,
                                             operands[1], /*out_value=*/NULL);
      }
      return loom_air_build_store(
          function, operands[1], pointer,
          loom_air_emit_scalar_byte_length(state, operand_ids[1]));
    }
    case AIR_CORE_FORMAT_ATOMIC: {
      const bool has_result = op->result_count != 0;
      loom_air_value_t pointer = 0;
      IREE_RETURN_IF_ERROR(loom_air_emit_typed_pointer(
          state, operand_ids[0], has_result ? result_id : operand_ids[1],
          &pointer));
      status = loom_air_emit_atomic_call(state, packet, pointer, /*expected=*/0,
                                         has_result ? &result : NULL);
      if (!has_result) {
        return status;
      }
      break;
    }
    case AIR_CORE_FORMAT_ATOMIC_COMPARE_EXCHANGE: {
      loom_air_value_t pointer = 0;
      IREE_RETURN_IF_ERROR(loom_air_emit_typed_pointer(state, operand_ids[0],
                                                       result_id, &pointer));
      status = loom_air_emit_compare_exchange(state, packet, pointer, &result);
      break;
    }
    case AIR_CORE_FORMAT_FENCE:
      return loom_air_emit_fence(state, loom_air_emit_immediate(packet));
    case AIR_CORE_FORMAT_COPY:
      result = operands[0];
      break;
    default:
      IREE_CHECK_UNREACHABLE("verified AIR descriptor format");
      break;
  }
  IREE_RETURN_IF_ERROR(status);
  *loom_air_emit_slot(state, result_id) = result;
  return iree_ok_status();
}

//===----------------------------------------------------------------------===//
// Control flow
//===----------------------------------------------------------------------===//

// Emits a region's operations up to its terminator, which is returned. NULL is
// returned when control does not reach the end of the region.
static iree_status_t loom_air_emit_region(loom_air_emit_state_t* state,
                                          const loom_region_t* region,
                                          const loom_op_t** out_terminator) {
  *out_terminator = NULL;
  const loom_block_t* block = loom_region_const_entry_block(region);
  for (const loom_op_t* op = block->first_op; op != NULL; op = op->next_op) {
    if (loom_low_scf_yield_isa(op) || loom_low_scf_condition_isa(op) ||
        loom_low_return_isa(op)) {
      *out_terminator = op;
      return iree_ok_status();
    }
    IREE_RETURN_IF_ERROR(loom_air_emit_low_op(state, op));
    if (!state->accepted || state->terminated) {
      return iree_ok_status();
    }
  }
  return iree_ok_status();
}

// Returns true when |region| or a region nested in it synchronizes lanes.
static bool loom_air_region_is_convergent(
    const loom_low_descriptor_set_t* descriptor_set,
    const loom_region_t* region) {
  const loom_block_t* block = loom_region_const_entry_block(region);
  for (const loom_op_t* op = block->first_op; op != NULL; op = op->next_op) {
    loom_region_t** regions = loom_op_regions(op);
    for (uint8_t i = 0; i < op->region_count; ++i) {
      if (regions[i] != NULL &&
          loom_air_region_is_convergent(descriptor_set, regions[i])) {
        return true;
      }
    }
    loom_low_descriptor_packet_t packet = {0};
    loom_low_descriptor_packet_initialize(descriptor_set, op, &packet);
    if (packet.kind != LOOM_LOW_DESCRIPTOR_PACKET_NONE) {
      const uint16_t format =
          loom_low_descriptor_layout(descriptor_set, packet.descriptor)
              ->encoding_format_id;
      if (format == AIR_CORE_FORMAT_CONVERGENT_CALL ||
          format == AIR_CORE_FORMAT_BARRIER) {
        return true;
      }
    }
  }
  return false;
}

static iree_status_t loom_air_emit_exit(loom_air_emit_state_t* state,
                                        const loom_op_t* op) {
  loom_air_function_builder_t* function = &state->function;
  const loom_region_t* body = loom_low_func_exit_body(op);
  const loom_air_value_t condition =
      loom_air_emit_lookup(state, loom_low_func_exit_condition(op));
  loom_air_block_t exit_block = 0;
  loom_air_block_t continue_block = 0;
  IREE_RETURN_IF_ERROR(loom_air_block_create(function, &exit_block));
  IREE_RETURN_IF_ERROR(loom_air_block_create(function, &continue_block));
  // A block that cannot reach the loop's backedge is not part of the loop, and
  // Apple's compiler runs such blocks only after every lane has left it.
  // Synchronization among the exiting lanes must therefore happen in a block
  // that rejoins the loop, which they then leave on the same condition. The
  // barrier at the join keeps optimizers from threading the first branch
  // through the second, since that would duplicate a convergent operation.
  const bool rejoins =
      state->loop_depth != 0 &&
      loom_air_region_is_convergent(state->descriptor_set, body);
  loom_air_block_t body_block = exit_block;
  if (rejoins) {
    IREE_RETURN_IF_ERROR(loom_air_block_create(function, &body_block));
  }
  loom_air_block_t join_block = continue_block;
  if (rejoins) {
    IREE_RETURN_IF_ERROR(loom_air_block_create(function, &join_block));
  }
  IREE_RETURN_IF_ERROR(loom_air_build_conditional_branch(
      function, condition, body_block, join_block));
  loom_air_block_place(function, body_block);
  const loom_op_t* terminator = NULL;
  IREE_RETURN_IF_ERROR(loom_air_emit_region(state, body, &terminator));
  if (!state->accepted) {
    return iree_ok_status();
  }
  const bool returns = !state->terminated;
  state->terminated = false;
  if (rejoins) {
    if (returns) {
      IREE_RETURN_IF_ERROR(loom_air_build_branch(function, join_block));
    }
    loom_air_block_place(function, join_block);
    IREE_RETURN_IF_ERROR(loom_air_emit_barrier(
        state, LOOM_AIR_BARRIER_SCOPE_SIMDGROUP, /*memory_flags=*/0));
    IREE_RETURN_IF_ERROR(loom_air_build_conditional_branch(
        function, condition, exit_block, continue_block));
    loom_air_block_place(function, exit_block);
  }
  if (rejoins || returns) {
    IREE_RETURN_IF_ERROR(loom_air_build_return_void(function));
  }
  loom_air_block_place(function, continue_block);
  return iree_ok_status();
}

static iree_status_t loom_air_emit_if(loom_air_emit_state_t* state,
                                      const loom_op_t* op) {
  loom_air_function_builder_t* function = &state->function;
  const loom_region_t* regions[2] = {loom_low_scf_if_then_region(op),
                                     loom_low_scf_if_else_region(op)};
  const loom_value_slice_t results = loom_low_scf_if_results(op);
  const loom_air_value_t condition =
      loom_air_emit_lookup(state, loom_low_scf_if_condition(op));
  loom_air_block_t blocks[2] = {0};
  loom_air_block_t merge_block = 0;
  IREE_RETURN_IF_ERROR(loom_air_block_create(function, &blocks[0]));
  if (regions[1] != NULL) {
    IREE_RETURN_IF_ERROR(loom_air_block_create(function, &blocks[1]));
  }
  IREE_RETURN_IF_ERROR(loom_air_block_create(function, &merge_block));
  IREE_RETURN_IF_ERROR(loom_air_build_conditional_branch(
      function, condition, blocks[0],
      regions[1] != NULL ? blocks[1] : merge_block));

  // Arms reaching the merge, with their yields and final blocks.
  const loom_op_t* yields[2] = {NULL, NULL};
  loom_air_block_t predecessors[2] = {0};
  iree_host_size_t predecessor_count = 0;
  for (iree_host_size_t i = 0; i < 2 && regions[i] != NULL; ++i) {
    loom_air_block_place(function, blocks[i]);
    const loom_op_t* terminator = NULL;
    IREE_RETURN_IF_ERROR(loom_air_emit_region(state, regions[i], &terminator));
    if (!state->accepted) {
      return iree_ok_status();
    }
    if (state->terminated) {
      state->terminated = false;
      continue;
    }
    yields[predecessor_count] = terminator;
    predecessors[predecessor_count++] = function->current_block;
    IREE_RETURN_IF_ERROR(loom_air_build_branch(function, merge_block));
  }

  loom_air_block_place(function, merge_block);
  if (predecessor_count == 0 && regions[1] != NULL) {
    state->terminated = true;
    return loom_air_build_unreachable(function);
  }
  for (uint16_t i = 0; i < results.count; ++i) {
    loom_air_phi_incoming_t incoming[2];
    for (iree_host_size_t j = 0; j < predecessor_count; ++j) {
      incoming[j] = (loom_air_phi_incoming_t){
          .value = loom_air_emit_lookup(
              state, loom_low_scf_yield_values(yields[j]).values[i]),
          .block = predecessors[j],
      };
    }
    IREE_RETURN_IF_ERROR(loom_air_build_phi(
        function, loom_air_emit_value_type(state, results.values[i]), incoming,
        predecessor_count, loom_air_emit_slot(state, results.values[i])));
  }
  return iree_ok_status();
}

// Boolean values of a loop packed into i32 words. Apple's compiler loses values
// when a loop moves i1 state between its carried variables, whether they are
// carried as i1 or widened one by one. A single word has nothing to move.
typedef struct loom_air_loop_flags_t {
  uint16_t word_count;
  loom_air_value_t* words;
} loom_air_loop_flags_t;

// Header phis of one loop.
typedef struct loom_air_loop_values_t {
  // Phis of the values that are not booleans, by ordinal. Entries of booleans
  // are unused.
  loom_air_loop_phi_t* phis;
  // Phis of the words of packed booleans.
  loom_air_loop_phi_t* flag_phis;
  uint16_t count;
  // Induction variable and its phi, for loops that have one.
  loom_air_loop_phi_t iv_phi;
  loom_air_value_t iv;
} loom_air_loop_values_t;

// Packs the booleans among |values| in the current block.
static iree_status_t loom_air_loop_flags_pack(
    loom_air_emit_state_t* state, loom_value_slice_t values,
    loom_air_loop_flags_t* out_flags) {
  loom_air_function_builder_t* function = &state->function;
  *out_flags = (loom_air_loop_flags_t){0};
  uint32_t flag_count = 0;
  for (uint16_t i = 0; i < values.count; ++i) {
    if (loom_air_emit_value_type(state, values.values[i]) == state->i1_type) {
      ++flag_count;
    }
  }
  if (flag_count == 0) {
    return iree_ok_status();
  }
  out_flags->word_count = (uint16_t)((flag_count + 31) / 32);
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
      state->arena, out_flags->word_count, sizeof(*out_flags->words),
      (void**)&out_flags->words));
  loom_air_value_t zero = 0;
  IREE_RETURN_IF_ERROR(loom_air_emit_integer(state, state->i32_type, 0, &zero));
  uint32_t flag = 0;
  for (uint16_t i = 0; i < values.count; ++i) {
    if (loom_air_emit_value_type(state, values.values[i]) != state->i1_type) {
      continue;
    }
    loom_air_value_t mask = 0;
    IREE_RETURN_IF_ERROR(loom_air_emit_integer(
        state, state->i32_type, (int32_t)(UINT32_C(1) << (flag % 32)), &mask));
    loom_air_value_t bit = 0;
    IREE_RETURN_IF_ERROR(loom_air_build_select(
        function, loom_air_emit_lookup(state, values.values[i]), mask, zero,
        &bit));
    loom_air_value_t* word = &out_flags->words[flag / 32];
    if (flag % 32 == 0) {
      *word = bit;
    } else {
      loom_air_value_t merged = 0;
      IREE_RETURN_IF_ERROR(loom_air_build_binary(function, LOOM_AIR_BINARY_OR,
                                                 *word, bit, 0, &merged));
      *word = merged;
    }
    ++flag;
  }
  return iree_ok_status();
}

// Defines the booleans among |value_ids| from |words| in the current block.
static iree_status_t loom_air_loop_flags_unpack(
    loom_air_emit_state_t* state, const loom_air_value_t* words,
    const loom_value_id_t* value_ids, uint16_t count) {
  loom_air_function_builder_t* function = &state->function;
  uint32_t flag = 0;
  for (uint16_t i = 0; i < count; ++i) {
    if (loom_air_emit_value_type(state, value_ids[i]) != state->i1_type) {
      continue;
    }
    loom_air_value_t zero = 0;
    IREE_RETURN_IF_ERROR(
        loom_air_emit_integer(state, state->i32_type, 0, &zero));
    loom_air_value_t mask = 0;
    IREE_RETURN_IF_ERROR(loom_air_emit_integer(
        state, state->i32_type, (int32_t)(UINT32_C(1) << (flag % 32)), &mask));
    loom_air_value_t bit = 0;
    IREE_RETURN_IF_ERROR(loom_air_build_binary(
        function, LOOM_AIR_BINARY_AND, words[flag / 32], mask, 0, &bit));
    loom_air_value_t value = 0;
    IREE_RETURN_IF_ERROR(loom_air_build_compare(
        function, LOOM_AIR_PREDICATE_ICMP_NE, bit, zero, &value));
    *loom_air_emit_slot(state, value_ids[i]) = value;
    ++flag;
  }
  return iree_ok_status();
}

// Enters a loop header from the current block, defining |arguments| from
// |initial_values|, whose booleans are packed in |initial_flags|. When
// |iv_argument| is valid it is defined from |iv_initial|.
static iree_status_t loom_air_loop_begin(
    loom_air_emit_state_t* state, loom_air_block_t header,
    loom_value_slice_t initial_values,
    const loom_air_loop_flags_t* initial_flags,
    const loom_value_id_t* arguments, loom_value_id_t iv_argument,
    loom_air_value_t iv_initial, loom_air_loop_values_t* out_values) {
  loom_air_function_builder_t* function = &state->function;
  const uint16_t count = initial_values.count;
  const uint16_t word_count = initial_flags->word_count;
  *out_values = (loom_air_loop_values_t){.count = count};
  loom_air_value_t* words = NULL;
  if (count != 0) {
    IREE_RETURN_IF_ERROR(iree_arena_allocate_array(state->arena, count,
                                                   sizeof(*out_values->phis),
                                                   (void**)&out_values->phis));
  }
  if (word_count != 0) {
    IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
        state->arena, word_count, sizeof(*out_values->flag_phis),
        (void**)&out_values->flag_phis));
    IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
        state->arena, word_count, sizeof(*words), (void**)&words));
  }
  const loom_air_block_t preheader = function->current_block;
  IREE_RETURN_IF_ERROR(loom_air_build_branch(function, header));
  loom_air_block_place(function, header);
  for (uint16_t i = 0; i < count; ++i) {
    const loom_air_type_t type = loom_air_emit_value_type(state, arguments[i]);
    if (type == state->i1_type) {
      continue;
    }
    loom_air_value_t value = 0;
    IREE_RETURN_IF_ERROR(loom_air_build_loop_phi(
        function, type, loom_air_emit_lookup(state, initial_values.values[i]),
        preheader, &out_values->phis[i], &value));
    *loom_air_emit_slot(state, arguments[i]) = value;
  }
  for (uint16_t i = 0; i < word_count; ++i) {
    words[i] = 0;
    IREE_RETURN_IF_ERROR(loom_air_build_loop_phi(
        function, state->i32_type, initial_flags->words[i], preheader,
        &out_values->flag_phis[i], &words[i]));
  }
  if (iv_argument != LOOM_VALUE_ID_INVALID) {
    IREE_RETURN_IF_ERROR(loom_air_build_loop_phi(
        function, loom_air_emit_value_type(state, iv_argument), iv_initial,
        preheader, &out_values->iv_phi, &out_values->iv));
    *loom_air_emit_slot(state, iv_argument) = out_values->iv;
  }
  return loom_air_loop_flags_unpack(state, words, arguments, count);
}

// Closes the header phis with |next_values| from the current block, before its
// terminator is built. |out_next_flags| receives their packed booleans.
static iree_status_t loom_air_loop_close(
    loom_air_emit_state_t* state, const loom_air_loop_values_t* values,
    loom_value_slice_t next_values, loom_air_loop_flags_t* out_next_flags) {
  loom_air_function_builder_t* function = &state->function;
  IREE_RETURN_IF_ERROR(
      loom_air_loop_flags_pack(state, next_values, out_next_flags));
  for (uint16_t i = 0; i < values->count; ++i) {
    const loom_value_id_t next = next_values.values[i];
    if (loom_air_emit_value_type(state, next) == state->i1_type) {
      continue;
    }
    loom_air_loop_phi_close(function, values->phis[i],
                            loom_air_emit_lookup(state, next),
                            function->current_block);
  }
  for (uint16_t i = 0; i < out_next_flags->word_count; ++i) {
    loom_air_loop_phi_close(function, values->flag_phis[i],
                            out_next_flags->words[i], function->current_block);
  }
  return iree_ok_status();
}

// Results of a loop pass through stack slots. Apple's GPU compiler may
// otherwise take a value that is read after a loop from the wrong iteration,
// and doubles the stride of accesses in a loop whose final address is accessed
// after it (macOS 27.3, apple7). It does so for every type, however the loop is
// written, unless it cannot relate the value after the loop to those inside.

// Returns the number of slots that the |results| of a loop occupy: one for each
// word of booleans and one for each other result that is used.
static uint32_t loom_air_loop_result_slot_count(
    const loom_air_emit_state_t* state, const loom_value_id_t* results,
    uint16_t count) {
  uint32_t flag_count = 0;
  uint32_t slot_count = 0;
  bool uses_flags = false;
  for (uint16_t i = 0; i < count; ++i) {
    const bool used = loom_module_value_has_uses(state->module, results[i]);
    if (loom_low_register_type_class_id(loom_module_value_type(
            state->module, results[i])) == AIR_CORE_REG_CLASS_ID_I1) {
      ++flag_count;
      uses_flags |= used;
    } else if (used) {
      ++slot_count;
    }
  }
  return slot_count + (uses_flags ? (flag_count + 31) / 32 : 0);
}

// Stores |source_ids|, which become the |results| of a loop, to their slots.
// |flags| holds the packed booleans among them.
static iree_status_t loom_air_loop_results_store(
    loom_air_emit_state_t* state, loom_value_slice_t source_ids,
    const loom_air_loop_flags_t* flags, loom_value_slice_t results) {
  loom_air_function_builder_t* function = &state->function;
  uint32_t slot = 0;
  bool uses_flags = false;
  for (uint16_t i = 0; i < results.count; ++i) {
    if (!loom_module_value_has_uses(state->module, results.values[i])) {
      continue;
    }
    loom_air_value_t value = loom_air_emit_lookup(state, source_ids.values[i]);
    loom_air_cast_opcode_t widen = LOOM_AIR_CAST_ZEXT;
    switch (loom_air_emit_register_class(state, results.values[i])) {
      case AIR_CORE_REG_CLASS_ID_I1:
        uses_flags = true;
        continue;
      case AIR_CORE_REG_CLASS_ID_F16:
      case AIR_CORE_REG_CLASS_ID_F32: {
        loom_air_value_t bits = 0;
        IREE_RETURN_IF_ERROR(loom_air_build_cast(
            function, LOOM_AIR_CAST_BITCAST, value,
            loom_air_emit_float_bits_type(state, results.values[i]), &bits));
        value = bits;
        break;
      }
      case AIR_CORE_REG_CLASS_ID_DEVICE_PTR:
      case AIR_CORE_REG_CLASS_ID_THREADGROUP_PTR:
      case AIR_CORE_REG_CLASS_ID_PRIVATE_PTR:
        widen = LOOM_AIR_CAST_PTRTOINT;
        break;
      default:
        break;
    }
    loom_air_value_t wide = value;
    if (loom_air_emit_value_type(state, results.values[i]) != state->i64_type) {
      wide = 0;
      IREE_RETURN_IF_ERROR(
          loom_air_build_cast(function, widen, value, state->i64_type, &wide));
    }
    IREE_RETURN_IF_ERROR(loom_air_build_slot_store(
        function, wide, state->loop_result_slots[slot++]));
  }
  for (uint16_t i = 0; uses_flags && i < flags->word_count; ++i) {
    loom_air_value_t wide = 0;
    IREE_RETURN_IF_ERROR(loom_air_build_cast(
        function, LOOM_AIR_CAST_ZEXT, flags->words[i], state->i64_type, &wide));
    IREE_RETURN_IF_ERROR(loom_air_build_slot_store(
        function, wide, state->loop_result_slots[slot++]));
  }
  return iree_ok_status();
}

// Defines the used |results| of a loop from their slots, after its exit block
// has been placed. |flag_word_count| words hold the booleans.
static iree_status_t loom_air_loop_results_load(loom_air_emit_state_t* state,
                                                uint16_t flag_word_count,
                                                loom_value_slice_t results) {
  loom_air_function_builder_t* function = &state->function;
  uint32_t slot = 0;
  bool uses_flags = false;
  for (uint16_t i = 0; i < results.count; ++i) {
    if (!loom_module_value_has_uses(state->module, results.values[i])) {
      continue;
    }
    const loom_air_type_t type =
        loom_air_emit_value_type(state, results.values[i]);
    loom_air_cast_opcode_t narrow = LOOM_AIR_CAST_TRUNC;
    loom_air_type_t narrow_type = type;
    switch (loom_air_emit_register_class(state, results.values[i])) {
      case AIR_CORE_REG_CLASS_ID_I1:
        uses_flags = true;
        continue;
      case AIR_CORE_REG_CLASS_ID_F16:
      case AIR_CORE_REG_CLASS_ID_F32:
        narrow_type = loom_air_emit_float_bits_type(state, results.values[i]);
        break;
      case AIR_CORE_REG_CLASS_ID_DEVICE_PTR:
      case AIR_CORE_REG_CLASS_ID_THREADGROUP_PTR:
      case AIR_CORE_REG_CLASS_ID_PRIVATE_PTR:
        narrow = LOOM_AIR_CAST_INTTOPTR;
        break;
      default:
        break;
    }
    loom_air_value_t value = 0;
    IREE_RETURN_IF_ERROR(loom_air_build_slot_load(
        function, state->i64_type, state->loop_result_slots[slot++], &value));
    if (narrow_type != state->i64_type) {
      const loom_air_value_t wide = value;
      value = 0;
      IREE_RETURN_IF_ERROR(
          loom_air_build_cast(function, narrow, wide, narrow_type, &value));
    }
    if (narrow_type != type) {
      const loom_air_value_t bits = value;
      value = 0;
      IREE_RETURN_IF_ERROR(loom_air_build_cast(function, LOOM_AIR_CAST_BITCAST,
                                               bits, type, &value));
    }
    *loom_air_emit_slot(state, results.values[i]) = value;
  }
  if (!uses_flags) {
    return iree_ok_status();
  }
  loom_air_value_t* words = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
      state->arena, flag_word_count, sizeof(*words), (void**)&words));
  for (uint16_t i = 0; i < flag_word_count; ++i) {
    loom_air_value_t wide = 0;
    IREE_RETURN_IF_ERROR(loom_air_build_slot_load(
        function, state->i64_type, state->loop_result_slots[slot++], &wide));
    words[i] = 0;
    IREE_RETURN_IF_ERROR(loom_air_build_cast(function, LOOM_AIR_CAST_TRUNC,
                                             wide, state->i32_type, &words[i]));
  }
  return loom_air_loop_flags_unpack(state, words, results.values,
                                    results.count);
}

static iree_status_t loom_air_emit_for(loom_air_emit_state_t* state,
                                       const loom_op_t* op) {
  loom_air_function_builder_t* function = &state->function;
  const loom_air_value_t lower =
      loom_air_emit_lookup(state, loom_low_scf_for_lower_bound(op));
  const loom_air_value_t upper =
      loom_air_emit_lookup(state, loom_low_scf_for_upper_bound(op));
  const loom_air_value_t step =
      loom_air_emit_lookup(state, loom_low_scf_for_step(op));
  const loom_air_predicate_t less_than =
      loom_low_scf_for_signedness(op) == LOOM_LOW_SCF_FOR_SIGNEDNESS_UNSIGNED
          ? LOOM_AIR_PREDICATE_ICMP_ULT
          : LOOM_AIR_PREDICATE_ICMP_SLT;
  const loom_value_slice_t initial_values = loom_low_scf_for_iter_args(op);
  const loom_value_slice_t results = loom_low_scf_for_results(op);
  const loom_block_t* body =
      loom_region_const_entry_block(loom_low_scf_for_body(op));

  // The induction variable may only advance when another iteration follows, as
  // the final increment could wrap. In a nonempty domain unsigned
  // (upper - lower) is the exact distance, and another iteration exists exactly
  // when the current value is below upper - step, clamped to lower when one
  // step spans the whole distance.
  loom_air_value_t nonempty = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_build_compare(function, less_than, lower, upper, &nonempty));
  loom_air_value_t distance = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_binary(function, LOOM_AIR_BINARY_SUB,
                                             upper, lower, 0, &distance));
  loom_air_value_t repeats = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_compare(
      function, LOOM_AIR_PREDICATE_ICMP_ULT, step, distance, &repeats));
  loom_air_value_t last = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_binary(function, LOOM_AIR_BINARY_SUB,
                                             upper, step, 0, &last));
  loom_air_value_t threshold = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_build_select(function, repeats, last, lower, &threshold));

  // Packed ahead of the branch, as the exit also receives the initial flags.
  loom_air_loop_flags_t initial_flags = {0};
  IREE_RETURN_IF_ERROR(
      loom_air_loop_flags_pack(state, initial_values, &initial_flags));

  loom_air_block_t preheader = 0;
  loom_air_block_t header = 0;
  loom_air_block_t exit_block = 0;
  IREE_RETURN_IF_ERROR(loom_air_block_create(function, &preheader));
  IREE_RETURN_IF_ERROR(loom_air_block_create(function, &header));
  IREE_RETURN_IF_ERROR(loom_air_block_create(function, &exit_block));
  const loom_air_block_t entry_block = function->current_block;
  IREE_RETURN_IF_ERROR(loom_air_build_conditional_branch(
      function, nonempty, preheader, exit_block));

  loom_air_block_place(function, preheader);
  const loom_value_id_t iv = loom_block_arg_id(body, 0);
  loom_value_id_t* arguments = NULL;
  IREE_RETURN_IF_ERROR(
      iree_arena_allocate_array(state->arena, initial_values.count + 1,
                                sizeof(*arguments), (void**)&arguments));
  for (uint16_t i = 0; i < initial_values.count; ++i) {
    arguments[i] = loom_block_arg_id(body, i + 1);
  }
  loom_air_loop_values_t values = {0};
  IREE_RETURN_IF_ERROR(loom_air_loop_begin(state, header, initial_values,
                                           &initial_flags, arguments, iv, lower,
                                           &values));
  ++state->loop_depth;
  const loom_op_t* yield_op = NULL;
  IREE_RETURN_IF_ERROR(
      loom_air_emit_region(state, loom_low_scf_for_body(op), &yield_op));
  --state->loop_depth;
  if (!state->accepted) {
    return iree_ok_status();
  }
  if (state->terminated) {
    return loom_air_emit_reject(state, op,
                                IREE_SV("a loop body that reaches its end"));
  }
  const loom_value_slice_t next_values = loom_low_scf_yield_values(yield_op);
  loom_air_loop_flags_t next_flags = {0};
  IREE_RETURN_IF_ERROR(
      loom_air_loop_close(state, &values, next_values, &next_flags));
  const loom_air_value_t current = values.iv;
  const loom_air_block_t latch = function->current_block;
  loom_air_value_t next = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_binary(function, LOOM_AIR_BINARY_ADD,
                                             current, step, 0, &next));
  loom_air_loop_phi_close(function, values.iv_phi, next, latch);
  loom_air_value_t again = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_build_compare(function, less_than, current, threshold, &again));
  IREE_RETURN_IF_ERROR(
      loom_air_build_conditional_branch(function, again, header, exit_block));

  loom_air_block_place(function, exit_block);
  for (uint16_t i = 0; i < results.count; ++i) {
    const loom_air_type_t type =
        loom_air_emit_value_type(state, results.values[i]);
    if (type == state->i1_type) {
      continue;
    }
    const loom_air_phi_incoming_t incoming[] = {
        {.value = loom_air_emit_lookup(state, initial_values.values[i]),
         .block = entry_block},
        {.value = loom_air_emit_lookup(state, next_values.values[i]),
         .block = latch},
    };
    IREE_RETURN_IF_ERROR(
        loom_air_build_phi(function, type, incoming, IREE_ARRAYSIZE(incoming),
                           loom_air_emit_slot(state, results.values[i])));
  }
  loom_air_loop_flags_t exit_flags = {.word_count = next_flags.word_count};
  if (exit_flags.word_count != 0) {
    IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
        state->arena, exit_flags.word_count, sizeof(*exit_flags.words),
        (void**)&exit_flags.words));
  }
  for (uint16_t i = 0; i < exit_flags.word_count; ++i) {
    const loom_air_phi_incoming_t incoming[] = {
        {.value = initial_flags.words[i], .block = entry_block},
        {.value = next_flags.words[i], .block = latch},
    };
    exit_flags.words[i] = 0;
    IREE_RETURN_IF_ERROR(loom_air_build_phi(function, state->i32_type, incoming,
                                            IREE_ARRAYSIZE(incoming),
                                            &exit_flags.words[i]));
  }
  IREE_RETURN_IF_ERROR(
      loom_air_loop_results_store(state, results, &exit_flags, results));
  return loom_air_loop_results_load(state, exit_flags.word_count, results);
}

static iree_status_t loom_air_emit_while(loom_air_emit_state_t* state,
                                         const loom_op_t* op) {
  loom_air_function_builder_t* function = &state->function;
  const loom_value_slice_t initial_values = loom_low_scf_while_iter_args(op);
  const loom_value_slice_t results = loom_low_scf_while_results(op);
  const loom_block_t* before =
      loom_region_const_entry_block(loom_low_scf_while_before(op));
  const loom_block_t* after =
      loom_region_const_entry_block(loom_low_scf_while_after(op));
  loom_value_id_t* arguments = NULL;
  IREE_RETURN_IF_ERROR(
      iree_arena_allocate_array(state->arena, initial_values.count + 1,
                                sizeof(*arguments), (void**)&arguments));
  for (uint16_t i = 0; i < initial_values.count; ++i) {
    arguments[i] = loom_block_arg_id(before, i);
  }
  loom_air_block_t header = 0;
  loom_air_block_t body = 0;
  loom_air_block_t exit_block = 0;
  IREE_RETURN_IF_ERROR(loom_air_block_create(function, &header));
  IREE_RETURN_IF_ERROR(loom_air_block_create(function, &body));
  IREE_RETURN_IF_ERROR(loom_air_block_create(function, &exit_block));
  loom_air_loop_flags_t initial_flags = {0};
  IREE_RETURN_IF_ERROR(
      loom_air_loop_flags_pack(state, initial_values, &initial_flags));
  loom_air_loop_values_t values = {0};
  IREE_RETURN_IF_ERROR(loom_air_loop_begin(state, header, initial_values,
                                           &initial_flags, arguments,
                                           LOOM_VALUE_ID_INVALID, 0, &values));
  ++state->loop_depth;
  const loom_op_t* condition_op = NULL;
  IREE_RETURN_IF_ERROR(loom_air_emit_region(
      state, loom_low_scf_while_before(op), &condition_op));
  if (state->accepted && state->terminated) {
    IREE_RETURN_IF_ERROR(loom_air_emit_reject(
        state, op, IREE_SV("a loop condition that is reached")));
  }
  if (!state->accepted) {
    return iree_ok_status();
  }
  const loom_value_slice_t forwarded =
      loom_low_scf_condition_forwarded(condition_op);
  loom_air_loop_flags_t exit_flags = {0};
  IREE_RETURN_IF_ERROR(loom_air_loop_flags_pack(state, forwarded, &exit_flags));
  // Stored inside the loop, as copies made after it can already be wrong.
  IREE_RETURN_IF_ERROR(
      loom_air_loop_results_store(state, forwarded, &exit_flags, results));
  IREE_RETURN_IF_ERROR(loom_air_build_conditional_branch(
      function,
      loom_air_emit_lookup(state,
                           loom_low_scf_condition_condition(condition_op)),
      body, exit_block));
  // The condition region dominates the body, which needs no phis.
  for (uint16_t i = 0; i < forwarded.count; ++i) {
    *loom_air_emit_slot(state, loom_block_arg_id(after, i)) =
        loom_air_emit_lookup(state, forwarded.values[i]);
  }

  loom_air_block_place(function, body);
  const loom_op_t* yield_op = NULL;
  IREE_RETURN_IF_ERROR(
      loom_air_emit_region(state, loom_low_scf_while_after(op), &yield_op));
  --state->loop_depth;
  if (state->accepted && state->terminated) {
    IREE_RETURN_IF_ERROR(loom_air_emit_reject(
        state, op, IREE_SV("a loop body that reaches its end")));
  }
  if (!state->accepted) {
    return iree_ok_status();
  }
  loom_air_loop_flags_t next_flags = {0};
  IREE_RETURN_IF_ERROR(loom_air_loop_close(
      state, &values, loom_low_scf_yield_values(yield_op), &next_flags));
  IREE_RETURN_IF_ERROR(loom_air_build_branch(function, header));
  loom_air_block_place(function, exit_block);
  return loom_air_loop_results_load(state, exit_flags.word_count, results);
}

//===----------------------------------------------------------------------===//
// Kernel interface and storage
//===----------------------------------------------------------------------===//

// Loads |type| at |byte_offset| in the argument block.
static iree_status_t loom_air_emit_argument_load(loom_air_emit_state_t* state,
                                                 uint32_t byte_offset,
                                                 loom_air_type_t type,
                                                 uint32_t alignment,
                                                 loom_air_value_t* out_value) {
  loom_air_function_builder_t* function = &state->function;
  loom_air_type_t byte_pointer_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_pointer(state->builder, state->i8_type,
                                             LOOM_AIR_ADDRESS_SPACE_CONSTANT,
                                             &byte_pointer_type));
  loom_air_value_t block = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_cast(
      function, LOOM_AIR_CAST_BITCAST, loom_air_function_parameter(function, 0),
      byte_pointer_type, &block));
  loom_air_value_t offset = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_emit_integer(state, state->i64_type, byte_offset, &offset));
  loom_air_value_t address = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_gep(function, state->i8_type, block,
                                          &offset, 1, &address));
  loom_air_type_t pointer_type = 0;
  IREE_RETURN_IF_ERROR(loom_air_type_pointer(
      state->builder, type, LOOM_AIR_ADDRESS_SPACE_CONSTANT, &pointer_type));
  loom_air_value_t pointer = 0;
  IREE_RETURN_IF_ERROR(loom_air_build_cast(function, LOOM_AIR_CAST_BITCAST,
                                           address, pointer_type, &pointer));
  return loom_air_build_load(function, type, pointer, alignment, out_value);
}

static iree_status_t loom_air_emit_resource(loom_air_emit_state_t* state,
                                            const loom_op_t* op) {
  loom_air_function_builder_t* function = &state->function;
  const uint64_t binding = (uint64_t)loom_low_resource_index(op);
  if (binding >= state->binding_count) {
    return loom_air_emit_reject(
        state, op, IREE_SV("HAL bindings declared by the kernel signature"));
  }
  loom_air_value_t address = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_emit_argument_load(state, state->binding_offsets[binding],
                                  state->i64_type, sizeof(uint64_t), &address));
  const loom_value_id_t result = loom_low_resource_result(op);
  return loom_air_build_cast(function, LOOM_AIR_CAST_INTTOPTR, address,
                             loom_air_emit_value_type(state, result),
                             loom_air_emit_slot(state, result));
}

static iree_status_t loom_air_emit_storage_reserve(loom_air_emit_state_t* state,
                                                   const loom_op_t* op) {
  loom_air_function_builder_t* function = &state->function;
  const loom_value_id_t result = loom_low_storage_reserve_storage(op);
  const uint64_t byte_length =
      (uint64_t)loom_low_storage_reserve_byte_length(op);
  const uint32_t alignment =
      (uint32_t)loom_low_storage_reserve_byte_alignment(op);
  loom_air_value_t storage = 0;
  loom_air_type_t pointer_type = 0;
  if (loom_type_storage_space(loom_module_value_type(state->module, result)) ==
      LOOM_STORAGE_SPACE_WORKGROUP) {
    // Kernel names are unique, so suffixed names are too.
    char suffix[16];
    const int suffix_length = iree_snprintf(suffix, sizeof(suffix), ".tg%u",
                                            state->threadgroup_global_count++);
    char* name = NULL;
    IREE_RETURN_IF_ERROR(iree_arena_allocate(
        state->arena, state->name.size + suffix_length, (void**)&name));
    memcpy(name, state->name.data, state->name.size);
    memcpy(name + state->name.size, suffix, suffix_length);
    IREE_RETURN_IF_ERROR(loom_air_global_threadgroup_bytes(
        state->builder,
        iree_make_string_view(name, state->name.size + suffix_length),
        byte_length, alignment, &storage));
    pointer_type = state->register_types[AIR_CORE_REG_CLASS_ID_THREADGROUP_PTR];
  } else {
    loom_air_type_t array_type = 0;
    IREE_RETURN_IF_ERROR(loom_air_type_array(state->builder, byte_length,
                                             state->i8_type, &array_type));
    IREE_RETURN_IF_ERROR(
        loom_air_build_alloca(function, array_type, alignment, &storage));
    pointer_type = state->register_types[AIR_CORE_REG_CLASS_ID_PRIVATE_PTR];
  }
  return loom_air_build_cast(function, LOOM_AIR_CAST_BITCAST, storage,
                             pointer_type, loom_air_emit_slot(state, result));
}

// Displaces a byte pointer by a constant.
static iree_status_t loom_air_emit_storage_offset(loom_air_emit_state_t* state,
                                                  loom_value_id_t source,
                                                  int64_t byte_offset,
                                                  loom_value_id_t result) {
  const loom_air_value_t base = loom_air_emit_lookup(state, source);
  if (byte_offset == 0) {
    *loom_air_emit_slot(state, result) = base;
    return iree_ok_status();
  }
  loom_air_value_t offset = 0;
  IREE_RETURN_IF_ERROR(
      loom_air_emit_integer(state, state->i64_type, byte_offset, &offset));
  return loom_air_build_gep(&state->function, state->i8_type, base, &offset, 1,
                            loom_air_emit_slot(state, result));
}

static iree_status_t loom_air_emit_low_op(loom_air_emit_state_t* state,
                                          const loom_op_t* op) {
  if (loom_traits_are_compile_time_only(op->traits) || loom_low_copy_isa(op) ||
      loom_low_move_isa(op)) {
    // Every result renames its operand.
    for (uint16_t i = 0; i < op->result_count; ++i) {
      *loom_air_emit_slot(state, loom_op_const_results(op)[i]) =
          loom_air_emit_lookup(state, loom_op_const_operands(op)[i]);
    }
    return iree_ok_status();
  }
  loom_low_descriptor_packet_t packet = {0};
  loom_low_descriptor_packet_initialize(state->descriptor_set, op, &packet);
  if (packet.kind != LOOM_LOW_DESCRIPTOR_PACKET_NONE) {
    return loom_air_emit_packet(state, &packet);
  }
  if (loom_low_scf_if_isa(op)) {
    return loom_air_emit_if(state, op);
  }
  if (loom_low_scf_for_isa(op)) {
    return loom_air_emit_for(state, op);
  }
  if (loom_low_scf_while_isa(op)) {
    return loom_air_emit_while(state, op);
  }
  if (loom_low_func_exit_isa(op)) {
    return loom_air_emit_exit(state, op);
  }
  if (loom_low_unreachable_isa(op)) {
    state->terminated = true;
    return loom_air_build_unreachable(&state->function);
  }
  if (loom_low_resource_isa(op)) {
    return loom_air_emit_resource(state, op);
  }
  if (loom_low_storage_reserve_isa(op)) {
    return loom_air_emit_storage_reserve(state, op);
  }
  if (loom_low_storage_view_isa(op)) {
    return loom_air_emit_storage_offset(state, loom_low_storage_view_source(op),
                                        loom_low_storage_view_offset(op),
                                        loom_low_storage_view_result(op));
  }
  if (loom_low_storage_address_isa(op)) {
    return loom_air_emit_storage_offset(state,
                                        loom_low_storage_address_storage(op),
                                        loom_low_storage_address_offset(op),
                                        loom_low_storage_address_result(op));
  }
  if (loom_low_func_call_isa(op)) {
    return loom_air_emit_reject(state, op,
                                IREE_SV("calls inlined before emission"));
  }
  return loom_air_emit_reject(state, op,
                              IREE_SV("structured Low with an AIR encoding"));
}

// What the operations of a kernel need from its prologue.
typedef struct loom_air_kernel_requirements_t {
  // Bit per loom_air_kernel_builtin_t that is read.
  uint32_t builtin_mask;
  // Slots of the loop with the most results.
  uint32_t loop_result_slot_count;
  // Contains a compare-exchange.
  bool compares_and_exchanges;
  // Orders memory accesses across threadgroups.
  bool fences_device;
} loom_air_kernel_requirements_t;

// Adds what |region| needs to |requirements|.
static void loom_air_collect_requirements(
    const loom_air_emit_state_t* state, const loom_region_t* region,
    loom_air_kernel_requirements_t* requirements) {
  const loom_low_descriptor_set_t* descriptor_set = state->descriptor_set;
  const loom_block_t* block = loom_region_const_entry_block(region);
  for (const loom_op_t* op = block->first_op; op != NULL; op = op->next_op) {
    loom_region_t** regions = loom_op_regions(op);
    for (uint8_t i = 0; i < op->region_count; ++i) {
      if (regions[i] != NULL) {
        loom_air_collect_requirements(state, regions[i], requirements);
      }
    }
    if (loom_low_scf_for_isa(op) || loom_low_scf_while_isa(op)) {
      const uint32_t slot_count = loom_air_loop_result_slot_count(
          state, loom_op_const_results(op), op->result_count);
      requirements->loop_result_slot_count =
          iree_max(requirements->loop_result_slot_count, slot_count);
    }
    loom_low_descriptor_packet_t packet = {0};
    loom_low_descriptor_packet_initialize(descriptor_set, op, &packet);
    if (packet.kind == LOOM_LOW_DESCRIPTOR_PACKET_NONE) {
      continue;
    }
    switch (loom_low_descriptor_layout(descriptor_set, packet.descriptor)
                ->encoding_format_id) {
      case AIR_CORE_FORMAT_BUILTIN:
        requirements->builtin_mask |=
            1u << ((uint32_t)packet.descriptor->encoding_id &
                   ((1u << LOOM_AIR_BUILTIN_COMPONENT_SHIFT) - 1));
        break;
      case AIR_CORE_FORMAT_ATOMIC_COMPARE_EXCHANGE:
        requirements->compares_and_exchanges = true;
        break;
      case AIR_CORE_FORMAT_FENCE:
        requirements->fences_device |=
            loom_air_emit_immediate(&packet) == LOOM_AIR_THREAD_SCOPE_DEVICE;
        break;
      default:
        break;
    }
  }
}

static iree_status_t loom_air_emit_initialize_types(
    loom_air_emit_state_t* state) {
  loom_air_module_builder_t* builder = state->builder;
  static const uint8_t kIntegerWidths[] = {
      [AIR_CORE_REG_CLASS_ID_I1] = 1,   [AIR_CORE_REG_CLASS_ID_I8] = 8,
      [AIR_CORE_REG_CLASS_ID_I16] = 16, [AIR_CORE_REG_CLASS_ID_I32] = 32,
      [AIR_CORE_REG_CLASS_ID_I64] = 64,
  };
  for (uint16_t i = 0; i < IREE_ARRAYSIZE(kIntegerWidths); ++i) {
    IREE_RETURN_IF_ERROR(loom_air_type_integer(builder, kIntegerWidths[i],
                                               &state->register_types[i]));
  }
  state->i1_type = state->register_types[AIR_CORE_REG_CLASS_ID_I1];
  state->i8_type = state->register_types[AIR_CORE_REG_CLASS_ID_I8];
  state->i32_type = state->register_types[AIR_CORE_REG_CLASS_ID_I32];
  state->i64_type = state->register_types[AIR_CORE_REG_CLASS_ID_I64];
  IREE_RETURN_IF_ERROR(loom_air_type_f16(
      builder, &state->register_types[AIR_CORE_REG_CLASS_ID_F16]));
  IREE_RETURN_IF_ERROR(loom_air_type_f32(
      builder, &state->register_types[AIR_CORE_REG_CLASS_ID_F32]));
  IREE_RETURN_IF_ERROR(loom_air_type_pointer(
      builder, state->i8_type, LOOM_AIR_ADDRESS_SPACE_DEVICE,
      &state->register_types[AIR_CORE_REG_CLASS_ID_DEVICE_PTR]));
  IREE_RETURN_IF_ERROR(loom_air_type_pointer(
      builder, state->i8_type, LOOM_AIR_ADDRESS_SPACE_THREADGROUP,
      &state->register_types[AIR_CORE_REG_CLASS_ID_THREADGROUP_PTR]));
  return loom_air_type_pointer(
      builder, state->i8_type, LOOM_AIR_ADDRESS_SPACE_PRIVATE,
      &state->register_types[AIR_CORE_REG_CLASS_ID_PRIVATE_PTR]);
}

// Returns the source signature retained by lowering, or NULL when the kernel
// was authored in Low.
static const loom_func_type_data_t* loom_air_kernel_signature(
    const loom_module_t* module, const loom_op_t* kernel_op) {
  const loom_named_attr_slice_t layout =
      loom_low_function_abi_layout(kernel_op);
  return layout.count == 0
             ? NULL
             : loom_type_func_data(loom_type_table_get(
                   &module->types, layout.entries[0].value.type_id));
}

// Lays out the argument block in signature order and loads every scalar.
static iree_status_t loom_air_emit_parameters(
    loom_air_emit_state_t* state, const loom_block_t* entry_block,
    iree_hal_metal_image_kernel_t* out_kernel) {
  const loom_func_type_data_t* signature =
      loom_air_kernel_signature(state->module, state->kernel_op);
  const uint16_t parameter_count =
      signature ? signature->arg_count : entry_block->arg_count;
  iree_hal_metal_image_parameter_t* parameters = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
      state->arena, parameter_count, sizeof(*parameters), (void**)&parameters));
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
      state->arena, parameter_count, sizeof(*state->binding_offsets),
      (void**)&state->binding_offsets));
  uint32_t byte_offset = 0;
  uint16_t argument = 0;
  for (uint16_t i = 0; i < parameter_count; ++i) {
    const bool is_binding =
        signature && loom_type_is_buffer(signature->types[i]);
    loom_value_id_t value_id = LOOM_VALUE_ID_INVALID;
    uint16_t register_class = AIR_CORE_REG_CLASS_ID_I64;
    uint32_t byte_length = sizeof(uint64_t);
    if (!is_binding) {
      value_id = loom_block_arg_id(entry_block, argument++);
      register_class = loom_air_emit_register_class(state, value_id);
      if (register_class > AIR_CORE_REG_CLASS_ID_F32) {
        return loom_air_emit_reject(
            state, state->kernel_op,
            IREE_SV("buffers imported as HAL bindings, not direct arguments"));
      }
      // Booleans occupy a word.
      byte_length = register_class == AIR_CORE_REG_CLASS_ID_I1
                        ? sizeof(uint32_t)
                        : loom_air_emit_scalar_byte_length(state, value_id);
    }
    const uint32_t alignment = iree_max(byte_length, sizeof(uint32_t));
    byte_offset = (uint32_t)iree_host_align(byte_offset, alignment);
    if (byte_offset + alignment >
        IREE_HAL_METAL_IMAGE_MAX_ARGUMENT_BYTE_LENGTH) {
      return loom_air_emit_reject(
          state, state->kernel_op,
          IREE_SV("arguments within a 4096-byte block"));
    }
    parameters[i] = (iree_hal_metal_image_parameter_t){
        .kind = is_binding ? IREE_HAL_METAL_IMAGE_PARAMETER_KIND_BINDING
                           : IREE_HAL_METAL_IMAGE_PARAMETER_KIND_CONSTANT,
        .byte_length = (uint16_t)byte_length,
        .byte_offset = byte_offset,
    };
    if (is_binding) {
      state->binding_offsets[state->binding_count++] = byte_offset;
      byte_offset += byte_length;
      continue;
    }
    loom_air_value_t* value = loom_air_emit_slot(state, value_id);
    if (register_class == AIR_CORE_REG_CLASS_ID_I1) {
      loom_air_value_t word = 0;
      IREE_RETURN_IF_ERROR(loom_air_emit_argument_load(
          state, byte_offset, state->i32_type, alignment, &word));
      loom_air_value_t zero = 0;
      IREE_RETURN_IF_ERROR(
          loom_air_emit_integer(state, state->i32_type, 0, &zero));
      IREE_RETURN_IF_ERROR(loom_air_build_compare(
          &state->function, LOOM_AIR_PREDICATE_ICMP_NE, word, zero, value));
    } else {
      IREE_RETURN_IF_ERROR(loom_air_emit_argument_load(
          state, byte_offset, state->register_types[register_class],
          byte_length, value));
    }
    byte_offset += alignment;
  }
  out_kernel->parameters = parameters;
  out_kernel->parameter_count = parameter_count;
  out_kernel->argument_byte_length = (uint32_t)iree_host_align(
      byte_offset, IREE_HAL_METAL_IMAGE_ARGUMENT_ALIGNMENT);
  return iree_ok_status();
}

// Emits |body| with |state|'s value domain acquired.
static iree_status_t loom_air_emit_kernel_body(
    loom_air_emit_state_t* state, const loom_region_t* body, bool* out_accepted,
    iree_hal_metal_image_kernel_t* out_kernel) {
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
      state->arena, state->value_domain.value_count, sizeof(*state->values),
      (void**)&state->values));
  memset(state->values, 0,
         state->value_domain.value_count * sizeof(*state->values));
  IREE_RETURN_IF_ERROR(loom_air_emit_initialize_types(state));

  loom_air_kernel_options_t options = {
      .name = state->name,
      .threadgroup_size = {out_kernel->threadgroup_size[0],
                           out_kernel->threadgroup_size[1],
                           out_kernel->threadgroup_size[2]},
  };
  loom_air_kernel_requirements_t requirements = {0};
  loom_air_collect_requirements(state, body, &requirements);
  options.builtin_mask = requirements.builtin_mask;
  state->device_coherent = requirements.fences_device;
  const uint32_t loop_result_slot_count = requirements.loop_result_slot_count;
  IREE_RETURN_IF_ERROR(
      loom_air_kernel_begin(state->builder, &options, &state->function));
  if (loop_result_slot_count != 0) {
    IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
        state->arena, loop_result_slot_count, sizeof(*state->loop_result_slots),
        (void**)&state->loop_result_slots));
  }
  for (uint32_t i = 0; i < loop_result_slot_count; ++i) {
    state->loop_result_slots[i] = 0;
    IREE_RETURN_IF_ERROR(loom_air_build_alloca(
        &state->function, state->i64_type, /*alignment=*/sizeof(uint64_t),
        &state->loop_result_slots[i]));
  }
  if (requirements.compares_and_exchanges) {
    IREE_RETURN_IF_ERROR(loom_air_build_alloca(
        &state->function, state->i64_type, /*alignment=*/sizeof(uint64_t),
        &state->observed_slot));
  }
  IREE_RETURN_IF_ERROR(loom_air_emit_parameters(
      state, loom_region_const_entry_block(body), out_kernel));
  if (!state->accepted) {
    return iree_ok_status();
  }
  const loom_op_t* terminator = NULL;
  IREE_RETURN_IF_ERROR(loom_air_emit_region(state, body, &terminator));
  if (!state->accepted) {
    return iree_ok_status();
  }
  if (terminator != NULL) {
    IREE_RETURN_IF_ERROR(loom_air_build_return_void(&state->function));
  }
  loom_air_function_end(&state->function);
  *out_accepted = true;
  return iree_ok_status();
}

iree_status_t loom_air_emit_kernel(loom_module_t* module, loom_op_t* kernel_op,
                                   iree_string_view_t name,
                                   iree_diagnostic_emitter_t diagnostic_emitter,
                                   iree_arena_allocator_t* arena,
                                   loom_air_module_builder_t* builder,
                                   bool* out_accepted,
                                   iree_hal_metal_image_kernel_t* out_kernel) {
  *out_accepted = false;
  *out_kernel = (iree_hal_metal_image_kernel_t){.name = name};
  loom_air_emit_state_t state = {
      .module = module,
      .descriptor_set = loom_air_core_descriptor_set(),
      .kernel_op = kernel_op,
      .name = name,
      .diagnostic_emitter = diagnostic_emitter,
      .arena = arena,
      .builder = builder,
      .accepted = true,
  };
  const int64_t workgroup_size[3] = {
      loom_low_kernel_def_workgroup_size_x(kernel_op),
      loom_low_kernel_def_workgroup_size_y(kernel_op),
      loom_low_kernel_def_workgroup_size_z(kernel_op),
  };
  for (iree_host_size_t i = 0; i < 3; ++i) {
    if (workgroup_size[i] <= 0 || workgroup_size[i] > UINT32_MAX) {
      return loom_air_emit_reject(&state, kernel_op,
                                  IREE_SV("a static workgroup size"));
    }
    out_kernel->threadgroup_size[i] = (uint32_t)workgroup_size[i];
  }

  // LLVM allocas belong to the entry block.
  loom_region_t* body = loom_low_kernel_def_body(kernel_op);
  IREE_RETURN_IF_ERROR(
      loom_low_storage_layout_hoist_reservations(module, body, arena));
  IREE_RETURN_IF_ERROR(loom_local_value_domain_acquire_for_region_tree(
      module, body, arena, &state.value_domain));
  iree_status_t status =
      loom_air_emit_kernel_body(&state, body, out_accepted, out_kernel);
  loom_local_value_domain_release(&state.value_domain);
  return status;
}

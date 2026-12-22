// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loom/error/error_catalog.h"
#include "loom/ir/module.h"
#include "loom/ops/op_defs.h"
#include "loom/target/arch/air/contracts/core.h"
#include "loom/target/arch/air/contracts/core_lower_rules.h"
#include "loom/target/arch/air/descriptors/descriptors.h"
#include "loom/target/arch/air/lower/lower.h"
#include "loom/util/fact_table.h"

// Selects the register class of a scalar |type|. Returns false for types with
// no AIR register.
static bool loom_air_scalar_register_class(loom_type_t type,
                                           uint16_t* out_class) {
  if (!loom_type_is_scalar(type)) {
    return false;
  }
  switch (loom_type_element_type(type)) {
    case LOOM_SCALAR_TYPE_I1:
      *out_class = AIR_CORE_REG_CLASS_ID_I1;
      return true;
    case LOOM_SCALAR_TYPE_I8:
      *out_class = AIR_CORE_REG_CLASS_ID_I8;
      return true;
    case LOOM_SCALAR_TYPE_I16:
      *out_class = AIR_CORE_REG_CLASS_ID_I16;
      return true;
    case LOOM_SCALAR_TYPE_I32:
      *out_class = AIR_CORE_REG_CLASS_ID_I32;
      return true;
    case LOOM_SCALAR_TYPE_I64:
    case LOOM_SCALAR_TYPE_INDEX:
    case LOOM_SCALAR_TYPE_OFFSET:
      *out_class = AIR_CORE_REG_CLASS_ID_I64;
      return true;
    case LOOM_SCALAR_TYPE_F16:
      *out_class = AIR_CORE_REG_CLASS_ID_F16;
      return true;
    case LOOM_SCALAR_TYPE_F32:
      *out_class = AIR_CORE_REG_CLASS_ID_F32;
      return true;
    default:
      return false;
  }
}

static uint16_t loom_air_pointer_register_class(
    loom_value_fact_memory_space_t memory_space) {
  switch (memory_space) {
    case LOOM_VALUE_FACT_MEMORY_SPACE_WORKGROUP:
      return AIR_CORE_REG_CLASS_ID_THREADGROUP_PTR;
    case LOOM_VALUE_FACT_MEMORY_SPACE_PRIVATE:
      return AIR_CORE_REG_CLASS_ID_PRIVATE_PTR;
    default:
      return AIR_CORE_REG_CLASS_ID_DEVICE_PTR;
  }
}

static bool loom_air_type_is_reference(loom_type_t type) {
  return loom_type_is_buffer(type) || loom_type_is_view(type);
}

static iree_status_t loom_air_map_type(void* user_data,
                                       loom_low_lower_context_t* context,
                                       const loom_op_t* source_op,
                                       loom_type_t source_type,
                                       loom_type_t* out_low_type) {
  uint16_t register_class = 0;
  if (loom_air_type_is_reference(source_type)) {
    register_class = AIR_CORE_REG_CLASS_ID_DEVICE_PTR;
  } else if (!loom_air_scalar_register_class(source_type, &register_class)) {
    return iree_ok_status();
  }
  return loom_low_lower_make_register_type(context, register_class, 1,
                                           out_low_type);
}

static iree_status_t loom_air_map_value(void* user_data,
                                        loom_low_lower_context_t* context,
                                        const loom_op_t* source_op,
                                        loom_value_id_t source_value_id,
                                        loom_type_t source_type,
                                        loom_type_t* out_low_type) {
  if (!loom_air_type_is_reference(source_type)) {
    return loom_air_map_type(user_data, context, source_op, source_type,
                             out_low_type);
  }
  const loom_value_fact_table_t* facts =
      loom_low_lower_context_fact_table(context);
  return loom_low_lower_make_register_type(
      context,
      loom_air_pointer_register_class(loom_value_facts_reference_memory_space(
          &facts->context,
          loom_value_fact_table_lookup(facts, source_value_id))),
      1, out_low_type);
}

static iree_status_t loom_air_make_hal_buffer_type(
    loom_low_lower_context_t* context, loom_type_t* out_type) {
  loom_string_id_t name_id = LOOM_STRING_ID_INVALID;
  IREE_RETURN_IF_ERROR(loom_module_intern_string(
      loom_low_lower_context_module(context), IREE_SV("hal.buffer"), &name_id));
  *out_type = loom_type_dialect_opaque(name_id);
  return iree_ok_status();
}

static iree_status_t loom_air_map_argument(
    void* user_data, loom_low_lower_context_t* context,
    const loom_op_t* source_function_op, uint16_t source_argument_index,
    loom_value_id_t source_argument_id,
    loom_low_lower_abi_argument_t* out_argument) {
  const loom_module_t* module = loom_low_lower_context_module(context);
  const loom_type_t source_type =
      loom_module_value_type(module, source_argument_id);
  *out_argument = (loom_low_lower_abi_argument_t){
      .kind = LOOM_LOW_LOWER_ABI_ARGUMENT_DIRECT,
      .abi_type = loom_type_none(),
      .body_type = loom_type_none(),
  };
  if (!loom_type_is_buffer(source_type)) {
    return loom_air_map_type(user_data, context, source_function_op,
                             source_type, &out_argument->abi_type);
  }
  // Bindings are numbered by their position among the buffer arguments.
  uint16_t argument_count = 0;
  const loom_value_id_t* arguments = loom_func_like_arg_ids(
      loom_low_lower_context_source_function(context), &argument_count);
  uint32_t binding = 0;
  for (uint16_t i = 0; i < source_argument_index; ++i) {
    if (loom_type_is_buffer(loom_module_value_type(module, arguments[i]))) {
      ++binding;
    }
  }
  out_argument->kind = LOOM_LOW_LOWER_ABI_ARGUMENT_RESOURCE;
  out_argument->resource_import_kind =
      LOOM_LOW_RESOURCE_IMPORT_KIND_HAL_BINDING;
  out_argument->resource_index = binding;
  IREE_RETURN_IF_ERROR(loom_air_make_hal_buffer_type(
      context, &out_argument->resource_source_type));
  return loom_low_lower_make_register_type(
      context, AIR_CORE_REG_CLASS_ID_DEVICE_PTR, 1, &out_argument->abi_type);
}

// Records the source signature, whose buffers and scalar widths determine the
// host-visible parameter layout.
static iree_status_t loom_air_map_abi_layout(
    void* user_data, loom_low_lower_context_t* context,
    loom_low_lower_abi_layout_kind_t layout_kind, const loom_type_t* arg_types,
    iree_host_size_t arg_count, const loom_type_t* result_types,
    iree_host_size_t result_count, iree_arena_allocator_t* scratch_arena,
    loom_named_attr_slice_t* out_abi_layout) {
  *out_abi_layout = loom_named_attr_slice_empty();
  if (layout_kind != LOOM_LOW_LOWER_ABI_LAYOUT_KIND_KERNEL) {
    return iree_ok_status();
  }
  loom_module_t* module = loom_low_lower_context_module(context);
  uint16_t parameter_count = 0;
  const loom_value_id_t* parameters = loom_func_like_arg_ids(
      loom_low_lower_context_source_function(context), &parameter_count);
  loom_type_t* parameter_types = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(scratch_arena, parameter_count,
                                                 sizeof(*parameter_types),
                                                 (void**)&parameter_types));
  for (uint16_t i = 0; i < parameter_count; ++i) {
    parameter_types[i] = loom_module_value_type(module, parameters[i]);
  }
  loom_type_t signature = loom_type_none();
  IREE_RETURN_IF_ERROR(loom_module_intern_function_type(
      module, parameter_types, parameter_count, NULL, 0, &signature));
  loom_string_id_t signature_key = LOOM_STRING_ID_INVALID;
  IREE_RETURN_IF_ERROR(
      loom_module_intern_string(module, IREE_SV("signature"), &signature_key));
  loom_named_attr_t* field = NULL;
  IREE_RETURN_IF_ERROR(
      iree_arena_allocate(scratch_arena, sizeof(*field), (void**)&field));
  *field = (loom_named_attr_t){
      .name_id = signature_key,
      .value = loom_attr_type(loom_module_lookup_type_id(module, signature)),
  };
  *out_abi_layout = loom_make_named_attr_slice(field, 1);
  return iree_ok_status();
}

#include "loom/target/arch/air/contracts/tables.inl"

static const loom_low_lower_function_storage_mapping_t kAirFunctionStorage[] = {
    {LOOM_VALUE_FACT_MEMORY_SPACE_PRIVATE, LOOM_STORAGE_SPACE_PRIVATE,
     AIR_CORE_REG_CLASS_ID_PRIVATE_PTR},
    {LOOM_VALUE_FACT_MEMORY_SPACE_PRIVATE, LOOM_STORAGE_SPACE_PRIVATE,
     AIR_CORE_REG_CLASS_ID_PRIVATE_PTR,
     LOOM_LOW_LOWER_FUNCTION_STORAGE_SOURCE_SCALAR_VIEW},
    {LOOM_VALUE_FACT_MEMORY_SPACE_WORKGROUP, LOOM_STORAGE_SPACE_WORKGROUP,
     AIR_CORE_REG_CLASS_ID_THREADGROUP_PTR},
    {LOOM_VALUE_FACT_MEMORY_SPACE_WORKGROUP, LOOM_STORAGE_SPACE_WORKGROUP,
     AIR_CORE_REG_CLASS_ID_THREADGROUP_PTR,
     LOOM_LOW_LOWER_FUNCTION_STORAGE_SOURCE_SCALAR_VIEW},
};

// Reports whether |type| already has an AIR register, so control flow can carry
// it without being split into scalars.
static bool loom_air_source_vector_carrier_supported(
    void* user_data, const loom_target_facts_t* target_facts,
    const loom_module_t* module, const loom_value_fact_table_t* fact_table,
    loom_value_id_t value_id, loom_type_t type) {
  uint16_t register_class = 0;
  return loom_air_type_is_reference(type) ||
         loom_air_scalar_register_class(type, &register_class);
}

static bool loom_air_source_type_supported(void* user_data,
                                           const loom_module_t* module,
                                           loom_type_t type) {
  uint16_t register_class = 0;
  return loom_air_type_is_reference(type) ||
         loom_air_scalar_register_class(type, &register_class);
}

// AIR registers are scalars. Vector operations lower lane by lane, and control
// flow carries each lane of a vector separately.
static const loom_target_vector_packet_policy_t kAirVectorPacketPolicy = {
    .index_bit_count = 64u,
    .offset_bit_count = 64u,
    .flags = LOOM_TARGET_VECTOR_PACKET_POLICY_FLAG_BOUNDARY_PROJECTION |
             LOOM_TARGET_VECTOR_PACKET_POLICY_FLAG_SCALAR_BOUNDARY_COMPONENTS,
    .maximum_unpacketized_bit_count =
        LOOM_TARGET_VECTOR_PACKET_UNBOUNDED_BIT_COUNT,
};

static const loom_low_lower_policy_t kAirLowLowerPolicy = {
    .name = IREE_SVL("air-lower"),
    .error_catalog = &loom_error_catalog_core,
    .bulk_memory_policy = {.memory_spaces =
                               (1u << LOOM_VALUE_FACT_MEMORY_SPACE_UNKNOWN) |
                               (1u << LOOM_VALUE_FACT_MEMORY_SPACE_GENERIC) |
                               (1u << LOOM_VALUE_FACT_MEMORY_SPACE_GLOBAL) |
                               (1u << LOOM_VALUE_FACT_MEMORY_SPACE_DESCRIPTOR) |
                               (1u << LOOM_VALUE_FACT_MEMORY_SPACE_CONSTANT) |
                               (1u << LOOM_VALUE_FACT_MEMORY_SPACE_PRIVATE) |
                               (1u << LOOM_VALUE_FACT_MEMORY_SPACE_WORKGROUP),
                           .scalar_byte_widths = 1 | 2 | 4 | 8,
                           .scalar_alignment = 8},
    .function_storage = {.mappings = kAirFunctionStorage,
                         .count = IREE_ARRAYSIZE(kAirFunctionStorage)},
    .vector_packet_policy = &kAirVectorPacketPolicy,
    .source_type_supported = {.fn = loom_air_source_type_supported},
    .source_vector_carrier_supported =
        {.fn = loom_air_source_vector_carrier_supported},
    .map_type = {.fn = loom_air_map_type},
    .map_value = {.fn = loom_air_map_value},
    .map_argument = {.fn = loom_air_map_argument},
    .map_abi_layout = {.fn = loom_air_map_abi_layout},
    .contract = LOOM_AIR_CONTRACT,
};

void loom_air_low_lower_policy_registry_initialize(
    loom_low_lower_policy_registry_t* out_registry) {
  static const loom_low_lower_policy_registry_entry_t kEntries[] = {
      {
          .contract_set_stable_id = AIR_CORE_DESCRIPTOR_SET_ID,
          .policy = &kAirLowLowerPolicy,
      },
  };
  loom_low_lower_policy_registry_initialize_from_entries(
      kEntries, IREE_ARRAYSIZE(kEntries), out_registry);
}

// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loom/target/emit/air/module_compiler.h"

#include "iree/hal/driver/metal/image/image.h"
#include "loom/codegen/low/target_binding.h"
#include "loom/ir/module.h"
#include "loom/ops/low/ops.h"
#include "loom/ops/op_defs.h"
#include "loom/target/arch/air/descriptors/descriptors.h"
#include "loom/target/arch/air/ops/ops.h"
#include "loom/target/arch/air/provider.h"
#include "loom/target/artifact_diagnostics.h"
#include "loom/target/emit/air/function_emitter.h"
#include "loom/target/emit/air/metallib_writer.h"
#include "loom/target/emit/air/module_builder.h"
#include "loom/target/function_version.h"

enum {
  // Apple GPU family of air.target<apple7>, the only authored target.
  LOOM_AIR_MINIMUM_GPU_FAMILY = 7,
};

static iree_string_view_t loom_air_kernel_export_name(
    const loom_module_t* module, const loom_symbol_t* symbol) {
  const loom_string_id_t export_symbol = loom_func_like_export_symbol(
      loom_func_like_const_cast(module, symbol->defining_op));
  return loom_string_table_get(&module->strings,
                               export_symbol != LOOM_STRING_ID_INVALID
                                   ? export_symbol
                                   : symbol->name_id);
}

// Emits every kernel definition into a module of its own, leaving
// |*out_accepted| false after a diagnostic rejects one. The caller releases the
// bitcode of the first |*out_function_count| functions, also on failure.
// |kernels| receives the record of each function.
static iree_status_t loom_air_emit_kernels(
    const loom_target_emit_request_t* request,
    loom_air_metallib_function_t* functions,
    iree_hal_metal_image_kernel_t* kernels,
    iree_host_size_t* out_function_count, bool* out_accepted) {
  loom_module_t* module = request->module;
  iree_arena_allocator_t* arena = request->scratch_arena;
  *out_function_count = 0;
  *out_accepted = false;
  loom_symbol_fact_table_t symbol_facts;
  loom_symbol_fact_table_initialize(&symbol_facts, arena);
  loom_target_function_version_snapshot_t versions = {0};
  IREE_RETURN_IF_ERROR(loom_target_function_version_snapshot_build(
      module, request->function_versions, arena, &versions));
  for (iree_host_size_t i = 0; i < module->symbols.count; ++i) {
    const loom_symbol_t* symbol = &module->symbols.entries[i];
    loom_op_t* op = symbol->defining_op;
    if (op == NULL || !loom_low_kernel_def_isa(op)) {
      continue;
    }
    const loom_target_function_version_t* version =
        loom_target_function_version_snapshot_at(&versions,
                                                 (loom_symbol_id_t)i);
    const loom_target_facts_t* facts =
        version ? version->function_target_facts : NULL;
    loom_diagnostic_export_scope_t scope = {
        .export_name = loom_target_facts_export_name(facts),
        .target = request->diagnostic_emitter,
    };
    const iree_diagnostic_emitter_t emitter =
        loom_diagnostic_export_scope_emitter(&scope);
    loom_low_resolved_target_t target = {0};
    IREE_RETURN_IF_ERROR(loom_low_resolve_function_target(
        module, &symbol_facts, op, facts, request->low_descriptor_registry,
        emitter, &target));
    if (target.descriptor_set == NULL) {
      return iree_ok_status();
    }
    if (target.descriptor_set != loom_air_core_descriptor_set()) {
      return loom_target_artifact_emit_requirement(
          emitter, op, IREE_SV("AIR"), IREE_SV("the air.core representation"));
    }
    const iree_string_view_t name = loom_air_kernel_export_name(module, symbol);
    loom_air_module_builder_t builder;
    loom_air_module_builder_initialize(arena, &builder);
    bool kernel_accepted = false;
    IREE_RETURN_IF_ERROR(loom_air_emit_kernel(module, op, name, emitter, arena,
                                              &builder, &kernel_accepted,
                                              &kernels[*out_function_count]));
    if (!kernel_accepted) {
      return iree_ok_status();
    }
    iree_byte_span_t bitcode = iree_byte_span_empty();
    IREE_RETURN_IF_ERROR(loom_air_module_builder_serialize(
        &builder, request->allocator, &bitcode));
    functions[(*out_function_count)++] = (loom_air_metallib_function_t){
        .name = name,
        .bitcode = iree_const_cast_byte_span(bitcode),
    };
  }
  if (*out_function_count == 0) {
    return loom_target_artifact_emit_requirement(
        request->diagnostic_emitter, NULL, IREE_SV("AIR"),
        IREE_SV("at least one low.kernel.def"));
  }
  *out_accepted = true;
  return iree_ok_status();
}

static iree_status_t loom_air_module_emit(
    const loom_target_emit_request_t* request, bool* out_emitted,
    loom_target_emit_artifact_t* out_artifact) {
  *out_emitted = false;
  *out_artifact = (loom_target_emit_artifact_t){0};
  if (request->artifact_manifest.mode !=
      LOOM_TARGET_ARTIFACT_MANIFEST_MODE_NONE) {
    return loom_target_artifact_emit_requirement(
        request->diagnostic_emitter, NULL, IREE_SV("AIR"),
        IREE_SV("artifact manifest mode 'none'"));
  }
  loom_air_metallib_function_t* functions = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
      request->scratch_arena, request->module->symbols.count,
      sizeof(*functions), (void**)&functions));
  iree_hal_metal_image_kernel_t* kernels = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
      request->scratch_arena, request->module->symbols.count, sizeof(*kernels),
      (void**)&kernels));
  iree_host_size_t function_count = 0;
  bool accepted = false;
  iree_status_t status = loom_air_emit_kernels(request, functions, kernels,
                                               &function_count, &accepted);
  iree_byte_span_t metallib = iree_byte_span_empty();
  iree_byte_span_t contents = iree_byte_span_empty();
  if (iree_status_is_ok(status) && accepted) {
    status = loom_air_metallib_write(functions, function_count,
                                     request->allocator, &metallib);
  }
  for (iree_host_size_t i = 0; i < function_count; ++i) {
    iree_allocator_free(request->allocator, (void*)functions[i].bitcode.data);
  }
  if (iree_status_is_ok(status) && accepted) {
    const iree_hal_metal_image_t image = {
        .library = iree_const_cast_byte_span(metallib),
        .minimum_gpu_family = LOOM_AIR_MINIMUM_GPU_FAMILY,
        .air_version_major = LOOM_AIR_VERSION_MAJOR,
        .air_version_minor = LOOM_AIR_VERSION_MINOR,
        .kernel_count = (uint32_t)function_count,
        .kernels = kernels,
    };
    status = iree_hal_metal_image_write(&image, request->allocator, &contents);
  }
  if (iree_status_is_ok(status) && accepted) {
    status = iree_byte_sequence_create_from_span_move(
        &contents, request->allocator, &out_artifact->contents);
  }
  if (iree_status_is_ok(status) && accepted) {
    out_artifact->target_artifact_format = LOOM_TARGET_ARTIFACT_FORMAT_METALLIB;
    *out_emitted = true;
  }
  iree_allocator_free(request->allocator, contents.data);
  iree_allocator_free(request->allocator, metallib.data);
  return status;
}

const loom_target_emitter_t loom_air_module_emitter = {
    .name = IREE_SVL("metallib"),
    .public_artifact_format = IREE_SVL("metallib"),
    .default_identifier = IREE_SVL("module.metallib"),
    .target_artifact_format = LOOM_TARGET_ARTIFACT_FORMAT_METALLIB,
    .default_pipeline_options =
        {
            .control_flow_lowering =
                LOOM_TARGET_CONTROL_FLOW_LOWERING_STRUCTURED_LOW,
        },
    .emit = loom_air_module_emit,
};

const loom_target_provider_t loom_air_module_provider = {
    .emitter_list =
        {
            .values =
                (const loom_target_emitter_t* const[]){
                    &loom_air_module_emitter},
            .count = 1,
        },
    .canonical_kernel_emitter = &loom_air_module_emitter,
    .canonical_kernel_fact_type = &loom_air_target_fact_type,
};

static const loom_target_provider_t* const kAirCompilerProviders[] = {
    &loom_air_target_provider,
    &loom_air_module_provider,
};

const loom_target_provider_set_t loom_air_compiler_provider_set = {
    .providers = kAirCompilerProviders,
    .provider_count = IREE_ARRAYSIZE(kAirCompilerProviders),
};

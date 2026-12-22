// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loom/target/arch/air/records/target_records.h"

#include <stdint.h>

#define LOOM_AIR_CORE_STABLE_ID UINT64_C(0x402d92b0c53b97b0)

static const loom_target_snapshot_t kAirApple7Snapshot = {
    .name = IREE_SVL("air-apple7"),
    .codegen_format = LOOM_TARGET_CODEGEN_FORMAT_AIR,
    .artifact_format = LOOM_TARGET_ARTIFACT_FORMAT_METALLIB,
    .default_pointer_bitwidth = 64,
    .index_bitwidth = 64,
    .maximum_index_bitwidth = 64,
    .offset_bitwidth = 64,
    .max_workgroup_size = {.x = 1024, .y = 1024, .z = 1024},
    .max_flat_workgroup_size = 1024,
    .max_workgroup_storage_bytes = 32768,
    .subgroup_size = 32,
    // LLVM address spaces of AIR pointers.
    .memory_spaces =
        {
            .generic = 1,
            .global = 1,
            .workgroup = 3,
            .constant = 2,
            .private_memory = 0,
            .host = UINT32_MAX,
            .descriptor = 1,
        },
};

static const loom_target_export_plan_t kAirKernelExportPlan = {
    .name = IREE_SVL("air-hal-kernel"),
    .abi_kind = LOOM_TARGET_ABI_HAL_KERNEL,
    .linkage = LOOM_TARGET_LINKAGE_DEFAULT,
};

static const loom_target_config_t kAirCoreConfig = {
    .name = IREE_SVL("air.core"),
    .schedule_model_stable_id = LOOM_AIR_CORE_STABLE_ID,
    .contract_set =
        {
            .stable_id = LOOM_AIR_CORE_STABLE_ID,
            .spelling = IREE_SVL("air.core"),
        },
};

const loom_target_bundle_t loom_air_low_target_bundle_apple7 = {
    .name = IREE_SVL("air-apple7"),
    .snapshot = &kAirApple7Snapshot,
    .export_plan = &kAirKernelExportPlan,
    .config = &kAirCoreConfig,
};

static const loom_target_bundle_t* const kAirTargetBundleValues[] = {
    NULL,
    &loom_air_low_target_bundle_apple7,
};

const loom_target_bundle_table_t loom_air_target_bundles = {
    .values = kAirTargetBundleValues,
    .count = IREE_ARRAYSIZE(kAirTargetBundleValues),
};

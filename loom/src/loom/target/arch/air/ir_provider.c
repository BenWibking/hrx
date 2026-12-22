// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loom/target/arch/air/ir_provider.h"

#include "loom/target/arch/air/descriptors/low_registry.h"
#include "loom/target/arch/air/ops/ops.h"
#include "loom/target/arch/air/ops/registry.h"

const loom_target_provider_t loom_air_ir_target_provider = {
    .register_context = loom_air_ops_register_dialect,
    .initialize_low_descriptor_registry =
        loom_air_low_descriptor_registry_initialize,
    .target_fact_type = &loom_air_target_fact_type,
};

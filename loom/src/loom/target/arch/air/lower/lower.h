// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// AIR source-to-low lowering policy.

#ifndef LOOM_TARGET_ARCH_AIR_LOWER_LOWER_H_
#define LOOM_TARGET_ARCH_AIR_LOWER_LOWER_H_

#include "loom/codegen/low/lower/lower.h"

#ifdef __cplusplus
extern "C" {
#endif

// Initializes a target-owned registry mapping AIR target-contract keys to their
// source-to-low lowering policies.
//
// Scalars map to registers of their own width, with index and offset values in
// 64 bits. Buffers and views map to pointers into the address space named by
// their reference facts. Kernel buffers become HAL binding resources and other
// kernel arguments remain direct values.
void loom_air_low_lower_policy_registry_initialize(
    loom_low_lower_policy_registry_t* out_registry);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // LOOM_TARGET_ARCH_AIR_LOWER_LOWER_H_

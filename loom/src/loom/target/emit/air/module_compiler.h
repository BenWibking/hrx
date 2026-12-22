// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Compiles structured Low kernels into one Metal library.

#ifndef LOOM_TARGET_EMIT_AIR_MODULE_COMPILER_H_
#define LOOM_TARGET_EMIT_AIR_MODULE_COMPILER_H_

#include "loom/target/provider.h"

#ifdef __cplusplus
extern "C" {
#endif

// Emits every AIR kernel of a module as a metallib.
extern const loom_target_emitter_t loom_air_module_emitter;

// Provider contributing |loom_air_module_emitter|.
extern const loom_target_provider_t loom_air_module_provider;

// AIR target and emitter providers.
extern const loom_target_provider_set_t loom_air_compiler_provider_set;

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // LOOM_TARGET_EMIT_AIR_MODULE_COMPILER_H_

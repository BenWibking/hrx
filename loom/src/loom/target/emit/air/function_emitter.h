// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Emission of one structured Low kernel as an AIR function.

#ifndef LOOM_TARGET_EMIT_AIR_FUNCTION_EMITTER_H_
#define LOOM_TARGET_EMIT_AIR_FUNCTION_EMITTER_H_

#include "iree/base/api.h"
#include "iree/base/internal/arena.h"
#include "iree/hal/driver/metal/image/image.h"
#include "loom/error/emitter.h"
#include "loom/ir/ir.h"
#include "loom/target/emit/air/module_builder.h"

#ifdef __cplusplus
extern "C" {
#endif

// Emits verified low.kernel.def |kernel_op| exported as |name| into |builder|.
// |arena| retains the parameters of |out_kernel|. Semantic rejection returns OK
// with |out_accepted| false after a diagnostic; the builder is then unusable.
iree_status_t loom_air_emit_kernel(loom_module_t* module, loom_op_t* kernel_op,
                                   iree_string_view_t name,
                                   iree_diagnostic_emitter_t diagnostic_emitter,
                                   iree_arena_allocator_t* arena,
                                   loom_air_module_builder_t* builder,
                                   bool* out_accepted,
                                   iree_hal_metal_image_kernel_t* out_kernel);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // LOOM_TARGET_EMIT_AIR_FUNCTION_EMITTER_H_

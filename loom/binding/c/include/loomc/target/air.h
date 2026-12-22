// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LOOMC_TARGET_AIR_H_
#define LOOMC_TARGET_AIR_H_

#include "loomc/target.h"

/// @file
/// Apple GPU compiler package.
///
/// The package compiles kernels to Apple's AIR and emits Metal libraries that
/// MTLDevice.newLibraryWithData accepts after the kernel record is removed.
/// Compilation and emission require no live device, Metal framework, or Apple
/// toolchain.

#ifdef __cplusplus
extern "C" {
#endif

/// Metal library artifact format: a Metal library followed by a record of each
/// kernel's threadgroup size and argument block.
///
/// MTLDevice.newLibraryWithData needs only the library, which
/// `iree_hal_metal_image_parse` separates from the record.
#define LOOMC_ARTIFACT_FORMAT_METALLIB "metallib"

/// Creates a target environment containing the AIR compiler and emitter.
///
/// @param allocator Host allocator used for target-environment storage.
/// @param out_target_environment Receives one retained environment on success.
/// @return OK when the target environment was created.
///
/// @ownership
/// The caller releases the returned reference with
/// `loomc_target_environment_release`. The environment may be shared across
/// compiler instances and worker threads.
LOOMC_API_EXPORT loomc_status_t loomc_target_environment_create_air(
    loomc_allocator_t allocator,
    loomc_target_environment_t** out_target_environment);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // LOOMC_TARGET_AIR_H_

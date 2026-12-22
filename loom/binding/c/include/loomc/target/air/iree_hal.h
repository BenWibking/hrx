// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LOOMC_TARGET_AIR_IREE_HAL_H_
#define LOOMC_TARGET_AIR_IREE_HAL_H_

#include "loomc/target/iree_hal.h"

/// @file
/// Apple GPU target selection for IREE HAL devices.

#ifdef __cplusplus
extern "C" {
#endif

/// Returns the generic IREE HAL router provider for Metal devices.
///
/// The provider handles devices with an executable target of the `air` family
/// and selects the compiler profile named by the target's key.
///
/// @return Process-lifetime provider descriptor. The returned pointer is
/// immutable and may be placed directly in a
/// `loomc_iree_hal_target_options_t::providers` array.
LOOMC_API_EXPORT const loomc_iree_hal_target_provider_t*
loomc_air_iree_hal_target_provider(void);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // LOOMC_TARGET_AIR_IREE_HAL_H_

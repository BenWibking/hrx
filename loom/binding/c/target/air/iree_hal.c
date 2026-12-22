// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loomc/target/air/iree_hal.h"

#include "diagnostic.h"
#include "loom/target/selection.h"
#include "loomc/iree.h"
#include "result.h"
#include "target.h"

static loomc_status_t loomc_air_iree_hal_fail(loomc_result_t* result,
                                              loomc_status_t status) {
  return loomc_result_fail_status_diagnostic_consume(
      result, NULL, LOOMC_DIAGNOSTIC_SEVERITY_ERROR,
      loomc_make_cstring_view("AIR/IREE_HAL"), status);
}

static bool loomc_air_iree_hal_is_supported(
    const loomc_iree_hal_target_options_t* options) {
  if (options->target_profile) {
    const loom_target_profile_t* profile =
        loomc_target_profile_loom_target_profile(options->target_profile);
    return profile && profile->type &&
           iree_string_view_equal(profile->type->name, IREE_SV("air"));
  }
  const iree_hal_device_spec_t* device_spec =
      iree_hal_device_spec(options->device);
  if (!device_spec) {
    return false;
  }
  const iree_hal_executable_target_selection_t selection = {
      .family = IREE_SV("air"),
      .physical_device_affinity = options->physical_device_affinity,
  };
  return iree_hal_device_spec_select_executable_target(device_spec, &selection)
             .outcome != IREE_HAL_EXECUTABLE_TARGET_SELECTION_OUTCOME_NO_MATCH;
}

// Selects the device's executable target, restricted to the one that runs
// |requested_profile| if there is one.
static loomc_status_t loomc_air_iree_hal_select_executable_target(
    const loomc_iree_hal_target_options_t* options,
    const iree_hal_executable_target_t** out_target) {
  *out_target = NULL;
  const iree_hal_device_spec_t* device_spec =
      iree_hal_device_spec(options->device);
  if (!device_spec) {
    return loomc_make_status(LOOMC_STATUS_UNAVAILABLE,
                             "IREE HAL device does not describe itself");
  }
  iree_hal_executable_target_selection_t selection = {
      .family = IREE_SV("air"),
      .physical_device_affinity = options->physical_device_affinity,
  };
  if (options->target_profile) {
    // Bundles are named for the family and the key: `air-apple7`.
    iree_string_view_t name =
        loomc_target_profile_loom_target_profile(options->target_profile)
            ->target_bundle->name;
    iree_string_view_consume_prefix(&name, IREE_SV("air-"));
    selection.target_key = name;
  }
  const iree_hal_executable_target_selection_result_t result =
      iree_hal_device_spec_select_executable_target(device_spec, &selection);
  switch (result.outcome) {
    case IREE_HAL_EXECUTABLE_TARGET_SELECTION_OUTCOME_NO_MATCH:
      return loomc_make_status(LOOMC_STATUS_UNAVAILABLE,
                               "IREE HAL device cannot run the AIR profile");
    case IREE_HAL_EXECUTABLE_TARGET_SELECTION_OUTCOME_AMBIGUOUS:
      return loomc_make_status(
          LOOMC_STATUS_FAILED_PRECONDITION,
          "IREE HAL device has several AIR targets; select a physical device");
    default:
      *out_target = result.target;
      return loomc_ok_status();
  }
}

// Creates the profile named by the key of |target|.
static loomc_status_t loomc_air_iree_hal_create_profile(
    loomc_target_environment_t* target_environment,
    loomc_string_view_t identifier, const iree_hal_executable_target_t* target,
    loomc_allocator_t allocator, loomc_target_profile_t** out_profile) {
  const loom_target_specification_t specification = {
      .family = target->family,
      .selector = target->target_key,
  };
  const loom_target_profile_t* profile = NULL;
  LOOMC_RETURN_IF_ERROR(
      loomc_status_from_iree(loom_target_environment_select_profile(
          loomc_target_environment_loom_target_environment(target_environment),
          &specification, &profile)));
  if (loomc_string_view_is_empty(identifier)) {
    identifier = loomc_string_view_from_iree(profile->target_bundle->name);
  }
  // Named profiles have process lifetime and are never modified.
  return loomc_target_profile_create(target_environment, identifier,
                                     (loom_target_profile_t*)profile, NULL,
                                     allocator, out_profile);
}

static loomc_status_t loomc_air_iree_hal_provider_select_target(
    void* user_data, loomc_target_environment_t* target_environment,
    const loomc_iree_hal_target_options_t* options, loomc_allocator_t allocator,
    bool* out_supported, loomc_iree_hal_target_selection_t* out_selection,
    loomc_result_t** out_result) {
  (void)user_data;
  *out_supported = loomc_air_iree_hal_is_supported(options);
  *out_selection = (loomc_iree_hal_target_selection_t){0};
  *out_result = NULL;
  if (!*out_supported) {
    return loomc_ok_status();
  }
  if (options->target_profile) {
    LOOMC_RETURN_IF_ERROR(loomc_target_profile_validate_environment(
        options->target_profile, target_environment));
  }

  loomc_result_t* result = NULL;
  LOOMC_RETURN_IF_ERROR(loomc_result_create(
      LOOMC_STATUS_OK, LOOMC_SOURCE_RETENTION_EXACT, allocator, &result));
  loomc_iree_hal_target_selection_t selection = {0};
  loomc_status_t status = loomc_air_iree_hal_select_executable_target(
      options, &selection.executable_target);
  if (loomc_status_is_ok(status)) {
    if (options->target_profile) {
      loomc_target_profile_retain(options->target_profile);
      selection.target_profile = options->target_profile;
    } else {
      status = loomc_air_iree_hal_create_profile(
          target_environment, options->identifier, selection.executable_target,
          allocator, &selection.target_profile);
    }
  }
  if (loomc_status_is_ok(status)) {
    *out_selection = selection;
  } else {
    status = loomc_air_iree_hal_fail(result, status);
  }
  if (loomc_status_is_ok(status)) {
    *out_result = result;
  } else {
    loomc_result_release(result);
  }
  return status;
}

const loomc_iree_hal_target_provider_t* loomc_air_iree_hal_target_provider(
    void) {
  static const loomc_iree_hal_target_provider_t provider = {
      .name = {"air.iree_hal.metal", 18},
      .select_target = loomc_air_iree_hal_provider_select_target,
  };
  return &provider;
}

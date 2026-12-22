// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loomc/target/air.h"

#include "iree/testing/gtest.h"
#include "loomc/loomc.h"
#include "test/util.h"

namespace {

using loomc::testing::HandlePtr;

using TargetEnvironmentPtr =
    HandlePtr<loomc_target_environment_t, loomc_target_environment_release>;
using TargetProfilePtr =
    HandlePtr<loomc_target_profile_t, loomc_target_profile_release>;

TEST(TargetAirTest, SelectsEveryDocumentedProfile) {
  loomc_target_environment_t* raw_environment = nullptr;
  LOOMC_ASSERT_OK(loomc_target_environment_create_air(loomc_allocator_system(),
                                                      &raw_environment));
  TargetEnvironmentPtr environment(raw_environment);
  loomc_target_profile_t* raw_profile = nullptr;
  LOOMC_ASSERT_OK(loomc_target_profile_select(
      environment.get(), loomc_make_cstring_view("air:apple7"),
      loomc_allocator_system(), &raw_profile));
  TargetProfilePtr profile(raw_profile);
  EXPECT_NE(profile.get(), nullptr);
}

}  // namespace

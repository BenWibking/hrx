// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/image/image.h"

#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "iree/testing/gtest.h"
#include "iree/testing/status_matchers.h"

namespace {

using ::iree::testing::status::StatusIs;

constexpr auto kBinding = IREE_HAL_METAL_IMAGE_PARAMETER_KIND_BINDING;
constexpr auto kConstant = IREE_HAL_METAL_IMAGE_PARAMETER_KIND_CONSTANT;

struct ImageFields {
  // Two kernels; the second takes no arguments.
  iree_hal_metal_image_parameter_t parameters[3] = {
      {kBinding, 8, 0}, {kConstant, 4, 8}, {kBinding, 8, 16}};
  iree_hal_metal_image_kernel_t kernels[2] = {
      {IREE_SV("scale"), {64, 2, 1}, 24, 3, parameters},
      {IREE_SV("idle"), {1, 1, 1}, 0, 0, nullptr}};
  iree_hal_metal_image_t image = {
      iree_make_const_byte_span("MTLB-library", 12), 7, 2, 8, 2, kernels};

  iree_status_t Write(std::string* out_contents) {
    iree_byte_span_t contents;
    IREE_RETURN_IF_ERROR(
        iree_hal_metal_image_write(&image, iree_allocator_system(), &contents));
    out_contents->assign(reinterpret_cast<const char*>(contents.data),
                         contents.data_length);
    iree_allocator_free(iree_allocator_system(), contents.data);
    return iree_ok_status();
  }

  static iree_status_t Parse(const std::string& contents) {
    iree_hal_metal_image_t* parsed = nullptr;
    iree_status_t status = iree_hal_metal_image_parse(
        iree_make_const_byte_span(contents.data(), contents.size()),
        iree_allocator_system(), &parsed);
    iree_allocator_free(iree_allocator_system(), parsed);
    return status;
  }
};

class ImageTest : public ::testing::Test, protected ImageFields {};

TEST_F(ImageTest, RoundTrips) {
  std::string contents;
  IREE_ASSERT_OK(Write(&contents));
  iree_hal_metal_image_t* parsed = nullptr;
  IREE_ASSERT_OK(iree_hal_metal_image_parse(
      iree_make_const_byte_span(contents.data(), contents.size()),
      iree_allocator_system(), &parsed));
  // The library is a prefix, so tools that ignore the record can read it.
  EXPECT_EQ(parsed->library.data,
            reinterpret_cast<const uint8_t*>(contents.data()));
  EXPECT_EQ(parsed->library.data_length, 12u);
  EXPECT_EQ(parsed->minimum_gpu_family, 7u);
  EXPECT_EQ(parsed->air_version_major, 2u);
  EXPECT_EQ(parsed->air_version_minor, 8u);
  ASSERT_EQ(parsed->kernel_count, 2u);
  const iree_hal_metal_image_kernel_t& scale = parsed->kernels[0];
  EXPECT_TRUE(iree_string_view_equal(scale.name, IREE_SV("scale")));
  EXPECT_EQ(scale.threadgroup_size[0], 64u);
  EXPECT_EQ(scale.threadgroup_size[1], 2u);
  EXPECT_EQ(scale.threadgroup_size[2], 1u);
  EXPECT_EQ(scale.argument_byte_length, 24u);
  ASSERT_EQ(scale.parameter_count, 3u);
  for (size_t i = 0; i < 3; ++i) {
    EXPECT_EQ(scale.parameters[i].kind, parameters[i].kind);
    EXPECT_EQ(scale.parameters[i].byte_length, parameters[i].byte_length);
    EXPECT_EQ(scale.parameters[i].byte_offset, parameters[i].byte_offset);
  }
  EXPECT_TRUE(iree_string_view_equal(parsed->kernels[1].name, IREE_SV("idle")));
  EXPECT_EQ(parsed->kernels[1].parameter_count, 0u);
  iree_allocator_free(iree_allocator_system(), parsed);
}

// The writer and the reader share verification, so checking one covers both.
TEST_F(ImageTest, RejectsInconsistentKernels) {
  const struct {
    const char* name;
    std::function<void(ImageFields*)> change;
  } cases[] = {
      {"empty library", [](ImageFields* t) { t->image.library = {}; }},
      {"no GPU family",
       [](ImageFields* t) { t->image.minimum_gpu_family = 0; }},
      {"no kernels", [](ImageFields* t) { t->image.kernel_count = 0; }},
      {"unnamed", [](ImageFields* t) { t->kernels[1].name = {}; }},
      {"duplicate name",
       [](ImageFields* t) { t->kernels[1].name = t->kernels[0].name; }},
      {"zero threads",
       [](ImageFields* t) { t->kernels[0].threadgroup_size[2] = 0; }},
      {"too many threads",
       [](ImageFields* t) {
         t->kernels[0].threadgroup_size[0] = 1u << 31;
         t->kernels[0].threadgroup_size[2] = 1u << 31;
       }},
      {"unaligned block",
       [](ImageFields* t) { t->kernels[0].argument_byte_length = 28; }},
      {"oversized block",
       [](ImageFields* t) { t->kernels[0].argument_byte_length = 4104; }},
      {"past the block",
       [](ImageFields* t) { t->kernels[0].argument_byte_length = 16; }},
      {"unknown kind",
       [](ImageFields* t) {
         t->parameters[1].kind = (iree_hal_metal_image_parameter_kind_t)2;
       }},
      {"narrow binding",
       [](ImageFields* t) { t->parameters[0].byte_length = 4; }},
      {"empty constant",
       [](ImageFields* t) { t->parameters[1].byte_length = 0; }},
      {"odd constant",
       [](ImageFields* t) { t->parameters[1].byte_length = 3; }},
      {"wide constant",
       [](ImageFields* t) { t->parameters[1].byte_length = 16; }},
      {"unaligned", [](ImageFields* t) { t->parameters[1].byte_offset = 10; }},
      {"overlapping", [](ImageFields* t) { t->parameters[1].byte_offset = 4; }},
      {"offset near the limit",
       [](ImageFields* t) { t->parameters[2].byte_offset = UINT32_MAX - 7; }},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.name);
    ImageFields copy;
    test_case.change(&copy);
    std::string contents;
    EXPECT_THAT(copy.Write(&contents),
                StatusIs(iree::StatusCode::kInvalidArgument));
  }
}

TEST_F(ImageTest, RejectsDamagedContents) {
  std::string contents;
  IREE_ASSERT_OK(Write(&contents));
  // Without its record the library alone is not an image.
  EXPECT_THAT(Parse(contents.substr(0, 12)),
              StatusIs(iree::StatusCode::kInvalidArgument));
  // Truncating the front removes library and then record bytes.
  for (size_t i = 12; i <= contents.size(); ++i) {
    EXPECT_THAT(Parse(contents.substr(i)),
                StatusIs(iree::StatusCode::kInvalidArgument))
        << i;
  }
  std::string newer = contents;
  newer[newer.size() - 12] = 2;
  EXPECT_THAT(Parse(newer), StatusIs(iree::StatusCode::kIncompatible));
  // Tables and names must account for the whole record.
  const size_t header = 12;
  for (size_t field : {header + 8, header + 12, header + 16, header + 36}) {
    for (int delta : {-1, 1}) {
      std::string changed = contents;
      changed[field] += delta;
      EXPECT_THAT(Parse(changed), StatusIs(iree::StatusCode::kInvalidArgument))
          << field << " by " << delta;
    }
  }
}

}  // namespace

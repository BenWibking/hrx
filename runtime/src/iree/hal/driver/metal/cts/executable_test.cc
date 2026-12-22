// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Loading and reflection of Metal kernel images.

#include <string>

#include "iree/base/api.h"
#include "iree/hal/api.h"
#include "iree/hal/cts/util/registry.h"
#include "iree/hal/cts/util/test_base.h"
#include "iree/hal/driver/metal/image/image.h"
#include "iree/testing/gtest.h"
#include "iree/testing/status_matchers.h"

namespace iree::hal::cts {
namespace {

using ::testing::HasSubstr;

class MetalExecutableTest : public CtsTestBase<> {
 protected:
  // Attempts to load |contents| for the target under test.
  iree_status_t Load(iree_const_byte_span_t contents,
                     iree_hal_executable_t** out_executable) {
    const iree_hal_queue_family_t* family =
        iree_hal_device_queue_family(device_, 0);
    iree_hal_executable_target_selection_result_t selection;
    IREE_RETURN_IF_ERROR(SelectExecutableTarget(family, &selection));
    return LoadExecutable(family, selection.target,
                          IREE_HAL_EXECUTABLE_LOAD_FLAG_NONE, contents,
                          out_executable);
  }

  // Loads "executable_test.bin" after |edit| changes its record.
  template <typename Edit>
  iree_status_t LoadEdited(Edit edit, iree_hal_executable_t** out_executable) {
    iree_hal_metal_image_t* image = nullptr;
    IREE_RETURN_IF_ERROR(iree_hal_metal_image_parse(
        executable_data(IREE_SV("executable_test.bin")),
        iree_allocator_system(), &image));
    iree_hal_metal_image_kernel_t kernel = image->kernels[0];
    iree_hal_metal_image_t edited = *image;
    edited.kernels = &kernel;
    edit(edited, kernel);
    iree_byte_span_t contents = iree_byte_span_empty();
    iree_status_t status =
        iree_hal_metal_image_write(&edited, iree_allocator_system(), &contents);
    if (iree_status_is_ok(status)) {
      status = Load(iree_const_cast_byte_span(contents), out_executable);
    }
    iree_allocator_free(iree_allocator_system(), contents.data);
    iree_allocator_free(iree_allocator_system(), image);
    return status;
  }

  // Returns the text of |status| and frees it.
  static std::string Message(iree_status_t status) {
    return Status(std::move(status)).ToString();
  }
};

TEST_P(MetalExecutableTest, ReportsParameters) {
  iree_hal_executable_t* executable = nullptr;
  IREE_ASSERT_OK(Load(executable_data(IREE_SV("reflection.bin")), &executable));
  const iree_hal_executable_function_t function =
      iree_hal_executable_function_from_index(0);
  iree_hal_executable_function_info_t info;
  IREE_ASSERT_OK(
      iree_hal_executable_function_info(executable, function, &info));
  EXPECT_EQ(std::string(info.name.data, info.name.size), "mixed_arguments");
  EXPECT_EQ(info.workgroup_size[0], 64u);
  EXPECT_EQ(info.binding_count, 2u);
  ASSERT_EQ(info.parameter_count, 8u);
  EXPECT_EQ(info.constant_byte_length, 23u);
  EXPECT_GE(info.maximum_workgroup_invocations, 64u);

  constexpr auto kBinding = IREE_HAL_EXECUTABLE_FUNCTION_PARAMETER_TYPE_BINDING;
  constexpr auto kConstant =
      IREE_HAL_EXECUTABLE_FUNCTION_PARAMETER_TYPE_CONSTANT;
  // i8, buffer, i64, i1, i16, f32, buffer, i32.
  const iree_hal_executable_function_parameter_t expected[] = {
      {.type = kConstant, .size = 1, .offset = 0, .native_abi_offset = 0},
      {.type = kBinding, .size = 8, .offset = 0, .native_abi_offset = 8},
      {.type = kConstant, .size = 8, .offset = 1, .native_abi_offset = 16},
      {.type = kConstant, .size = 4, .offset = 9, .native_abi_offset = 24},
      {.type = kConstant, .size = 2, .offset = 13, .native_abi_offset = 28},
      {.type = kConstant, .size = 4, .offset = 15, .native_abi_offset = 32},
      {.type = kBinding, .size = 8, .offset = 1, .native_abi_offset = 40},
      {.type = kConstant, .size = 4, .offset = 19, .native_abi_offset = 48},
  };
  iree_hal_executable_function_parameter_t actual[IREE_ARRAYSIZE(expected)];
  IREE_ASSERT_OK(iree_hal_executable_function_parameters(
      executable, function, IREE_ARRAYSIZE(actual), actual));
  for (size_t i = 0; i < IREE_ARRAYSIZE(expected); ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(actual[i].type, expected[i].type);
    EXPECT_EQ(actual[i].size, expected[i].size);
    EXPECT_EQ(actual[i].offset, expected[i].offset);
    EXPECT_EQ(actual[i].native_abi_offset, expected[i].native_abi_offset);
  }
  iree_hal_executable_release(executable);
}

TEST_P(MetalExecutableTest, RejectsNewerGpuFamily) {
  iree_hal_executable_t* executable = nullptr;
  iree_status_t status = LoadEdited(
      [](iree_hal_metal_image_t& image, iree_hal_metal_image_kernel_t& kernel) {
        image.minimum_gpu_family = 99;
      },
      &executable);
  EXPECT_EQ(iree_status_code(status), IREE_STATUS_INCOMPATIBLE);
  EXPECT_THAT(Message(status), HasSubstr("GPU family 99"));
  EXPECT_EQ(executable, nullptr);
}

TEST_P(MetalExecutableTest, RejectsKernelMissingFromLibrary) {
  iree_hal_executable_t* executable = nullptr;
  iree_status_t status = LoadEdited(
      [](iree_hal_metal_image_t& image, iree_hal_metal_image_kernel_t& kernel) {
        kernel.name = IREE_SV("absent");
      },
      &executable);
  EXPECT_EQ(iree_status_code(status), IREE_STATUS_INVALID_ARGUMENT);
  EXPECT_THAT(Message(status), HasSubstr("'absent'"));
  EXPECT_EQ(executable, nullptr);
}

TEST_P(MetalExecutableTest, RejectsOversizedThreadgroup) {
  iree_hal_executable_t* executable = nullptr;
  iree_status_t status = LoadEdited(
      [](iree_hal_metal_image_t& image, iree_hal_metal_image_kernel_t& kernel) {
        kernel.threadgroup_size[0] = 1 << 20;
      },
      &executable);
  EXPECT_EQ(iree_status_code(status), IREE_STATUS_INCOMPATIBLE);
  EXPECT_THAT(Message(status), HasSubstr("'export0'"));
  EXPECT_EQ(executable, nullptr);
}

TEST_P(MetalExecutableTest, RejectsInvalidLibrary) {
  const uint8_t garbage[64] = {1, 2, 3};
  iree_hal_executable_t* executable = nullptr;
  iree_status_t status = LoadEdited(
      [&](iree_hal_metal_image_t& image,
          iree_hal_metal_image_kernel_t& kernel) {
        image.library = iree_make_const_byte_span(garbage, sizeof(garbage));
      },
      &executable);
  IREE_EXPECT_STATUS_IS(IREE_STATUS_INVALID_ARGUMENT, status);
  EXPECT_EQ(executable, nullptr);
}

TEST_P(MetalExecutableTest, RejectsLibraryWithoutRecord) {
  iree_const_byte_span_t contents =
      executable_data(IREE_SV("executable_test.bin"));
  --contents.data_length;
  iree_hal_executable_t* executable = nullptr;
  EXPECT_FALSE(Status(Load(contents, &executable)).ok());
  EXPECT_EQ(executable, nullptr);
}

CTS_REGISTER_EXECUTABLE_TEST_SUITE(MetalExecutableTest);

}  // namespace
}  // namespace iree::hal::cts

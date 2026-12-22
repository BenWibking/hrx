// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Executes AIR modules built directly with the module builder.

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "iree/base/internal/arena.h"
#include "iree/testing/gtest.h"
#include "iree/testing/status_matchers.h"
#include "loom/target/air/test/metal_host.h"
#include "loom/target/emit/air/metallib_writer.h"
#include "loom/target/emit/air/module_builder.h"

namespace {

using ::iree::testing::status::StatusIs;

constexpr uint32_t k64[] = {64, 1, 1};

class BuilderExecutionTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    iree_status_t status =
        loom_metal_host_create(iree_allocator_system(), &host_);
    if (!iree_status_is_ok(status)) {
      iree_status_fprint(stderr, status);
      iree_status_free(status);
    } else {
      const iree_string_view_t description = loom_metal_host_description(host_);
      fprintf(stderr, "Metal host: %.*s\n", (int)description.size,
              description.data);
    }
  }
  static void TearDownTestSuite() {
    loom_metal_host_destroy(host_);
    host_ = nullptr;
  }

  void SetUp() override {
    ASSERT_NE(host_, nullptr) << "This test requires a Metal 4 device";
    iree_arena_block_pool_initialize(32 * 1024, iree_allocator_system(),
                                     &block_pool_);
    iree_arena_initialize(&block_pool_, &arena_);
    loom_air_module_builder_initialize(&arena_, &module_);
    IREE_ASSERT_OK(loom_air_type_void(&module_, &void_type_));
    IREE_ASSERT_OK(loom_air_type_integer(&module_, 1, &i1_type_));
    IREE_ASSERT_OK(loom_air_type_integer(&module_, 32, &i32_type_));
    IREE_ASSERT_OK(loom_air_type_integer(&module_, 64, &i64_type_));
  }
  void TearDown() override {
    loom_metal_library_destroy(library_);
    iree_arena_deinitialize(&arena_);
    iree_arena_block_pool_deinitialize(&block_pool_);
  }

  loom_air_value_t I32(int64_t value) {
    loom_air_value_t result = 0;
    IREE_CHECK_OK(
        loom_air_constant_integer(&module_, i32_type_, value, &result));
    return result;
  }
  loom_air_value_t I64(int64_t value) {
    loom_air_value_t result = 0;
    IREE_CHECK_OK(
        loom_air_constant_integer(&module_, i64_type_, value, &result));
    return result;
  }
  loom_air_value_t Binary(loom_air_function_builder_t* function,
                          loom_air_binary_opcode_t opcode, loom_air_value_t lhs,
                          loom_air_value_t rhs) {
    loom_air_value_t result = 0;
    IREE_CHECK_OK(loom_air_build_binary(function, opcode, lhs, rhs,
                                        LOOM_AIR_FASTMATH_FLAG_NONE, &result));
    return result;
  }
  loom_air_value_t Extract(loom_air_function_builder_t* function,
                           loom_air_value_t vector, int64_t index) {
    loom_air_value_t result = 0;
    IREE_CHECK_OK(
        loom_air_build_extract_element(function, vector, I64(index), &result));
    return result;
  }
  // Loads the |ordinal|-th 64-bit word of the root block.
  loom_air_value_t LoadRoot(loom_air_function_builder_t* function,
                            int64_t ordinal) {
    const loom_air_value_t index = I64(ordinal);
    loom_air_value_t pointer = 0;
    IREE_CHECK_OK(loom_air_build_gep(function, i64_type_,
                                     loom_air_function_parameter(function, 0),
                                     &index, 1, &pointer));
    loom_air_value_t result = 0;
    IREE_CHECK_OK(
        loom_air_build_load(function, i64_type_, pointer, 8, &result));
    return result;
  }
  // Computes a typed device pointer to i32 element |index| of |address|.
  loom_air_value_t DevicePointer(loom_air_function_builder_t* function,
                                 loom_air_value_t address,
                                 loom_air_value_t index) {
    loom_air_value_t wide = 0;
    IREE_CHECK_OK(loom_air_build_cast(function, LOOM_AIR_CAST_ZEXT, index,
                                      i64_type_, &wide));
    const loom_air_value_t offset =
        Binary(function, LOOM_AIR_BINARY_SHL, wide, I64(2));
    const loom_air_value_t sum =
        Binary(function, LOOM_AIR_BINARY_ADD, address, offset);
    loom_air_type_t pointer_type = 0;
    IREE_CHECK_OK(loom_air_type_pointer(
        &module_, i32_type_, LOOM_AIR_ADDRESS_SPACE_DEVICE, &pointer_type));
    loom_air_value_t pointer = 0;
    IREE_CHECK_OK(loom_air_build_cast(function, LOOM_AIR_CAST_INTTOPTR, sum,
                                      pointer_type, &pointer));
    return pointer;
  }

  std::string Serialize(std::vector<iree_string_view_t> names) {
    iree_byte_span_t bitcode = iree_byte_span_empty();
    IREE_CHECK_OK(loom_air_module_builder_serialize(
        &module_, iree_allocator_system(), &bitcode));
    // Apple's binary tools require padded wrappers even though Metal does not.
    EXPECT_EQ(bitcode.data_length % 16, 0u);
    iree_byte_span_t metallib = iree_byte_span_empty();
    std::vector<loom_air_metallib_function_t> functions;
    for (iree_string_view_t name : names) {
      functions.push_back({name, iree_const_cast_byte_span(bitcode)});
    }
    IREE_CHECK_OK(loom_air_metallib_write(functions.data(), functions.size(),
                                          iree_allocator_system(), &metallib));
    std::string result(reinterpret_cast<const char*>(metallib.data),
                       metallib.data_length);
    iree_allocator_free(iree_allocator_system(), bitcode.data);
    iree_allocator_free(iree_allocator_system(), metallib.data);
    if (const char* directory = getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
      const std::string path =
          std::string(directory) + "/" +
          ::testing::UnitTest::GetInstance()->current_test_info()->name() +
          ".metallib";
      if (FILE* file = fopen(path.c_str(), "wb")) {
        fwrite(result.data(), 1, result.size(), file);
        fclose(file);
      }
    }
    return result;
  }

  iree_status_t Load(std::vector<iree_string_view_t> names) {
    const std::string metallib = Serialize(names);
    return loom_metal_library_create(
        host_, iree_make_const_byte_span(metallib.data(), metallib.size()),
        &library_);
  }

  // Builds the design's minimal kernel:
  //   out[i] = in[i] * 3 + i + simd_sum(1)
  void BuildSaxpy(iree_string_view_t name) {
    const loom_air_kernel_options_t options = {
        /*.name=*/name,
        /*.threadgroup_size=*/{64, 1, 1},
        /*.builtin_mask=*/
        (1u << LOOM_AIR_KERNEL_BUILTIN_THREADGROUP_POSITION) |
            (1u << LOOM_AIR_KERNEL_BUILTIN_THREAD_POSITION_IN_THREADGROUP),
    };
    loom_air_value_t storage = 0;
    IREE_ASSERT_OK(loom_air_global_threadgroup_bytes(
        &module_, IREE_SV("storage"), 64 * 4, 4, &storage));
    loom_air_function_builder_t function = {};
    IREE_ASSERT_OK(loom_air_kernel_begin(&module_, &options, &function));
    const loom_air_value_t group = Extract(
        &function,
        function.builtins[LOOM_AIR_KERNEL_BUILTIN_THREADGROUP_POSITION], 0);
    const loom_air_value_t local = Extract(
        &function,
        function
            .builtins[LOOM_AIR_KERNEL_BUILTIN_THREAD_POSITION_IN_THREADGROUP],
        0);
    const loom_air_value_t index =
        Binary(&function, LOOM_AIR_BINARY_ADD,
               Binary(&function, LOOM_AIR_BINARY_SHL, group, I32(6)), local);
    loom_air_type_t i32_threadgroup = 0;
    IREE_ASSERT_OK(loom_air_type_pointer(&module_, i32_type_,
                                         LOOM_AIR_ADDRESS_SPACE_THREADGROUP,
                                         &i32_threadgroup));
    loom_air_value_t typed_storage = 0;
    IREE_ASSERT_OK(loom_air_build_cast(&function, LOOM_AIR_CAST_BITCAST,
                                       storage, i32_threadgroup,
                                       &typed_storage));
    loom_air_value_t slot = 0;
    IREE_ASSERT_OK(loom_air_build_gep(&function, i32_type_, typed_storage,
                                      &local, 1, &slot));
    IREE_ASSERT_OK(loom_air_build_store(&function, index, slot, 4));

    const loom_air_type_t barrier_parameters[] = {i32_type_, i32_type_};
    loom_air_type_t barrier_type = 0;
    IREE_ASSERT_OK(loom_air_type_function(
        &module_, void_type_, barrier_parameters, 2, &barrier_type));
    loom_air_value_t barrier = 0;
    IREE_ASSERT_OK(loom_air_declare_function(
        &module_, IREE_SV("air.wg.barrier"), barrier_type,
        LOOM_AIR_FUNCTION_EFFECTS_CONVERGENT, &barrier));
    const loom_air_value_t barrier_arguments[] = {I32(2), I32(1)};
    IREE_ASSERT_OK(loom_air_build_call(
        &function, barrier_type, barrier, barrier_arguments, 2,
        LOOM_AIR_FASTMATH_FLAG_NONE, /*inout_value=*/nullptr));

    const loom_air_value_t in = LoadRoot(&function, 0);
    const loom_air_value_t out = LoadRoot(&function, 1);
    loom_air_value_t x = 0;
    IREE_ASSERT_OK(loom_air_build_load(
        &function, i32_type_, DevicePointer(&function, in, index), 4, &x));
    loom_air_value_t stored = 0;
    IREE_ASSERT_OK(loom_air_build_load(&function, i32_type_, slot, 4, &stored));
    loom_air_type_t sum_type = 0;
    IREE_ASSERT_OK(
        loom_air_type_function(&module_, i32_type_, &i32_type_, 1, &sum_type));
    loom_air_value_t simd_sum = 0;
    IREE_ASSERT_OK(loom_air_declare_function(
        &module_, IREE_SV("air.simd_sum.u.i32"), sum_type,
        LOOM_AIR_FUNCTION_EFFECTS_CONVERGENT, &simd_sum));
    const loom_air_value_t one = I32(1);
    loom_air_value_t lanes = 0;
    IREE_ASSERT_OK(loom_air_build_call(&function, sum_type, simd_sum, &one, 1,
                                       LOOM_AIR_FASTMATH_FLAG_NONE, &lanes));
    const loom_air_value_t result = Binary(
        &function, LOOM_AIR_BINARY_ADD,
        Binary(&function, LOOM_AIR_BINARY_ADD,
               Binary(&function, LOOM_AIR_BINARY_MUL, x, I32(3)), stored),
        lanes);
    IREE_ASSERT_OK(loom_air_build_store(
        &function, result, DevicePointer(&function, out, index), 4));
    IREE_ASSERT_OK(loom_air_build_return_void(&function));
    loom_air_function_end(&function);
  }

  static loom_metal_host_t* host_;
  iree_arena_block_pool_t block_pool_;
  iree_arena_allocator_t arena_;
  loom_air_module_builder_t module_;
  loom_air_type_t void_type_ = 0;
  loom_air_type_t i1_type_ = 0;
  loom_air_type_t i32_type_ = 0;
  loom_air_type_t i64_type_ = 0;
  loom_metal_library_t* library_ = nullptr;
};

loom_metal_host_t* BuilderExecutionTest::host_ = nullptr;

TEST_F(BuilderExecutionTest, Saxpy) {
  BuildSaxpy(IREE_SV("saxpy"));
  IREE_ASSERT_OK(Load({IREE_SV("saxpy")}));
  loom_metal_pipeline_t* pipeline = nullptr;
  IREE_ASSERT_OK(
      loom_metal_pipeline_create(library_, IREE_SV("saxpy"), k64, &pipeline));
  const loom_metal_pipeline_info_t info = loom_metal_pipeline_info(pipeline);
  EXPECT_EQ(info.static_threadgroup_memory_length, 256u);
  // Derived from the module's kernel attributes.
  EXPECT_EQ(info.max_total_threads_per_threadgroup, 64u);
  EXPECT_EQ(info.required_threadgroup_size[0], 64u);
  EXPECT_EQ(info.required_threadgroup_size[1], 1u);
  EXPECT_EQ(info.required_threadgroup_size[2], 1u);

  constexpr uint32_t kCount = 1024;
  loom_metal_buffer_t input = {};
  loom_metal_buffer_t output = {};
  IREE_ASSERT_OK(loom_metal_host_allocate(host_, kCount * 4, &input));
  IREE_ASSERT_OK(loom_metal_host_allocate(host_, kCount * 4, &output));
  for (uint32_t i = 0; i < kCount; ++i) {
    static_cast<uint32_t*>(input.contents)[i] = i * 7 + 1;
  }
  const uint64_t root[] = {input.device_address, output.device_address};
  const uint32_t groups[] = {kCount / 64, 1, 1};
  IREE_ASSERT_OK(loom_metal_host_begin(host_));
  IREE_ASSERT_OK(loom_metal_host_dispatch(
      host_, pipeline, iree_make_const_byte_span(root, sizeof(root)), groups,
      k64));
  IREE_ASSERT_OK(loom_metal_host_submit_and_wait(host_, nullptr));
  for (uint32_t i = 0; i < kCount; ++i) {
    ASSERT_EQ(static_cast<uint32_t*>(output.contents)[i],
              (i * 7 + 1) * 3 + i + info.simdgroup_width)
        << "element " << i;
  }
  loom_metal_pipeline_destroy(pipeline);
}

// All kernels in one library share a single bitcode module.
TEST_F(BuilderExecutionTest, MultipleKernelsShareOneModule) {
  BuildSaxpy(IREE_SV("first"));
  BuildSaxpy(IREE_SV("a_longer_second_name"));
  IREE_ASSERT_OK(Load({IREE_SV("first"), IREE_SV("a_longer_second_name")}));
  for (const char* name : {"first", "a_longer_second_name"}) {
    loom_metal_pipeline_t* pipeline = nullptr;
    IREE_ASSERT_OK(loom_metal_pipeline_create(
        library_, iree_make_cstring_view(name), k64, &pipeline))
        << name;
    loom_metal_pipeline_destroy(pipeline);
  }
  loom_metal_pipeline_t* missing = nullptr;
  EXPECT_THAT(
      loom_metal_pipeline_create(library_, IREE_SV("absent"), k64, &missing),
      StatusIs(iree::StatusCode::kNotFound));
}

// A loop exercises forward phi references, block placement, and private memory.
TEST_F(BuilderExecutionTest, LoopWithForwardPhis) {
  const loom_air_kernel_options_t options = {
      /*.name=*/IREE_SV("triangle"),
      /*.threadgroup_size=*/{32, 1, 1},
      /*.builtin_mask=*/
      1u << LOOM_AIR_KERNEL_BUILTIN_THREAD_POSITION_IN_GRID,
  };
  loom_air_function_builder_t function = {};
  IREE_ASSERT_OK(loom_air_kernel_begin(&module_, &options, &function));
  loom_air_value_t scratch = 0;
  IREE_ASSERT_OK(loom_air_build_alloca(&function, i32_type_, 4, &scratch));
  const loom_air_value_t index = Extract(
      &function,
      function.builtins[LOOM_AIR_KERNEL_BUILTIN_THREAD_POSITION_IN_GRID], 0);
  const loom_air_value_t out = LoadRoot(&function, 0);
  const loom_air_block_t entry = function.current_block;
  loom_air_block_t loop = 0;
  loom_air_block_t exit = 0;
  // Creation order deliberately differs from placement order.
  IREE_ASSERT_OK(loom_air_block_create(&function, &exit));
  IREE_ASSERT_OK(loom_air_block_create(&function, &loop));
  IREE_ASSERT_OK(loom_air_build_branch(&function, loop));
  loom_air_block_place(&function, loop);
  loom_air_value_t next_i = loom_air_value_reserve(&function);
  loom_air_value_t next_sum = loom_air_value_reserve(&function);
  const loom_air_phi_incoming_t i_incoming[] = {{I32(0), entry},
                                                {next_i, loop}};
  const loom_air_phi_incoming_t sum_incoming[] = {{I32(-5), entry},
                                                  {next_sum, loop}};
  loom_air_value_t i = 0;
  loom_air_value_t sum = 0;
  IREE_ASSERT_OK(loom_air_build_phi(&function, i32_type_, i_incoming, 2, &i));
  IREE_ASSERT_OK(
      loom_air_build_phi(&function, i32_type_, sum_incoming, 2, &sum));
  IREE_ASSERT_OK(loom_air_build_binary(&function, LOOM_AIR_BINARY_ADD, sum, i,
                                       LOOM_AIR_FASTMATH_FLAG_NONE, &next_sum));
  IREE_ASSERT_OK(loom_air_build_binary(&function, LOOM_AIR_BINARY_ADD, i,
                                       I32(1), LOOM_AIR_FASTMATH_FLAG_NONE,
                                       &next_i));
  loom_air_value_t again = 0;
  IREE_ASSERT_OK(loom_air_build_compare(&function, LOOM_AIR_PREDICATE_ICMP_ULE,
                                        next_i, index, &again));
  IREE_ASSERT_OK(
      loom_air_build_conditional_branch(&function, again, loop, exit));
  loom_air_block_place(&function, exit);
  IREE_ASSERT_OK(loom_air_build_store(&function, next_sum, scratch, 4));
  loom_air_value_t reloaded = 0;
  IREE_ASSERT_OK(
      loom_air_build_load(&function, i32_type_, scratch, 4, &reloaded));
  IREE_ASSERT_OK(loom_air_build_store(&function, reloaded,
                                      DevicePointer(&function, out, index), 4));
  IREE_ASSERT_OK(loom_air_build_return_void(&function));
  loom_air_function_end(&function);

  IREE_ASSERT_OK(Load({IREE_SV("triangle")}));
  loom_metal_pipeline_t* pipeline = nullptr;
  const uint32_t size[] = {32, 1, 1};
  IREE_ASSERT_OK(loom_metal_pipeline_create(library_, IREE_SV("triangle"), size,
                                            &pipeline));
  loom_metal_buffer_t output = {};
  IREE_ASSERT_OK(loom_metal_host_allocate(host_, 128 * 4, &output));
  const uint64_t root[] = {output.device_address};
  const uint32_t groups[] = {4, 1, 1};
  IREE_ASSERT_OK(loom_metal_host_begin(host_));
  IREE_ASSERT_OK(loom_metal_host_dispatch(
      host_, pipeline, iree_make_const_byte_span(root, sizeof(root)), groups,
      size));
  IREE_ASSERT_OK(loom_metal_host_submit_and_wait(host_, nullptr));
  for (int32_t j = 0; j < 128; ++j) {
    ASSERT_EQ(static_cast<int32_t*>(output.contents)[j], j * (j + 1) / 2 - 5);
  }
  loom_metal_pipeline_destroy(pipeline);
}

TEST_F(BuilderExecutionTest, SerializationIsDeterministic) {
  BuildSaxpy(IREE_SV("saxpy"));
  EXPECT_EQ(Serialize({IREE_SV("saxpy")}), Serialize({IREE_SV("saxpy")}));
}

}  // namespace

// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Executes Loom kernels compiled for AIR and checks every lane's results.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "iree/hal/driver/metal/image/image.h"
#include "iree/testing/gtest.h"
#include "iree/testing/status_matchers.h"
#include "loom/target/air/test/arguments_metallib.h"
#include "loom/target/air/test/atomics_metallib.h"
#include "loom/target/air/test/convergence_metallib.h"
#include "loom/target/air/test/memory_and_loops_metallib.h"
#include "loom/target/air/test/metal_host.h"
#include "loom/target/air/test/scalar_operations_metallib.h"
#include "loom/target/air/test/subgroup_operations_metallib.h"

namespace {

constexpr uint32_t kThreads = 256;
constexpr uint32_t kSubgroupThreads = 64;
constexpr uint32_t kSubgroupSize = 32;

template <typename To, typename From>
To BitCast(From value) {
  static_assert(sizeof(To) == sizeof(From));
  To result;
  memcpy(&result, &value, sizeof(result));
  return result;
}

// Deterministic 64-bit mixer.
uint64_t Mix(uint64_t value) {
  value += 0x9E3779B97F4A7C15ull;
  value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
  value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
  return value ^ (value >> 31);
}

// Integers mixing boundary values with random bits. No value is zero, so the
// list is usable as divisors.
template <typename T>
std::vector<T> Integers(uint64_t seed) {
  const T boundaries[] = {1,
                          -1,
                          2,
                          -2,
                          std::numeric_limits<T>::min(),
                          std::numeric_limits<T>::max(),
                          3,
                          255};
  std::vector<T> values(kThreads);
  for (uint32_t i = 0; i < kThreads; ++i) {
    const uint64_t bits = Mix(seed * kThreads + i);
    values[i] = bits % 4 == 0
                    ? boundaries[(bits >> 8) % IREE_ARRAYSIZE(boundaries)]
                    : static_cast<T>(bits >> (bits % (sizeof(T) * 8)));
    if (values[i] == 0) {
      values[i] = 7;
    }
  }
  return values;
}

// Normal numbers over a wide range with the remaining classes mixed in.
// Subnormals are absent because AIR kernels flush them.
std::vector<float> Floats(uint64_t seed) {
  const float inf = std::numeric_limits<float>::infinity();
  const float specials[] = {0.0f, -0.0f, inf,        -inf,  NAN,
                            1.0f, -1.0f, 8388609.0f, -2.5f, 0.5f};
  std::vector<float> values(kThreads);
  for (uint32_t i = 0; i < kThreads; ++i) {
    const uint64_t bits = Mix(seed * kThreads + i);
    if (bits % 4 == 0) {
      values[i] = specials[(bits >> 8) % IREE_ARRAYSIZE(specials)];
    } else {
      const int exponent = static_cast<int>((bits >> 32) % 40) - 20;
      const float mantissa = 1.0f + ((bits >> 8) & 0x7FFFFF) * 0x1p-23f;
      values[i] = std::ldexp((bits & 0x80) ? -mantissa : mantissa, exponent);
    }
  }
  return values;
}

class KernelExecutionTest : public ::testing::Test {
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
  }
  void TearDown() override {
    loom_metal_library_destroy(library_);
    iree_allocator_free(iree_allocator_system(), image_);
  }

  void Load(const iree_file_toc_t* file) {
    IREE_ASSERT_OK(iree_hal_metal_image_parse(
        iree_make_const_byte_span(
            reinterpret_cast<const uint8_t*>(file[0].data), file[0].size),
        iree_allocator_system(), &image_));
    IREE_ASSERT_OK(
        loom_metal_library_create(host_, image_->library, &library_));
  }

  const iree_hal_metal_image_kernel_t* FindKernel(const char* name) {
    for (uint32_t i = 0; i < image_->kernel_count; ++i) {
      if (iree_string_view_equal(image_->kernels[i].name,
                                 iree_make_cstring_view(name))) {
        return &image_->kernels[i];
      }
    }
    return nullptr;
  }

  loom_metal_buffer_t Allocate(const void* data, size_t byte_length) {
    loom_metal_buffer_t buffer;
    IREE_CHECK_OK(loom_metal_host_allocate(host_, byte_length, &buffer));
    if (data) {
      memcpy(buffer.contents, data, byte_length);
    } else {
      memset(buffer.contents, 0xCD, byte_length);
    }
    return buffer;
  }

  // Runs |group_count| threadgroups of |name| and returns its last binding.
  // |constants| hold the scalar arguments in their low bytes.
  template <typename Out>
  std::vector<Out> Run(const char* name, uint32_t thread_count,
                       std::vector<loom_metal_buffer_t> inputs,
                       size_t output_count,
                       std::vector<uint64_t> constants = {},
                       uint32_t group_count = 1) {
    const loom_metal_buffer_t output =
        Allocate(nullptr, output_count * sizeof(Out));
    inputs.push_back(output);
    const iree_hal_metal_image_kernel_t* kernel = FindKernel(name);
    if (!kernel) {
      ADD_FAILURE() << "no record for kernel " << name;
      return {};
    }
    std::vector<uint8_t> block(kernel->argument_byte_length);
    size_t input_ordinal = 0;
    size_t constant_ordinal = 0;
    for (uint32_t i = 0; i < kernel->parameter_count; ++i) {
      const iree_hal_metal_image_parameter_t& parameter = kernel->parameters[i];
      const bool is_binding =
          parameter.kind == IREE_HAL_METAL_IMAGE_PARAMETER_KIND_BINDING;
      const uint64_t value = is_binding
                                 ? inputs.at(input_ordinal++).device_address
                                 : constants.at(constant_ordinal++);
      memcpy(block.data() + parameter.byte_offset, &value,
             parameter.byte_length);
    }
    EXPECT_EQ(input_ordinal, inputs.size());
    EXPECT_EQ(constant_ordinal, constants.size());
    const uint32_t* size = kernel->threadgroup_size;
    EXPECT_EQ(size[0], thread_count);
    const uint32_t count[3] = {group_count, 1, 1};
    loom_metal_pipeline_t* pipeline = nullptr;
    IREE_CHECK_OK(loom_metal_pipeline_create(
        library_, iree_make_cstring_view(name), size, &pipeline));
    IREE_CHECK_OK(loom_metal_host_begin(host_));
    IREE_CHECK_OK(loom_metal_host_dispatch(
        host_, pipeline, iree_make_const_byte_span(block.data(), block.size()),
        count, size));
    IREE_CHECK_OK(loom_metal_host_submit_and_wait(host_, nullptr));
    loom_metal_pipeline_destroy(pipeline);
    const Out* contents = static_cast<const Out*>(output.contents);
    return std::vector<Out>(contents, contents + output_count);
  }

  template <typename T>
  loom_metal_buffer_t Input(const std::vector<T>& values) {
    return Allocate(values.data(), values.size() * sizeof(T));
  }

  static loom_metal_host_t* host_;
  iree_hal_metal_image_t* image_ = nullptr;
  loom_metal_library_t* library_ = nullptr;
};
loom_metal_host_t* KernelExecutionTest::host_ = nullptr;

// Reference for one output row given a thread index.
template <typename T>
struct Row {
  const char* name;
  std::function<T(uint32_t)> expected;
};

template <typename T>
void CheckRows(const std::vector<T>& actual, uint32_t thread_count,
               const std::vector<Row<T>>& rows) {
  ASSERT_EQ(actual.size(), rows.size() * thread_count);
  for (size_t row = 0; row < rows.size(); ++row) {
    SCOPED_TRACE(rows[row].name);
    for (uint32_t i = 0; i < thread_count; ++i) {
      const T expected = rows[row].expected(i);
      const T value = actual[row * thread_count + i];
      if constexpr (std::is_same_v<T, float>) {
        if (std::isnan(expected) && std::isnan(value)) {
          continue;
        }
        ASSERT_EQ(BitCast<uint32_t>(value), BitCast<uint32_t>(expected))
            << "thread " << i << ": " << value << " vs " << expected;
      } else {
        ASSERT_EQ(value, expected) << "thread " << i;
      }
    }
  }
}

// Scalars of every width between bindings, in an order that needs padding.
TEST_F(KernelExecutionTest, Arguments) {
  Load(loom_air_arguments_create());
  const std::vector<int64_t> input(kSubgroupThreads, 1000);
  const float scale = 2.5f;
  const auto actual = Run<int64_t>(
      "mixed_arguments", kSubgroupThreads, {Input(input)}, 6 * kSubgroupThreads,
      {uint64_t(uint8_t(-3)), uint64_t(-5'000'000'000), 1,
       uint64_t(uint16_t(-7)), BitCast<uint32_t>(scale),
       uint64_t(uint32_t(-9))});
  CheckRows<int64_t>(actual, kSubgroupThreads,
                     {
                         {"i8", [](uint32_t i) { return 997; }},
                         {"i64", [](uint32_t i) { return -4'999'999'000; }},
                         {"i1", [](uint32_t i) { return 1001; }},
                         {"i16", [](uint32_t i) { return 993; }},
                         {"f32", [](uint32_t i) { return 2500; }},
                         {"i32", [](uint32_t i) { return 991; }},
                     });
}

TEST_F(KernelExecutionTest, FloatExact) {
  Load(loom_air_scalar_operations_create());
  const auto a = Floats(1), b = Floats(2), c = Floats(3);
  // An extremum of two zeros may return either.
  const auto is_zero_pair = [&](uint32_t i) { return a[i] == 0 && b[i] == 0; };
  auto actual = Run<float>("float_exact", kThreads,
                           {Input(a), Input(b), Input(c)}, 16 * kThreads);
  for (uint32_t row : {4u, 5u}) {
    for (uint32_t i = 0; i < kThreads; ++i) {
      if (is_zero_pair(i)) {
        actual[row * kThreads + i] = 0.0f;
      }
    }
  }
  CheckRows<float>(
      actual, kThreads,
      {
          {"addf", [&](uint32_t i) { return a[i] + b[i]; }},
          {"subf", [&](uint32_t i) { return a[i] - b[i]; }},
          {"mulf", [&](uint32_t i) { return a[i] * b[i]; }},
          {"divf", [&](uint32_t i) { return a[i] / b[i]; }},
          {"minnumf",
           [&](uint32_t i) {
             return is_zero_pair(i) ? 0.0f : std::fmin(a[i], b[i]);
           }},
          {"maxnumf",
           [&](uint32_t i) {
             return is_zero_pair(i) ? 0.0f : std::fmax(a[i], b[i]);
           }},
          {"copysignf", [&](uint32_t i) { return std::copysign(a[i], b[i]); }},
          {"negf", [&](uint32_t i) { return -a[i]; }},
          {"absf", [&](uint32_t i) { return std::fabs(a[i]); }},
          {"sqrtf", [&](uint32_t i) { return std::sqrt(a[i]); }},
          {"floorf", [&](uint32_t i) { return std::floor(a[i]); }},
          {"ceilf", [&](uint32_t i) { return std::ceil(a[i]); }},
          {"truncf", [&](uint32_t i) { return std::trunc(a[i]); }},
          {"roundf", [&](uint32_t i) { return std::round(a[i]); }},
          {"roundevenf", [&](uint32_t i) { return std::nearbyint(a[i]); }},
          {"fmaf", [&](uint32_t i) { return std::fma(a[i], b[i], c[i]); }},
      });
}

TEST_F(KernelExecutionTest, FloatApproximate) {
  Load(loom_air_scalar_operations_create());
  std::vector<float> a(kThreads), b(kThreads);
  for (uint32_t i = 0; i < kThreads; ++i) {
    a[i] = 0.03f + i * 0.037f;
    b[i] = -3.0f + i * 0.023f;
  }
  const auto actual = Run<float>("float_approximate", kThreads,
                                 {Input(a), Input(b)}, 9 * kThreads);
  const std::function<double(double, double)> references[] = {
      [](double x, double) { return std::sqrt(x); },
      [](double x, double) { return 1.0 / std::sqrt(x); },
      [](double x, double) { return std::exp(x); },
      [](double x, double) { return std::exp2(x); },
      [](double x, double) { return std::log(x); },
      [](double x, double) { return std::log2(x); },
      [](double x, double) { return std::sin(x); },
      [](double x, double) { return std::cos(x); },
      [](double x, double y) { return std::pow(x, y); },
  };
  for (size_t row = 0; row < IREE_ARRAYSIZE(references); ++row) {
    SCOPED_TRACE(row);
    for (uint32_t i = 0; i < kThreads; ++i) {
      const double expected = references[row](a[i], b[i]);
      ASSERT_NEAR(actual[row * kThreads + i], expected,
                  2e-5 * std::max(1.0, std::fabs(expected)))
          << "of " << a[i] << ", " << b[i];
    }
  }
}

TEST_F(KernelExecutionTest, FloatCompare) {
  Load(loom_air_scalar_operations_create());
  auto a = Floats(4), b = Floats(5);
  for (uint32_t i = 0; i < kThreads; i += 5) {
    b[i] = a[i];
  }
  const auto actual = Run<int32_t>("float_compare", kThreads,
                                   {Input(a), Input(b)}, 14 * kThreads);
  const auto unordered = [&](uint32_t i) {
    return std::isnan(a[i]) || std::isnan(b[i]);
  };
  CheckRows<int32_t>(
      actual, kThreads,
      {
          {"oeq", [&](uint32_t i) { return a[i] == b[i]; }},
          {"ogt", [&](uint32_t i) { return a[i] > b[i]; }},
          {"oge", [&](uint32_t i) { return a[i] >= b[i]; }},
          {"olt", [&](uint32_t i) { return a[i] < b[i]; }},
          {"ole", [&](uint32_t i) { return a[i] <= b[i]; }},
          {"one", [&](uint32_t i) { return a[i] < b[i] || a[i] > b[i]; }},
          {"ord", [&](uint32_t i) { return !unordered(i); }},
          {"uno", [&](uint32_t i) { return unordered(i); }},
          {"ueq", [&](uint32_t i) { return !(a[i] < b[i] || a[i] > b[i]); }},
          {"ugt", [&](uint32_t i) { return !(a[i] <= b[i]); }},
          {"uge", [&](uint32_t i) { return !(a[i] < b[i]); }},
          {"ult", [&](uint32_t i) { return !(a[i] >= b[i]); }},
          {"ule", [&](uint32_t i) { return !(a[i] > b[i]); }},
          {"une", [&](uint32_t i) { return a[i] != b[i]; }},
      });
}

// Rows shared by both integer widths, in kernel order. |rotate| adds the
// operation that only the 32-bit kernel has.
template <typename T>
std::vector<Row<T>> IntegerRows(const std::vector<T>& a,
                                const std::vector<T>& b, bool rotate) {
  using U = std::make_unsigned_t<T>;
  constexpr int kBits = sizeof(T) * 8;
  const auto ua = [&a](uint32_t i) { return static_cast<U>(a[i]); };
  const auto ub = [&b](uint32_t i) { return static_cast<U>(b[i]); };
  const auto amount = [&b](uint32_t i) {
    return static_cast<int>(b[i] & (kBits - 1));
  };
  // The quotient of the minimum by -1 is undefined and compares equal.
  const auto overflows = [&a, &b](uint32_t i) {
    return a[i] == std::numeric_limits<T>::min() && b[i] == -1;
  };
  std::vector<Row<T>> rows = {
      {"addi", [=](uint32_t i) { return T(ua(i) + ub(i)); }},
      {"subi", [=](uint32_t i) { return T(ua(i) - ub(i)); }},
      {"muli", [=](uint32_t i) { return T(ua(i) * ub(i)); }},
      {"divui", [=](uint32_t i) { return T(ua(i) / ub(i)); }},
      {"divsi",
       [=, &a, &b](uint32_t i) {
         return overflows(i) ? T(0) : T(a[i] / b[i]);
       }},
      {"remui", [=](uint32_t i) { return T(ua(i) % ub(i)); }},
      {"remsi",
       [=, &a, &b](uint32_t i) { return b[i] == -1 ? T(0) : T(a[i] % b[i]); }},
      {"minsi", [&a, &b](uint32_t i) { return std::min(a[i], b[i]); }},
      {"maxsi", [&a, &b](uint32_t i) { return std::max(a[i], b[i]); }},
      {"minui", [=](uint32_t i) { return T(std::min(ua(i), ub(i))); }},
      {"maxui", [=](uint32_t i) { return T(std::max(ua(i), ub(i))); }},
      {"andi", [&a, &b](uint32_t i) { return T(a[i] & b[i]); }},
      {"ori", [&a, &b](uint32_t i) { return T(a[i] | b[i]); }},
      {"xori", [&a, &b](uint32_t i) { return T(a[i] ^ b[i]); }},
      {"shli", [=](uint32_t i) { return T(ua(i) << amount(i)); }},
      {"shrsi", [=, &a](uint32_t i) { return T(a[i] >> amount(i)); }},
      {"shrui", [=](uint32_t i) { return T(ua(i) >> amount(i)); }},
  };
  if (rotate) {
    rows.push_back({"rotli", [=](uint32_t i) {
                      const int n = amount(i);
                      return n ? T(ua(i) << n | ua(i) >> (kBits - n))
                               : T(ua(i));
                    }});
  }
  const auto count = [=](uint32_t i, bool leading) {
    int n = 0;
    while (n < kBits && !(ua(i) >> (leading ? kBits - 1 - n : n) & 1)) {
      ++n;
    }
    return T(n);
  };
  rows.push_back({"ctlzi", [=](uint32_t i) { return count(i, true); }});
  rows.push_back({"cttzi", [=](uint32_t i) { return count(i, false); }});
  rows.push_back(
      {"ctpopi", [=](uint32_t i) { return T(__builtin_popcountll(ua(i))); }});
  return rows;
}

template <typename T>
void ClearOverflowingQuotients(const std::vector<T>& a, const std::vector<T>& b,
                               std::vector<T>& actual) {
  for (uint32_t i = 0; i < kThreads; ++i) {
    if (a[i] == std::numeric_limits<T>::min() && b[i] == -1) {
      actual[4 * kThreads + i] = 0;
    }
  }
}

TEST_F(KernelExecutionTest, Integer32) {
  Load(loom_air_scalar_operations_create());
  auto a = Integers<int32_t>(6);
  const auto b = Integers<int32_t>(7);
  a[9] = 0;
  auto actual = Run<int32_t>("integer_i32", kThreads, {Input(a), Input(b)},
                             21 * kThreads);
  ClearOverflowingQuotients(a, b, actual);
  CheckRows(actual, kThreads, IntegerRows(a, b, /*rotate=*/true));
}

TEST_F(KernelExecutionTest, Integer64) {
  Load(loom_air_scalar_operations_create());
  auto a = Integers<int64_t>(8);
  const auto b = Integers<int64_t>(9);
  a[9] = 0;
  auto actual = Run<int64_t>("integer_i64", kThreads, {Input(a), Input(b)},
                             20 * kThreads);
  ClearOverflowingQuotients(a, b, actual);
  CheckRows(actual, kThreads, IntegerRows(a, b, /*rotate=*/false));
}

TEST_F(KernelExecutionTest, IntegerCompare) {
  Load(loom_air_scalar_operations_create());
  auto a = Integers<int32_t>(10), b = Integers<int32_t>(11);
  for (uint32_t i = 0; i < kThreads; i += 5) {
    b[i] = a[i];
  }
  const auto actual = Run<int32_t>("integer_compare", kThreads,
                                   {Input(a), Input(b)}, 10 * kThreads);
  const auto ua = [&](uint32_t i) { return static_cast<uint32_t>(a[i]); };
  const auto ub = [&](uint32_t i) { return static_cast<uint32_t>(b[i]); };
  CheckRows<int32_t>(actual, kThreads,
                     {
                         {"eq", [&](uint32_t i) { return a[i] == b[i]; }},
                         {"ne", [&](uint32_t i) { return a[i] != b[i]; }},
                         {"ugt", [&](uint32_t i) { return ua(i) > ub(i); }},
                         {"uge", [&](uint32_t i) { return ua(i) >= ub(i); }},
                         {"ult", [&](uint32_t i) { return ua(i) < ub(i); }},
                         {"ule", [&](uint32_t i) { return ua(i) <= ub(i); }},
                         {"sgt", [&](uint32_t i) { return a[i] > b[i]; }},
                         {"sge", [&](uint32_t i) { return a[i] >= b[i]; }},
                         {"slt", [&](uint32_t i) { return a[i] < b[i]; }},
                         {"sle", [&](uint32_t i) { return a[i] <= b[i]; }},
                     });
}

TEST_F(KernelExecutionTest, Conversions) {
  Load(loom_air_scalar_operations_create());
  const auto a = Integers<int32_t>(12);
  std::vector<float> d(kThreads);
  for (uint32_t i = 0; i < kThreads; ++i) {
    d[i] = -32767.75f + i * 257.0f;
  }
  const auto actual = Run<int32_t>("conversions", kThreads,
                                   {Input(a), Input(d)}, 20 * kThreads);
  const auto bits = [](float value) { return BitCast<int32_t>(value); };
  const auto m = [&](uint32_t i) { return std::fabs(d[i]); };
  CheckRows<int32_t>(
      actual, kThreads,
      {
          {"extsi i8", [&](uint32_t i) { return int8_t(a[i]); }},
          {"extui i8", [&](uint32_t i) { return uint8_t(a[i]); }},
          {"extsi i16", [&](uint32_t i) { return int16_t(a[i]); }},
          {"extui i16", [&](uint32_t i) { return uint16_t(a[i]); }},
          {"sitofp i8", [&](uint32_t i) { return bits(int8_t(a[i])); }},
          {"uitofp i8", [&](uint32_t i) { return bits(uint8_t(a[i])); }},
          {"sitofp i16", [&](uint32_t i) { return bits(int16_t(a[i])); }},
          {"uitofp i16", [&](uint32_t i) { return bits(uint16_t(a[i])); }},
          {"sitofp i32", [&](uint32_t i) { return bits(float(a[i])); }},
          {"uitofp i32",
           [&](uint32_t i) { return bits(float(uint32_t(a[i]))); }},
          {"sitofp i64",
           [&](uint32_t i) { return bits(float(int64_t(a[i]))); }},
          {"uitofp i64",
           [&](uint32_t i) { return bits(float(uint32_t(a[i]))); }},
          {"fptosi i8", [&](uint32_t i) { return int8_t(d[i] / 256); }},
          {"fptoui i8", [&](uint32_t i) { return uint8_t(m(i) / 256); }},
          {"fptosi i16", [&](uint32_t i) { return int16_t(d[i]); }},
          {"fptoui i16", [&](uint32_t i) { return uint16_t(m(i)); }},
          {"fptosi i32", [&](uint32_t i) { return int32_t(d[i]); }},
          {"fptoui i32", [&](uint32_t i) { return int32_t(m(i)); }},
          {"fptosi i64", [&](uint32_t i) { return int32_t(d[i]); }},
          {"fptoui i64", [&](uint32_t i) { return int32_t(m(i)); }},
      });
}

// Folds the lanes of thread |i|'s SIMD-group before lane |end|.
template <typename T, typename Combine>
T Fold(const std::vector<T>& values, uint32_t i, uint32_t end, T identity,
       Combine combine) {
  T result = identity;
  for (uint32_t lane = 0; lane < end; ++lane) {
    result = combine(result, values[i / kSubgroupSize * kSubgroupSize + lane]);
  }
  return result;
}

TEST_F(KernelExecutionTest, SubgroupInteger) {
  Load(loom_air_subgroup_operations_create());
  auto a = Integers<int32_t>(13);
  a.resize(kSubgroupThreads);
  std::vector<int32_t> selector(kSubgroupThreads);
  for (uint32_t i = 0; i < kSubgroupThreads; ++i) {
    selector[i] = static_cast<int32_t>((i * 7) % 41) - 4;
  }
  const auto actual =
      Run<int32_t>("subgroup_i32", kSubgroupThreads,
                   {Input(a), Input(selector)}, 27 * kSubgroupThreads);
  using U = uint32_t;
  const auto lane = [](uint32_t i) { return i % kSubgroupSize; };
  const auto group = [](uint32_t i) { return i / kSubgroupSize; };
  const auto add = [](int32_t x, int32_t y) { return int32_t(U(x) + U(y)); };
  const auto mul = [](int32_t x, int32_t y) { return int32_t(U(x) * U(y)); };
  const auto reduce = [&](int32_t identity, auto combine) {
    return [&a, identity, combine](uint32_t i) {
      return Fold(a, i, kSubgroupSize, identity, combine);
    };
  };
  const auto scan = [&](int32_t identity, auto combine, uint32_t extra) {
    return [&a, identity, combine, extra](uint32_t i) {
      return Fold(a, i, i % kSubgroupSize + extra, identity, combine);
    };
  };
  const auto odd_lanes = [&](uint32_t i) {
    U mask = 0;
    for (uint32_t l = 0; l < kSubgroupSize; ++l) {
      mask |= U(a[group(i) * kSubgroupSize + l] & 1) << l;
    }
    return mask;
  };
  // Lane |source| when both it and the offset are in range.
  const auto shuffle = [&](uint32_t i, int64_t source, bool has_offset) {
    const bool valid = source >= 0 && source < kSubgroupSize &&
                       (!has_offset || U(selector[i]) < kSubgroupSize);
    return valid ? a[group(i) * kSubgroupSize + source] : -1;
  };
  CheckRows<int32_t>(
      actual, kSubgroupThreads,
      {
          {"reduce addi", reduce(0, add)},
          {"reduce muli", reduce(1, mul)},
          {"reduce minsi",
           reduce(INT32_MAX,
                  [](int32_t x, int32_t y) { return std::min(x, y); })},
          {"reduce maxsi",
           reduce(INT32_MIN,
                  [](int32_t x, int32_t y) { return std::max(x, y); })},
          {"reduce minui",
           reduce(-1, [](int32_t x,
                         int32_t y) { return int32_t(std::min(U(x), U(y))); })},
          {"reduce maxui",
           reduce(0, [](int32_t x,
                        int32_t y) { return int32_t(std::max(U(x), U(y))); })},
          {"reduce andi",
           reduce(-1, [](int32_t x, int32_t y) { return x & y; })},
          {"reduce ori", reduce(0, [](int32_t x, int32_t y) { return x | y; })},
          {"reduce xori",
           reduce(0, [](int32_t x, int32_t y) { return x ^ y; })},
          {"inclusive addi", scan(0, add, 1)},
          {"inclusive muli", scan(1, mul, 1)},
          {"exclusive addi", scan(0, add, 0)},
          {"exclusive muli", scan(1, mul, 0)},
          {"broadcast",
           [&](uint32_t i) { return a[group(i) * kSubgroupSize + 3]; }},
          {"broadcast first",
           [&](uint32_t i) { return a[group(i) * kSubgroupSize]; }},
          {"vote any", [&](uint32_t i) { return odd_lanes(i) != 0; }},
          {"vote all", [&](uint32_t i) { return odd_lanes(i) == ~U(0); }},
          {"ballot", [&](uint32_t i) { return int32_t(odd_lanes(i)); }},
          {"active mask", [&](uint32_t i) { return -1; }},
          {"shuffle index",
           [&](uint32_t i) { return shuffle(i, selector[i], false); }},
          {"shuffle xor",
           [&](uint32_t i) {
             return shuffle(i, int32_t(lane(i)) ^ selector[i], true);
           }},
          {"shuffle up",
           [&](uint32_t i) {
             return shuffle(i, int64_t(lane(i)) - selector[i], true);
           }},
          {"shuffle down",
           [&](uint32_t i) {
             return shuffle(i, int64_t(lane(i)) + selector[i], true);
           }},
          {"lane id", [&](uint32_t i) { return int32_t(lane(i)); }},
          {"size", [&](uint32_t i) { return int32_t(kSubgroupSize); }},
          {"id", [&](uint32_t i) { return int32_t(group(i)); }},
          {"count",
           [&](uint32_t i) {
             return int32_t(kSubgroupThreads / kSubgroupSize);
           }},
      });
}

TEST_F(KernelExecutionTest, SubgroupFloat) {
  Load(loom_air_subgroup_operations_create());
  // Powers of two and small integers combine exactly in any order.
  std::vector<float> a(kSubgroupThreads);
  for (uint32_t i = 0; i < kSubgroupThreads; ++i) {
    a[i] = std::ldexp(i % 3 ? 1.0f : -1.0f, static_cast<int>(i * 5 % 7) - 3);
  }
  const auto add = [](float x, float y) { return x + y; };
  const auto mul = [](float x, float y) { return x * y; };
  const auto min = [](float x, float y) { return std::fmin(x, y); };
  const auto max = [](float x, float y) { return std::fmax(x, y); };
  const auto fold = [&](uint32_t i, uint32_t end, float identity,
                        auto combine) {
    return Fold(a, i, end, identity, combine);
  };
  const auto lane = [](uint32_t i) { return i % kSubgroupSize; };
  const uint32_t n = kSubgroupSize;
  CheckRows<float>(
      Run<float>("subgroup_f32", kSubgroupThreads, {Input(a)},
                 10 * kSubgroupThreads),
      kSubgroupThreads,
      {
          {"reduce addf", [&](uint32_t i) { return fold(i, n, 0, add); }},
          {"reduce mulf", [&](uint32_t i) { return fold(i, n, 1, mul); }},
          {"reduce minnumf", [&](uint32_t i) { return fold(i, n, NAN, min); }},
          {"reduce maxnumf", [&](uint32_t i) { return fold(i, n, NAN, max); }},
          {"inclusive addf",
           [&](uint32_t i) { return fold(i, lane(i) + 1, 0, add); }},
          {"inclusive mulf",
           [&](uint32_t i) { return fold(i, lane(i) + 1, 1, mul); }},
          {"exclusive addf",
           // The first lane receives the additive identity, negative zero.
           [&](uint32_t i) { return fold(i, lane(i), -0.0f, add); }},
          {"exclusive mulf",
           [&](uint32_t i) { return fold(i, lane(i), 1, mul); }},
          {"broadcast", [&](uint32_t i) { return a[i - lane(i) + 3]; }},
          {"broadcast first", [&](uint32_t i) { return a[i - lane(i)]; }},
      });
  // Numbers win over NaN, and a SIMD-group of NaN reduces to NaN.
  for (uint32_t i = 0; i < kSubgroupThreads; ++i) {
    if (i >= kSubgroupSize || i % 2) {
      a[i] = NAN;
    }
  }
  const auto actual = Run<float>("subgroup_f32", kSubgroupThreads, {Input(a)},
                                 10 * kSubgroupThreads);
  EXPECT_EQ(actual[2 * kSubgroupThreads], fold(0, n, NAN, min));
  EXPECT_EQ(actual[3 * kSubgroupThreads], fold(0, n, NAN, max));
  EXPECT_TRUE(std::isnan(actual[2 * kSubgroupThreads + kSubgroupSize]));
  EXPECT_TRUE(std::isnan(actual[3 * kSubgroupThreads + kSubgroupSize]));
}

TEST_F(KernelExecutionTest, WorkgroupAndPrivateMemory) {
  Load(loom_air_memory_and_loops_create());
  auto a = Integers<int32_t>(14);
  a.resize(kSubgroupThreads);
  CheckRows<int32_t>(
      Run<int32_t>("storage", kSubgroupThreads, {Input(a)},
                   2 * kSubgroupThreads),
      kSubgroupThreads,
      {
          {"exchange", [&](uint32_t i) { return a[kSubgroupThreads - 1 - i]; }},
          {"private", [](uint32_t i) { return 28 * int32_t(i); }},
      });
}

TEST_F(KernelExecutionTest, TripCounts) {
  Load(loom_air_memory_and_loops_create());
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  const struct {
    int64_t lower, upper, step;
    int32_t count;
  } cases[] = {
      {0, 0, 1, 0},           {0, 10, 3, 4},          {5, 0, 1, 0},
      {-5, 5, 2, 5},          {kMax - 5, kMax, 3, 2}, {kMax - 1, kMax, 1, 1},
      {kMin, kMin + 4, 2, 2}, {-3, -1, kMax, 1},      {kMin, kMax, kMax, 3},
      {kMax, kMin, 1, 0},
  };
  std::vector<int64_t> lower, upper, step;
  for (uint32_t i = 0; i < kSubgroupThreads; ++i) {
    const auto& bounds = cases[i % IREE_ARRAYSIZE(cases)];
    lower.push_back(bounds.lower);
    upper.push_back(bounds.upper);
    step.push_back(bounds.step);
  }
  CheckRows<int32_t>(
      Run<int32_t>("trip_count", kSubgroupThreads,
                   {Input(lower), Input(upper), Input(step)}, kSubgroupThreads),
      kSubgroupThreads, {{"count", [&](uint32_t i) {
                            return cases[i % IREE_ARRAYSIZE(cases)].count;
                          }}});
}

// Without fences, a few percent of the observed flags arrive before their data
// on an M1 Pro.
TEST_F(KernelExecutionTest, PublicationAcrossWorkgroups) {
  Load(loom_air_atomics_create());
  constexpr uint32_t kGroups = 1024;
  constexpr uint32_t kGroupThreads = 32;
  constexpr size_t kTotal = kGroups * kGroupThreads;
  int64_t observed = 0;
  for (int i = 0; i < 8; ++i) {
    const std::vector<int32_t> zeros(262144);
    const auto counts =
        Run<int32_t>("publication", kGroupThreads, {Input(zeros), Input(zeros)},
                     2 * kTotal, {}, kGroups);
    ASSERT_EQ(counts.size(), 2 * kTotal);
    for (size_t thread = 0; thread < kTotal; ++thread) {
      ASSERT_EQ(counts[thread], 0) << "thread " << thread;
      observed += counts[kTotal + thread];
    }
  }
  EXPECT_GT(observed, 0) << "no flag was ever observed";
}
TEST_F(KernelExecutionTest, SequentialConsistencyAcrossWorkgroups) {
  Load(loom_air_atomics_create());
  constexpr size_t kCells = 1048576;
  for (int i = 0; i < 8; ++i) {
    const std::vector<int32_t> zeros(2 * kCells);
    const auto seen =
        Run<int32_t>("store_buffering", 32, {Input(zeros)}, 2 * kCells, {},
                     /*group_count=*/1024);
    ASSERT_EQ(seen.size(), 2 * kCells);
    for (size_t cell = 0; cell < kCells; ++cell) {
      ASSERT_NE(seen[cell] + seen[kCells + cell], 0) << "cell " << cell;
    }
  }
}
TEST_F(KernelExecutionTest, ContendedFloatAtomics) {
  Load(loom_air_atomics_create());
  // Small integers, whose sums are exact in any order.
  std::vector<float> a;
  float sum = 0.0f, minimum = 0.0f, maximum = 0.0f;
  for (uint32_t i = 0; i < kSubgroupThreads; ++i) {
    a.push_back(float(int32_t(Mix(i) % 201) - 100));
    sum += a.back() * float(kSubgroupThreads);
    minimum = std::min(minimum, a.back());
    maximum = std::max(maximum, a.back());
  }
  EXPECT_EQ(Run<float>("contended_float", kSubgroupThreads, {Input(a)}, 4),
            (std::vector<float>{sum, sum, minimum, maximum}));
}
TEST_F(KernelExecutionTest, Convergence) {
  Load(loom_air_convergence_create());
  const std::map<const char*, std::function<int32_t(uint32_t)>> kernels = {
      {"exit_in_loop", [](uint32_t lane) { return 8; }},
      {"exit_in_while", [](uint32_t lane) { return 8; }},
      {"exit_in_branch_in_loop",
       [](uint32_t lane) { return lane < 16 ? 4 : 16; }},
      {"exit_with_nested_regions",
       [](uint32_t lane) { return lane < 16 ? 20 : 16; }},
      {"exit_without_loop", [](uint32_t lane) { return lane % 2 ? 16 : 116; }},
      {"condition_region",
       [](uint32_t lane) {
         const int32_t totals[] = {32, 56, 72, 80};
         return totals[lane % 4];
       }},
      {"divergent_branch",
       [](uint32_t lane) { return lane % 2 ? 3216 : 3232; }},
      {"divergent_nested_loop",
       [](uint32_t lane) {
         // Inner iteration k runs with the lanes whose length exceeds k.
         const int32_t inner[] = {0, 24, 40, 48};
         return 2 * (inner[lane % 4] + 32);
       }},
  };
  for (const auto& [name, expected] : kernels) {
    SCOPED_TRACE(name);
    const auto actual =
        Run<int32_t>(name, kSubgroupThreads, {}, kSubgroupThreads);
    for (uint32_t i = 0; i < kSubgroupThreads; ++i) {
      EXPECT_EQ(actual[i], expected(i % kSubgroupSize)) << "thread " << i;
    }
  }
}

}  // namespace

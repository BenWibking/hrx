// Copyright 2026 The HRX Authors
// SPDX-License-Identifier: Apache-2.0

#ifndef HRX_CTS_CORE_METAL_TEST_DATA_HPP_
#define HRX_CTS_CORE_METAL_TEST_DATA_HPP_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "iree/hal/cts/util/registry.h"

namespace hrx_cts {

// Bytes of an embedded metallib.
struct MetalTestFile {
  const uint8_t* data;
  size_t size;
};

// One embedded metallib compatible with a device architecture.
struct MetalTestImage {
  // Empty if there is none for the architecture.
  std::optional<MetalTestFile> file;
};

// Finds |file_name| among the linked kernels registered as |collection|.
inline MetalTestImage FindMetalTestImage(const std::string& architecture,
                                         const char* collection,
                                         const char* file_name) {
  for (const auto& target :
       iree::hal::cts::CtsRegistry::ListExecutableTargets(collection)) {
    if (architecture == target.target_key) {
      const iree_const_byte_span_t data =
          target.data_fn(iree_make_cstring_view(file_name));
      return {MetalTestFile{data.data, data.data_length}};
    }
  }
  return {};
}

}  // namespace hrx_cts

#endif  // HRX_CTS_CORE_METAL_TEST_DATA_HPP_

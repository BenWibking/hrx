// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "iree/hal/driver/metal/image/image.h"

// Accepted images must serialize back to the same bytes.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const iree_allocator_t allocator = iree_allocator_system();
  iree_hal_metal_image_t* image = nullptr;
  iree_status_t status = iree_hal_metal_image_parse(
      iree_make_const_byte_span(data, size), allocator, &image);
  if (!iree_status_is_ok(status)) {
    iree_status_free(status);
    return 0;
  }
  iree_byte_span_t contents = iree_byte_span_empty();
  if (!iree_status_is_ok(
          iree_hal_metal_image_write(image, allocator, &contents)) ||
      contents.data_length != size || memcmp(contents.data, data, size) != 0) {
    abort();
  }
  iree_allocator_free(allocator, contents.data);
  iree_allocator_free(allocator, image);
  return 0;
}

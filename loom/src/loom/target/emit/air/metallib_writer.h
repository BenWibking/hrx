// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Metal library container writer.
//
// Wraps AIR bitcode modules in the container accepted by
// MTLDevice.newLibraryWithData. The format is undocumented. Metal does not
// check that container versions agree with the bitcode, so both are written
// from the version constants in module_builder.h.

#ifndef LOOM_TARGET_EMIT_AIR_METALLIB_WRITER_H_
#define LOOM_TARGET_EMIT_AIR_METALLIB_WRITER_H_

#include "iree/base/api.h"

#ifdef __cplusplus
extern "C" {
#endif

// One exported kernel.
typedef struct loom_air_metallib_function_t {
  // Name of the kernel in its module and in the library.
  iree_string_view_t name;
  // Module defining the kernel. Metal compiles the whole module for every
  // pipeline, so a module should hold little beyond its kernel. Adjacent
  // functions naming the same storage share one copy.
  iree_const_byte_span_t bitcode;
} loom_air_metallib_function_t;

// Writes a macOS executable library exporting |functions|.
// Output is a deterministic function of the inputs. The caller releases
// |out_metallib| with |allocator|.
iree_status_t loom_air_metallib_write(
    const loom_air_metallib_function_t* functions,
    iree_host_size_t function_count, iree_allocator_t allocator,
    iree_byte_span_t* out_metallib);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // LOOM_TARGET_EMIT_AIR_METALLIB_WRITER_H_

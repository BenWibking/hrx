// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Metal command buffers.
//
// Metal 4 command buffers must be encoded again for each submission, so
// commands are recorded into a list that the queue encodes. Recording validates
// commands and copies what they refer to; the list never changes afterwards and
// may be in use by several submissions at once.

#ifndef IREE_HAL_DRIVER_METAL_COMMAND_BUFFER_H_
#define IREE_HAL_DRIVER_METAL_COMMAND_BUFFER_H_

#include "iree/base/internal/arena.h"
#include "iree/hal/api.h"
#include "iree/hal/driver/metal/dispatch.h"
#include "iree/hal/driver/metal/transfer.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

typedef enum iree_hal_metal_command_type_e {
  IREE_HAL_METAL_COMMAND_TYPE_DISPATCH = 0,
  IREE_HAL_METAL_COMMAND_TYPE_TRANSFER,
} iree_hal_metal_command_type_t;

typedef struct iree_hal_metal_command_t {
  // Next command in recording order.
  struct iree_hal_metal_command_t* next;
  iree_hal_metal_command_type_t type;
  // Whether the command runs after all earlier ones.
  bool needs_barrier;
  union {
    iree_hal_metal_dispatch_t dispatch;
    iree_hal_metal_transfer_t transfer;
  };
} iree_hal_metal_command_t;

typedef struct iree_hal_metal_command_list_t {
  iree_host_size_t count;
  // Whether any command is a transfer.
  bool has_transfers;
  const iree_hal_metal_command_t* head;
} iree_hal_metal_command_list_t;

// Creates a command buffer. |block_pool| must outlive it.
iree_status_t iree_hal_metal_command_buffer_create(
    const iree_hal_queue_family_t* queue_family,
    iree_hal_command_buffer_mode_t mode, iree_hal_command_category_t categories,
    iree_host_size_t binding_capacity, iree_arena_block_pool_t* block_pool,
    iree_allocator_t host_allocator,
    iree_hal_command_buffer_t** out_command_buffer);

// Returns the recorded commands of |command_buffer|, which must have been
// created by iree_hal_metal_command_buffer_create.
iree_hal_metal_command_list_t iree_hal_metal_command_buffer_commands(
    iree_hal_command_buffer_t* command_buffer);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_COMMAND_BUFFER_H_

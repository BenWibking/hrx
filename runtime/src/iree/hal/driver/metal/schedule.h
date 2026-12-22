// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Order of the commands in one batch.
//
// A barrier in a Metal encoder waits for all earlier commands, so encoding
// independent sequences one after another would serialize them. Instead every
// command gets a level. Commands of one level may overlap, and a barrier
// separates each level from the next.

#ifndef IREE_HAL_DRIVER_METAL_SCHEDULE_H_
#define IREE_HAL_DRIVER_METAL_SCHEDULE_H_

#include "iree/base/api.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Embedded in each scheduled command.
typedef struct iree_hal_metal_schedule_entry_t {
  // Next entry of the sequence, and of the level once scheduled.
  struct iree_hal_metal_schedule_entry_t* next;
  // Whether the entry runs after all earlier ones of its sequence.
  bool needs_barrier;
} iree_hal_metal_schedule_entry_t;

// Entries that may overlap, in the order they were scheduled.
typedef struct iree_hal_metal_schedule_level_t {
  iree_hal_metal_schedule_entry_t* head;
  iree_hal_metal_schedule_entry_t* tail;
} iree_hal_metal_schedule_level_t;

typedef struct iree_hal_metal_schedule_t {
  iree_allocator_t host_allocator;
  // Total number of entries.
  iree_host_size_t entry_count;
  // Levels in execution order, none of them empty.
  iree_host_size_t level_count;
  iree_host_size_t level_capacity;
  iree_hal_metal_schedule_level_t* levels;
} iree_hal_metal_schedule_t;

void iree_hal_metal_schedule_initialize(
    iree_allocator_t host_allocator, iree_hal_metal_schedule_t* out_schedule);

void iree_hal_metal_schedule_deinitialize(iree_hal_metal_schedule_t* schedule);

// Removes all entries and keeps the storage.
void iree_hal_metal_schedule_reset(iree_hal_metal_schedule_t* schedule);

// Schedules the sequence starting at |head|, which may be NULL, no earlier than
// |start_level|. That is 0 or a value returned in |out_next_level|, the first
// level that runs after the whole sequence. Entries are borrowed until the next
// reset. On failure the schedule is unchanged.
iree_status_t iree_hal_metal_schedule_append(
    iree_hal_metal_schedule_t* schedule, iree_host_size_t start_level,
    iree_hal_metal_schedule_entry_t* head, iree_host_size_t* out_next_level);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_SCHEDULE_H_

// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/schedule.h"

void iree_hal_metal_schedule_initialize(
    iree_allocator_t host_allocator, iree_hal_metal_schedule_t* out_schedule) {
  memset(out_schedule, 0, sizeof(*out_schedule));
  out_schedule->host_allocator = host_allocator;
}

void iree_hal_metal_schedule_deinitialize(iree_hal_metal_schedule_t* schedule) {
  iree_allocator_free(schedule->host_allocator, schedule->levels);
  memset(schedule, 0, sizeof(*schedule));
}

void iree_hal_metal_schedule_reset(iree_hal_metal_schedule_t* schedule) {
  schedule->entry_count = 0;
  schedule->level_count = 0;
}

iree_status_t iree_hal_metal_schedule_append(
    iree_hal_metal_schedule_t* schedule, iree_host_size_t start_level,
    iree_hal_metal_schedule_entry_t* head, iree_host_size_t* out_next_level) {
  IREE_ASSERT(start_level <= schedule->level_count);
  if (!head) {
    *out_next_level = start_level;
    return iree_ok_status();
  }
  // A barrier before the first entry has nothing to wait for in the sequence.
  iree_host_size_t next_level = start_level + 1;
  for (iree_hal_metal_schedule_entry_t* entry = head->next; entry;
       entry = entry->next) {
    next_level += entry->needs_barrier ? 1 : 0;
  }
  if (next_level > schedule->level_capacity) {
    const iree_host_size_t capacity =
        iree_max(2 * schedule->level_capacity, iree_max(next_level, 16));
    IREE_RETURN_IF_ERROR(iree_allocator_realloc_array(
        schedule->host_allocator, capacity, sizeof(*schedule->levels),
        (void**)&schedule->levels));
    schedule->level_capacity = capacity;
  }
  for (; schedule->level_count < next_level; ++schedule->level_count) {
    schedule->levels[schedule->level_count] =
        (iree_hal_metal_schedule_level_t){0};
  }
  iree_host_size_t level_index = start_level;
  iree_hal_metal_schedule_entry_t* entry = head;
  while (entry) {
    iree_hal_metal_schedule_entry_t* next = entry->next;
    if (entry != head && entry->needs_barrier) {
      ++level_index;
    }
    iree_hal_metal_schedule_level_t* level = &schedule->levels[level_index];
    if (level->tail) {
      level->tail->next = entry;
    } else {
      level->head = entry;
    }
    level->tail = entry;
    entry->next = NULL;
    ++schedule->entry_count;
    entry = next;
  }
  *out_next_level = next_level;
  return iree_ok_status();
}

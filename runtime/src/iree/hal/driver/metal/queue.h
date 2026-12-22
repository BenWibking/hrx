// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// A Metal queue and the HAL queues that submit to it.
//
// Work is collected in batches, each one Metal command buffer, and encoded when
// the batch is committed. Batches grow only while the GPU is busy. Work that
// waits for semaphores signaled by earlier batches or earlier in the same batch
// is ordered by barriers. Work that waits for anything else is held on the host
// until the waits resolve.
//
// Batches retire in order: a batch signals its semaphores only after all
// earlier ones have.
//
// Several HAL queues share all of this, so independent work submitted to them
// overlaps inside a batch. More Metal queues would overlap less: the GPU runs
// only two at once.

#ifndef IREE_HAL_DRIVER_METAL_QUEUE_H_
#define IREE_HAL_DRIVER_METAL_QUEUE_H_

#include "iree/async/frontier_tracker.h"
#include "iree/async/proactor.h"
#include "iree/base/internal/arena.h"
#include "iree/base/threading/mutex.h"
#include "iree/base/threading/notification.h"
#include "iree/hal/api.h"
#include "iree/hal/driver/metal/native.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

typedef struct iree_hal_metal_batch_t iree_hal_metal_batch_t;

enum {
  // HAL queues sharing one Metal queue. Programs that use a stream per queue
  // get most of the possible overlap with this many.
  IREE_HAL_METAL_QUEUE_PORT_COUNT = 4,
};

// A HAL queue. Which one work is submitted to makes no difference.
typedef struct iree_hal_metal_queue_port_t {
  // Common queue state. Must be first.
  iree_hal_queue_t base;
  // Queue that runs the work. Borrowed.
  struct iree_hal_metal_queue_t* queue;
} iree_hal_metal_queue_port_t;

typedef struct iree_hal_metal_queue_t {
  // Where work is submitted.
  iree_hal_metal_queue_port_t ports[IREE_HAL_METAL_QUEUE_PORT_COUNT];
  // Allocator of batches and held operations.
  iree_allocator_t host_allocator;
  // Resolves waits held on the host. Borrowed.
  iree_async_proactor_t* proactor;
  // Device that owns the queue. Borrowed.
  iree_hal_metal_native_device_t* native_device;
  // Owned native queue.
  iree_hal_metal_native_queue_t* native_queue;
  // Storage of held operations and resource sets.
  iree_arena_block_pool_t block_pool;
  // Tracker of the device group, or NULL. Borrowed; changes only while idle.
  iree_async_frontier_tracker_t* frontier_tracker;
  // Timeline of the queue in |frontier_tracker|. Epochs are batch sequences.
  iree_async_axis_t axis;

  // Guards everything below, and encoding.
  iree_slim_mutex_t mutex;
  // Batch being encoded, or NULL.
  iree_hal_metal_batch_t* open_batch;
  // Committed batches that have not retired, oldest first.
  iree_hal_metal_batch_t* committed_head;
  iree_hal_metal_batch_t* committed_tail;
  // Number of committed batches the GPU has not finished.
  iree_host_size_t running_count;
  // Retired batches available for reuse.
  iree_hal_metal_batch_t* free_head;
  iree_host_size_t free_count;
  // Sequence of the most recently created batch. The first is 1.
  uint64_t last_sequence;
  // Sequence of the last batch that failed, or 0, and its owned status.
  uint64_t failed_sequence;
  iree_status_t failure_status;
  // Whether a thread is retiring batches.
  bool is_retiring;
  // Number of operations held on the host or running there.
  iree_host_size_t held_count;
  // Posted when the queue may have become idle.
  iree_notification_t idle_notification;
} iree_hal_metal_queue_t;

iree_status_t iree_hal_metal_queue_initialize(
    const iree_hal_queue_family_t* queue_family,
    iree_hal_metal_native_device_t* native_device,
    iree_async_proactor_t* proactor, iree_allocator_t host_allocator,
    iree_hal_metal_queue_t* out_queue);

// Waits for all work and releases everything but the storage. Nobody else may
// hold references to the ports.
void iree_hal_metal_queue_deinitialize(iree_hal_metal_queue_t* queue);

// Waits until all accepted work has completed. Work that waits for a semaphore
// nobody signals blocks this forever.
void iree_hal_metal_queue_wait_idle(iree_hal_metal_queue_t* queue);

// Sets the timeline the queue reports progress on. The queue must be idle.
void iree_hal_metal_queue_set_frontier(iree_hal_metal_queue_t* queue,
                                       iree_async_frontier_tracker_t* tracker,
                                       iree_async_axis_t axis);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // IREE_HAL_DRIVER_METAL_QUEUE_H_

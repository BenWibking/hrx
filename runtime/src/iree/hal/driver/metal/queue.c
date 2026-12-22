// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/queue.h"

#include "iree/async/operations/semaphore.h"
#include "iree/hal/driver/metal/allocation.h"
#include "iree/hal/driver/metal/buffer.h"
#include "iree/hal/driver/metal/command_buffer.h"
#include "iree/hal/driver/metal/dispatch.h"
#include "iree/hal/driver/metal/schedule.h"
#include "iree/hal/driver/metal/transfer.h"
#include "iree/hal/utils/file_transfer.h"
#include "iree/hal/utils/resource_set.h"

enum {
  // Commands or operations after which an operation that would add a level
  // goes to a new batch. Until then the sequences of a batch can still become
  // equally long, which gives the GPU the most to overlap.
  IREE_HAL_METAL_BATCH_TARGET_COMMAND_COUNT = 128,
  // Commands or operations after which any operation goes to a new batch.
  IREE_HAL_METAL_BATCH_MAX_COMMAND_COUNT = 1024,
  // Running batches to aim for. The second one runs while the host learns that
  // the first has completed.
  IREE_HAL_METAL_TARGET_RUNNING_BATCH_COUNT = 2,
  // Argument and staging memory every batch keeps.
  IREE_HAL_METAL_BATCH_MEMORY_LENGTH = 64 * 1024,
  // Alignment of argument blocks and staged data.
  IREE_HAL_METAL_BATCH_MEMORY_ALIGNMENT = 64,
  // Idle batches kept for reuse.
  IREE_HAL_METAL_MAX_FREE_BATCH_COUNT = 8,
  // Transfers up to this length that have nothing to wait for are copied by the
  // calling thread, which is faster than starting the GPU.
  IREE_HAL_METAL_MAX_INLINE_TRANSFER_LENGTH = 64 * 1024,
  // Uploads beyond this length are copied by the host once their waits resolve
  // instead of being staged for the GPU.
  IREE_HAL_METAL_MAX_STAGED_UPLOAD_LENGTH = 1024 * 1024,
};

//===----------------------------------------------------------------------===//
// Batches
//===----------------------------------------------------------------------===//

// One value of a semaphore signaled by a batch.
typedef struct iree_hal_metal_batch_signal_point_t {
  // Point with the next lower value, or NULL.
  struct iree_hal_metal_batch_signal_point_t* previous;
  uint64_t value;
  // First level of the batch that runs after all operations that signal this
  // value or a lower one.
  iree_host_size_t next_level;
} iree_hal_metal_batch_signal_point_t;

// A semaphore a batch signals when it retires.
typedef struct iree_hal_metal_batch_signal_t {
  // Retained semaphore, unique within the batch.
  iree_hal_semaphore_t* semaphore;
  // Point with the highest value, in the arena of the batch.
  iree_hal_metal_batch_signal_point_t* last_point;
} iree_hal_metal_batch_signal_t;

// Memory shared with the GPU for the duration of a batch.
typedef struct iree_hal_metal_batch_memory_t {
  // Next block of the same batch.
  struct iree_hal_metal_batch_memory_t* next;
  // Owned buffer.
  iree_hal_metal_native_buffer_t* buffer;
  // Host and device addresses of the first byte.
  uint8_t* host_pointer;
  uint64_t device_address;
  // Size and used prefix in bytes.
  iree_host_size_t length;
  iree_host_size_t used;
} iree_hal_metal_batch_memory_t;

struct iree_hal_metal_batch_t {
  // Next committed or free batch.
  iree_hal_metal_batch_t* next;
  // Queue the batch belongs to.
  iree_hal_metal_queue_t* queue;
  // Owned command buffer.
  iree_hal_metal_native_batch_t* native_batch;
  // Position in the queue's order.
  uint64_t sequence;
  // Oldest batch this one may depend on, or 0 if it is independent.
  uint64_t dependency_sequence;
  // Commands to encode when the batch is committed. Batches with only
  // semaphores have none.
  iree_hal_metal_schedule_t schedule;
  // Storage of the scheduled commands.
  iree_arena_allocator_t arena;
  // Whether the GPU is done, or was not needed.
  bool is_complete;
  // Owned result once complete.
  iree_status_t status;
  // Number of operations, including those with nothing to encode.
  iree_host_size_t operation_count;
  // Memory blocks, newest first. The last one is kept for reuse.
  iree_hal_metal_batch_memory_t* memory;
  // Buffers and executables retained until the batch retires.
  iree_hal_resource_set_t* resource_set;
  // Semaphores to signal.
  iree_host_size_t signal_count;
  iree_host_size_t signal_capacity;
  iree_hal_metal_batch_signal_t* signals;
};

static void iree_hal_metal_batch_memory_release(
    iree_hal_metal_queue_t* queue, iree_hal_metal_batch_memory_t* memory) {
  iree_hal_metal_native_buffer_release(queue->native_device, memory->buffer);
  iree_allocator_free(queue->host_allocator, memory);
}

// Adds a block of at least |minimum_length| bytes to |batch|.
static iree_status_t iree_hal_metal_batch_grow_memory(
    iree_hal_metal_batch_t* batch, iree_host_size_t minimum_length) {
  iree_hal_metal_queue_t* queue = batch->queue;
  iree_host_size_t length = 0;
  if (!iree_host_size_checked_align(
          iree_max(minimum_length, IREE_HAL_METAL_BATCH_MEMORY_LENGTH),
          IREE_HAL_METAL_NATIVE_PAGE_SIZE, &length)) {
    return iree_make_status(IREE_STATUS_RESOURCE_EXHAUSTED,
                            "operation needs too much staging memory");
  }
  iree_hal_metal_batch_memory_t* memory = NULL;
  IREE_RETURN_IF_ERROR(iree_allocator_malloc(queue->host_allocator,
                                             sizeof(*memory), (void**)&memory));
  memset(memory, 0, sizeof(*memory));
  iree_status_t status = iree_hal_metal_native_buffer_allocate(
      queue->native_device, length, &memory->buffer);
  if (!iree_status_is_ok(status)) {
    iree_allocator_free(queue->host_allocator, memory);
    return status;
  }
  memory->host_pointer = iree_hal_metal_native_buffer_contents(memory->buffer);
  memory->device_address =
      iree_hal_metal_native_buffer_device_address(memory->buffer);
  memory->length = length;
  memory->next = batch->memory;
  batch->memory = memory;
  return iree_ok_status();
}

// Memory for one operation.
typedef struct iree_hal_metal_batch_range_t {
  uint8_t* host_pointer;
  uint64_t device_address;
} iree_hal_metal_batch_range_t;

static iree_status_t iree_hal_metal_batch_reserve_memory(
    iree_hal_metal_batch_t* batch, iree_host_size_t length,
    iree_hal_metal_batch_range_t* out_range) {
  const iree_hal_metal_batch_memory_t* current = batch->memory;
  if (!current || length > current->length - current->used) {
    IREE_RETURN_IF_ERROR(iree_hal_metal_batch_grow_memory(batch, length));
  }
  iree_hal_metal_batch_memory_t* memory = batch->memory;
  out_range->host_pointer = memory->host_pointer + memory->used;
  out_range->device_address = memory->device_address + memory->used;
  // Blocks are whole pages, so the aligned end is still inside.
  memory->used +=
      iree_host_align(length, IREE_HAL_METAL_BATCH_MEMORY_ALIGNMENT);
  return iree_ok_status();
}

static void iree_hal_metal_batch_destroy(iree_hal_metal_batch_t* batch) {
  iree_hal_metal_queue_t* queue = batch->queue;
  while (batch->memory) {
    iree_hal_metal_batch_memory_t* memory = batch->memory;
    batch->memory = memory->next;
    iree_hal_metal_batch_memory_release(queue, memory);
  }
  iree_hal_resource_set_free(batch->resource_set);
  iree_hal_metal_schedule_deinitialize(&batch->schedule);
  iree_arena_deinitialize(&batch->arena);
  if (batch->native_batch) {
    iree_hal_metal_native_batch_destroy(batch->native_batch);
  }
  iree_allocator_free(queue->host_allocator, batch->signals);
  iree_allocator_free(queue->host_allocator, batch);
}

// Returns an empty batch, reusing a retired one if possible.
static iree_status_t iree_hal_metal_queue_acquire_batch(
    iree_hal_metal_queue_t* queue, iree_hal_metal_batch_t** out_batch) {
  iree_hal_metal_batch_t* batch = queue->free_head;
  iree_status_t status = iree_ok_status();
  if (batch) {
    queue->free_head = batch->next;
    --queue->free_count;
    batch->next = NULL;
  } else {
    IREE_RETURN_IF_ERROR(iree_allocator_malloc(queue->host_allocator,
                                               sizeof(*batch), (void**)&batch));
    memset(batch, 0, sizeof(*batch));
    batch->queue = queue;
    iree_hal_metal_schedule_initialize(queue->host_allocator, &batch->schedule);
    iree_arena_initialize(&queue->block_pool, &batch->arena);
    status = iree_hal_metal_native_batch_create(queue->native_queue,
                                                &batch->native_batch);
  }
  if (iree_status_is_ok(status)) {
    status = iree_hal_resource_set_allocate(&queue->block_pool,
                                            &batch->resource_set);
  }
  if (!iree_status_is_ok(status)) {
    iree_hal_metal_batch_destroy(batch);
    return status;
  }
  batch->sequence = ++queue->last_sequence;
  *out_batch = batch;
  return iree_ok_status();
}

// Clears a retired batch whose signals and resources are already released.
static void iree_hal_metal_queue_recycle_batch(iree_hal_metal_queue_t* queue,
                                               iree_hal_metal_batch_t* batch) {
  if (queue->free_count == IREE_HAL_METAL_MAX_FREE_BATCH_COUNT) {
    iree_hal_metal_batch_destroy(batch);
    return;
  }
  while (batch->memory && batch->memory->next) {
    iree_hal_metal_batch_memory_t* memory = batch->memory;
    batch->memory = memory->next;
    iree_hal_metal_batch_memory_release(queue, memory);
  }
  if (batch->memory) {
    batch->memory->used = 0;
  }
  batch->dependency_sequence = 0;
  iree_hal_metal_schedule_reset(&batch->schedule);
  iree_arena_reset(&batch->arena);
  batch->is_complete = false;
  batch->operation_count = 0;
  batch->next = queue->free_head;
  queue->free_head = batch;
  ++queue->free_count;
}

static iree_hal_metal_batch_signal_t* iree_hal_metal_batch_find_signal(
    iree_hal_metal_batch_t* batch, const iree_hal_semaphore_t* semaphore) {
  for (iree_host_size_t i = 0; i < batch->signal_count; ++i) {
    if (batch->signals[i].semaphore == semaphore) {
      return &batch->signals[i];
    }
  }
  return NULL;
}

// Makes room for |count| more signals and allocates their |out_points|.
static iree_status_t iree_hal_metal_batch_reserve_signals(
    iree_hal_metal_batch_t* batch, iree_host_size_t count,
    iree_hal_metal_batch_signal_point_t** out_points) {
  *out_points = NULL;
  if (!count) {
    return iree_ok_status();
  }
  if (count > batch->signal_capacity - batch->signal_count) {
    const iree_host_size_t capacity =
        iree_max(2 * batch->signal_capacity, batch->signal_count + count);
    IREE_RETURN_IF_ERROR(iree_allocator_realloc_array(
        batch->queue->host_allocator, capacity, sizeof(*batch->signals),
        (void**)&batch->signals));
    batch->signal_capacity = capacity;
  }
  return iree_arena_allocate_array(&batch->arena, count, sizeof(**out_points),
                                   (void**)out_points);
}

// Adds |signals| of an operation that completes before |next_level|, using
// |points| from iree_hal_metal_batch_reserve_signals.
static void iree_hal_metal_batch_append_signals(
    iree_hal_metal_batch_t* batch, iree_hal_semaphore_list_t signals,
    iree_host_size_t next_level, iree_hal_metal_batch_signal_point_t* points) {
  for (iree_host_size_t i = 0; i < signals.count; ++i) {
    iree_hal_metal_batch_signal_t* signal =
        iree_hal_metal_batch_find_signal(batch, signals.semaphores[i]);
    if (!signal) {
      signal = &batch->signals[batch->signal_count++];
      *signal =
          (iree_hal_metal_batch_signal_t){.semaphore = signals.semaphores[i]};
      iree_hal_semaphore_retain(signal->semaphore);
    }
    // Values nearly always increase, so the loop rarely runs.
    const uint64_t value = signals.payload_values[i];
    iree_hal_metal_batch_signal_point_t** link = &signal->last_point;
    while (*link && (*link)->value > value) {
      (*link)->next_level = iree_max((*link)->next_level, next_level);
      link = &(*link)->previous;
    }
    points[i] = (iree_hal_metal_batch_signal_point_t){
        .previous = *link,
        .value = value,
        .next_level =
            *link ? iree_max((*link)->next_level, next_level) : next_level,
    };
    *link = &points[i];
  }
}

//===----------------------------------------------------------------------===//
// Scheduled commands
//===----------------------------------------------------------------------===//

// A command ready to encode.
typedef struct iree_hal_metal_scheduled_command_t {
  // Position in the schedule. Must be first.
  iree_hal_metal_schedule_entry_t entry;
  iree_hal_metal_command_type_t type;
  union {
    iree_hal_metal_prepared_dispatch_t dispatch;
    iree_hal_metal_transfer_dispatch_t transfer;
  };
} iree_hal_metal_scheduled_command_t;

// Commands of one operation before they are scheduled.
typedef struct iree_hal_metal_command_sequence_t {
  iree_hal_metal_schedule_entry_t* head;
  iree_hal_metal_schedule_entry_t* tail;
  // Whether the next command runs after all earlier ones.
  bool has_pending_barrier;
} iree_hal_metal_command_sequence_t;

// Adds a command in the arena of |batch| to |sequence|. The caller initializes
// the rest of it.
static iree_status_t iree_hal_metal_batch_append_command(
    iree_hal_metal_batch_t* batch, iree_hal_metal_command_sequence_t* sequence,
    iree_hal_metal_command_type_t type,
    iree_hal_metal_scheduled_command_t** out_command) {
  iree_hal_metal_scheduled_command_t* command = NULL;
  IREE_RETURN_IF_ERROR(
      iree_arena_allocate(&batch->arena, sizeof(*command), (void**)&command));
  command->entry = (iree_hal_metal_schedule_entry_t){
      .needs_barrier = sequence->has_pending_barrier};
  command->type = type;
  sequence->has_pending_barrier = false;
  if (sequence->tail) {
    sequence->tail->next = &command->entry;
  } else {
    sequence->head = &command->entry;
  }
  sequence->tail = &command->entry;
  *out_command = command;
  return iree_ok_status();
}

// Encodes all scheduled commands.
static void iree_hal_metal_batch_encode(iree_hal_metal_batch_t* batch) {
  iree_hal_metal_native_batch_t* native_batch = batch->native_batch;
  iree_hal_metal_native_batch_begin(native_batch,
                                    batch->dependency_sequence != 0);
  for (iree_host_size_t i = 0; i < batch->schedule.level_count; ++i) {
    if (i) {
      iree_hal_metal_native_batch_barrier(native_batch);
    }
    for (iree_hal_metal_schedule_entry_t* entry =
             batch->schedule.levels[i].head;
         entry; entry = entry->next) {
      const iree_hal_metal_scheduled_command_t* command =
          (const iree_hal_metal_scheduled_command_t*)entry;
      if (command->type == IREE_HAL_METAL_COMMAND_TYPE_DISPATCH) {
        iree_hal_metal_prepared_dispatch_encode(&command->dispatch,
                                                native_batch);
      } else {
        iree_hal_metal_native_batch_transfer(
            native_batch, command->transfer.kernel,
            command->transfer.argument_address, command->transfer.thread_count);
      }
    }
  }
}

//===----------------------------------------------------------------------===//
// Committing and retiring
//===----------------------------------------------------------------------===//

static void iree_hal_metal_queue_retire_and_unlock(
    iree_hal_metal_queue_t* queue);

static void iree_hal_metal_queue_batch_completed(void* user_data,
                                                 iree_status_t status);

// Commits the open batch if there is one. The mutex must be held, and the
// caller retires batches before releasing it.
static void iree_hal_metal_queue_commit_open_batch(
    iree_hal_metal_queue_t* queue) {
  iree_hal_metal_batch_t* batch = queue->open_batch;
  if (!batch) {
    return;
  }
  queue->open_batch = NULL;
  if (queue->committed_tail) {
    queue->committed_tail->next = batch;
  } else {
    queue->committed_head = batch;
  }
  queue->committed_tail = batch;
  if (batch->schedule.level_count) {
    iree_hal_metal_batch_encode(batch);
    ++queue->running_count;
    iree_hal_metal_native_batch_commit(
        batch->native_batch, iree_hal_metal_queue_batch_completed, batch);
  } else {
    batch->is_complete = true;
  }
}

// Commits the open batch if the GPU is idle. If only one batch is running, the
// open one waits for an operation that would add a level or for a completion,
// whichever comes first, to collect more work that can overlap.
static void iree_hal_metal_queue_maybe_commit(iree_hal_metal_queue_t* queue) {
  if (!queue->running_count) {
    iree_hal_metal_queue_commit_open_batch(queue);
  }
}

static void iree_hal_metal_queue_batch_completed(void* user_data,
                                                 iree_status_t status) {
  iree_hal_metal_batch_t* batch = user_data;
  iree_hal_metal_queue_t* queue = batch->queue;
  iree_slim_mutex_lock(&queue->mutex);
  batch->status = status;
  batch->is_complete = true;
  --queue->running_count;
  // Keep the GPU busy while this thread signals.
  if (queue->running_count < IREE_HAL_METAL_TARGET_RUNNING_BATCH_COUNT) {
    iree_hal_metal_queue_commit_open_batch(queue);
  }
  // Unlocking first would let another thread retire this batch and destroy the
  // queue.
  iree_hal_metal_queue_retire_and_unlock(queue);
}

// Takes the result of |batch|, which also fails if a batch it may depend on
// did. The mutex must be held.
static iree_status_t iree_hal_metal_queue_take_batch_status(
    iree_hal_metal_queue_t* queue, iree_hal_metal_batch_t* batch) {
  iree_status_t status = batch->status;
  batch->status = iree_ok_status();
  if (iree_status_is_ok(status) && batch->dependency_sequence &&
      queue->failed_sequence >= batch->dependency_sequence) {
    status = iree_status_clone(queue->failure_status);
  }
  if (!iree_status_is_ok(status)) {
    iree_status_free(queue->failure_status);
    queue->failure_status = iree_status_clone(status);
    queue->failed_sequence = batch->sequence;
  }
  return status;
}

// Releases what |batch| used and publishes its result. Runs user code, so the
// mutex must not be held.
static void iree_hal_metal_queue_publish_batch(iree_hal_metal_queue_t* queue,
                                               iree_hal_metal_batch_t* batch,
                                               iree_status_t status) {
  iree_hal_resource_set_free(batch->resource_set);
  batch->resource_set = NULL;
  iree_async_single_frontier_t frontier_storage;
  const iree_async_frontier_t* frontier = NULL;
  if (queue->frontier_tracker) {
    iree_async_single_frontier_initialize(&frontier_storage, queue->axis,
                                          batch->sequence);
    frontier = iree_async_single_frontier_as_const_frontier(&frontier_storage);
    iree_async_frontier_tracker_advance(queue->frontier_tracker, queue->axis,
                                        batch->sequence);
  }
  for (iree_host_size_t i = 0; i < batch->signal_count; ++i) {
    iree_hal_metal_batch_signal_t* signal = &batch->signals[i];
    iree_status_t signal_status =
        iree_status_is_ok(status)
            ? iree_hal_semaphore_signal(signal->semaphore,
                                        signal->last_point->value, frontier)
            : iree_status_clone(status);
    if (!iree_status_is_ok(signal_status)) {
      iree_hal_semaphore_fail(signal->semaphore, signal_status);
    }
    iree_hal_semaphore_release(signal->semaphore);
  }
  iree_status_free(status);
}

// Retires completed batches from the front of the queue. One thread at a time
// does so, which keeps signals in order; it also picks up batches completed by
// others meanwhile. The mutex must be held and is released.
static void iree_hal_metal_queue_retire_and_unlock(
    iree_hal_metal_queue_t* queue) {
  if (queue->is_retiring) {
    iree_slim_mutex_unlock(&queue->mutex);
    return;
  }
  queue->is_retiring = true;
  while (queue->committed_head && queue->committed_head->is_complete) {
    iree_hal_metal_batch_t* batch = queue->committed_head;
    iree_status_t status = iree_hal_metal_queue_take_batch_status(queue, batch);
    iree_slim_mutex_unlock(&queue->mutex);
    iree_hal_metal_queue_publish_batch(queue, batch, status);
    iree_slim_mutex_lock(&queue->mutex);
    // The batch stays listed until its semaphores are signaled so that work
    // submitted meanwhile finds them either here or satisfied.
    batch->signal_count = 0;
    queue->committed_head = batch->next;
    if (!queue->committed_head) {
      queue->committed_tail = NULL;
    }
    iree_hal_metal_queue_recycle_batch(queue, batch);
  }
  queue->is_retiring = false;
  // Posted under the mutex so that the queue outlives the call.
  iree_notification_post(&queue->idle_notification, IREE_ALL_WAITERS);
  iree_slim_mutex_unlock(&queue->mutex);
}

//===----------------------------------------------------------------------===//
// Dependencies
//===----------------------------------------------------------------------===//

// What must happen before an operation can run.
typedef struct iree_hal_metal_dependencies_t {
  // Some wait can only be resolved by the host. The rest is then meaningless.
  bool on_host;
  // Some wait is signaled by a committed batch.
  bool on_earlier_batch;
  // Some wait is signaled by the open batch.
  bool on_open_batch;
  // First level of the open batch that runs after its signals of the waits.
  iree_host_size_t start_level;
} iree_hal_metal_dependencies_t;

// Classifies |waits|. The mutex must be held, and the result holds only as long
// as it is.
static iree_hal_metal_dependencies_t iree_hal_metal_queue_resolve_waits(
    iree_hal_metal_queue_t* queue, iree_hal_semaphore_list_t waits) {
  iree_hal_metal_dependencies_t dependencies = {0};
  for (iree_host_size_t i = 0; i < waits.count; ++i) {
    iree_hal_semaphore_t* semaphore = waits.semaphores[i];
    const uint64_t value = waits.payload_values[i];
    uint64_t current_value = 0;
    iree_status_t status = iree_hal_semaphore_query(semaphore, &current_value);
    if (!iree_status_is_ok(status)) {
      // The host wait delivers the failure.
      iree_status_free(status);
      dependencies.on_host = true;
      return dependencies;
    }
    if (current_value >= value) {
      continue;
    }
    iree_hal_metal_batch_signal_t* signal =
        queue->open_batch
            ? iree_hal_metal_batch_find_signal(queue->open_batch, semaphore)
            : NULL;
    bool is_found = false;
    for (iree_hal_metal_batch_t* batch = queue->committed_head; batch;
         batch = batch->next) {
      const iree_hal_metal_batch_signal_t* committed_signal =
          iree_hal_metal_batch_find_signal(batch, semaphore);
      if (committed_signal && committed_signal->last_point->value >= value) {
        is_found = true;
        break;
      }
    }
    if (is_found) {
      dependencies.on_earlier_batch = true;
    } else if (signal && signal->last_point->value >= value) {
      // The lowest sufficient value is reached first.
      const iree_hal_metal_batch_signal_point_t* point = signal->last_point;
      while (point->previous && point->previous->value >= value) {
        point = point->previous;
      }
      dependencies.on_open_batch = true;
      dependencies.start_level =
          iree_max(dependencies.start_level, point->next_level);
    } else {
      dependencies.on_host = true;
      return dependencies;
    }
  }
  return dependencies;
}

// Returns whether an operation that starts at |start_level| should go to a new
// batch instead of the open one. The mutex must be held.
static bool iree_hal_metal_queue_should_split_batch(
    const iree_hal_metal_queue_t* queue, iree_host_size_t start_level) {
  const iree_hal_metal_batch_t* batch = queue->open_batch;
  if (!batch) {
    return false;
  }
  const iree_host_size_t count =
      iree_max(batch->operation_count, batch->schedule.entry_count);
  if (count >= IREE_HAL_METAL_BATCH_MAX_COMMAND_COUNT) {
    return true;
  }
  const bool adds_level =
      batch->schedule.level_count && start_level == batch->schedule.level_count;
  return adds_level &&
         (queue->running_count < IREE_HAL_METAL_TARGET_RUNNING_BATCH_COUNT ||
          count >= IREE_HAL_METAL_BATCH_TARGET_COMMAND_COUNT);
}

// Returns the batch to add an operation with |dependencies| to, and updates
// them if the batch they refer to was committed. The mutex must be held.
static iree_status_t iree_hal_metal_queue_prepare_batch(
    iree_hal_metal_queue_t* queue, iree_hal_metal_dependencies_t* dependencies,
    iree_hal_metal_batch_t** out_batch) {
  if (iree_hal_metal_queue_should_split_batch(queue,
                                              dependencies->start_level)) {
    iree_hal_metal_queue_commit_open_batch(queue);
    // Even waits at level 0 matter: they may pass on earlier batches.
    dependencies->on_earlier_batch |= dependencies->on_open_batch;
    dependencies->on_open_batch = false;
    dependencies->start_level = 0;
  }
  const bool needs_earlier_batches =
      dependencies->on_earlier_batch && queue->committed_head;
  if (!queue->open_batch) {
    IREE_RETURN_IF_ERROR(
        iree_hal_metal_queue_acquire_batch(queue, &queue->open_batch));
  }
  // The whole batch then runs after them, which costs independent operations
  // some overlap but keeps batches large.
  if (needs_earlier_batches && !queue->open_batch->dependency_sequence) {
    queue->open_batch->dependency_sequence = queue->committed_head->sequence;
  }
  *out_batch = queue->open_batch;
  return iree_ok_status();
}

//===----------------------------------------------------------------------===//
// Operations
//===----------------------------------------------------------------------===//

typedef enum iree_hal_metal_operation_type_e {
  IREE_HAL_METAL_OPERATION_TYPE_BARRIER = 0,
  IREE_HAL_METAL_OPERATION_TYPE_DISPATCH,
  IREE_HAL_METAL_OPERATION_TYPE_TRANSFER,
  IREE_HAL_METAL_OPERATION_TYPE_EXECUTE,
  IREE_HAL_METAL_OPERATION_TYPE_HOST_CALL,
  IREE_HAL_METAL_OPERATION_TYPE_FILE_TRANSFER,
  IREE_HAL_METAL_OPERATION_TYPE_ALLOCA,
  IREE_HAL_METAL_OPERATION_TYPE_DEALLOCA,
} iree_hal_metal_operation_type_t;

// A validated operation. Pointers are borrowed from the caller during
// submission and from the operation's arena once it is held.
typedef struct iree_hal_metal_operation_t {
  iree_hal_metal_operation_type_t type;
  // Whether it runs on the host instead of in a batch.
  bool is_host_operation;
  union {
    iree_hal_metal_dispatch_t dispatch;
    struct {
      iree_host_size_t count;
      const iree_hal_transfer_operation_t* values;
    } transfer;
    struct {
      iree_hal_command_buffer_t* command_buffer;
      iree_hal_buffer_binding_table_t binding_table;
      iree_hal_queue_execute_flags_t flags;
    } execute;
    struct {
      // Queue the call was submitted to. Borrowed.
      iree_hal_queue_t* queue;
      iree_hal_host_call_t call;
      uint64_t args[4];
      iree_hal_host_call_flags_t flags;
    } host_call;
    struct {
      // Whether the files are read or written.
      iree_hal_memory_access_t file_access;
      iree_hal_file_transfer_batch_t batch;
    } file_transfer;
    struct {
      // Owned once the operation is held.
      iree_hal_metal_allocation_t* allocation;
    } alloca;
    struct {
      iree_hal_pool_t* pool;
      iree_host_size_t count;
      iree_hal_buffer_t* const* buffers;
      // Storage for the reservations of |buffers|.
      iree_hal_pool_reservation_t* reservations;
      // Whether |buffers| are marked for deallocation.
      bool is_begun;
    } dealloca;
  };
} iree_hal_metal_operation_t;

//===----------------------------------------------------------------------===//
// Dispatches
//===----------------------------------------------------------------------===//

// Adds |dispatch| to |sequence| with an argument block in the memory of
// |batch|.
static iree_status_t iree_hal_metal_batch_prepare_dispatch(
    iree_hal_metal_batch_t* batch, const iree_hal_metal_dispatch_t* dispatch,
    iree_hal_buffer_binding_table_t binding_table,
    iree_hal_metal_command_sequence_t* sequence) {
  iree_hal_metal_batch_range_t block = {0};
  const uint32_t block_length = iree_hal_metal_dispatch_block_length(dispatch);
  if (block_length) {
    IREE_RETURN_IF_ERROR(
        iree_hal_metal_batch_reserve_memory(batch, block_length, &block));
  }
  iree_hal_metal_scheduled_command_t* command = NULL;
  IREE_RETURN_IF_ERROR(iree_hal_metal_batch_append_command(
      batch, sequence, IREE_HAL_METAL_COMMAND_TYPE_DISPATCH, &command));
  return iree_hal_metal_dispatch_prepare(
      dispatch, binding_table, block.host_pointer, block.device_address,
      &command->dispatch);
}

static iree_status_t iree_hal_metal_operation_retain_dispatch(
    const iree_hal_metal_operation_t* operation,
    iree_hal_resource_set_t* resource_set) {
  if (iree_any_bit_set(operation->dispatch.flags,
                       IREE_HAL_DISPATCH_FLAG_BORROW_RESOURCE_LIFETIMES)) {
    return iree_ok_status();
  }
  return iree_hal_metal_dispatch_retain_resources(&operation->dispatch,
                                                  resource_set);
}

static iree_status_t iree_hal_metal_batch_prepare_dispatch_operation(
    iree_hal_metal_batch_t* batch, const iree_hal_metal_operation_t* operation,
    iree_hal_metal_command_sequence_t* sequence) {
  IREE_RETURN_IF_ERROR(iree_hal_metal_batch_prepare_dispatch(
      batch, &operation->dispatch, iree_hal_buffer_binding_table_empty(),
      sequence));
  return iree_hal_metal_operation_retain_dispatch(operation,
                                                  batch->resource_set);
}

//===----------------------------------------------------------------------===//
// Transfers
//===----------------------------------------------------------------------===//

static iree_status_t iree_hal_metal_transfers_run_on_host(
    const iree_hal_metal_operation_t* operation) {
  for (iree_host_size_t i = 0; i < operation->transfer.count; ++i) {
    if (!iree_hal_transfer_operation_length(&operation->transfer.values[i])) {
      continue;
    }
    const iree_hal_metal_transfer_t transfer =
        iree_hal_metal_transfer_from_operation(&operation->transfer.values[i]);
    iree_hal_metal_resolved_transfer_t resolved;
    IREE_RETURN_IF_ERROR(iree_hal_metal_transfer_resolve(
        &transfer, iree_hal_buffer_binding_table_empty(), &resolved));
    iree_hal_metal_resolved_transfer_run_on_host(&resolved);
  }
  return iree_ok_status();
}

// Adds the dispatches of |transfer| to |sequence| with their arguments and
// staged data in the memory of |batch|.
static iree_status_t iree_hal_metal_batch_prepare_transfer(
    iree_hal_metal_batch_t* batch, const iree_hal_metal_transfer_t* transfer,
    iree_hal_buffer_binding_table_t binding_table,
    iree_hal_metal_command_sequence_t* sequence) {
  iree_hal_metal_resolved_transfer_t resolved;
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_transfer_resolve(transfer, binding_table, &resolved));
  iree_host_size_t memory_length = 0;
  iree_host_size_t capacity = 0;
  IREE_RETURN_IF_ERROR(iree_hal_metal_resolved_transfer_calculate_requirements(
      &resolved, &memory_length, &capacity));
  iree_hal_metal_batch_range_t memory = {0};
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_batch_reserve_memory(batch, memory_length, &memory));
  iree_hal_metal_transfer_dispatch_t* dispatches = NULL;
  IREE_RETURN_IF_ERROR(iree_arena_allocate_array(
      &batch->arena, capacity, sizeof(*dispatches), (void**)&dispatches));
  const iree_host_size_t count = iree_hal_metal_resolved_transfer_prepare(
      &resolved, memory.host_pointer, memory.device_address, dispatches);
  for (iree_host_size_t i = 0; i < count; ++i) {
    iree_hal_metal_scheduled_command_t* command = NULL;
    IREE_RETURN_IF_ERROR(iree_hal_metal_batch_append_command(
        batch, sequence, IREE_HAL_METAL_COMMAND_TYPE_TRANSFER, &command));
    command->transfer = dispatches[i];
  }
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_batch_prepare_transfer_operation(
    iree_hal_metal_batch_t* batch, const iree_hal_metal_operation_t* operation,
    iree_hal_metal_command_sequence_t* sequence) {
  IREE_RETURN_IF_ERROR(iree_hal_metal_native_queue_prepare_transfers(
      batch->queue->native_queue));
  for (iree_host_size_t i = 0; i < operation->transfer.count; ++i) {
    if (!iree_hal_transfer_operation_length(&operation->transfer.values[i])) {
      continue;
    }
    const iree_hal_metal_transfer_t transfer =
        iree_hal_metal_transfer_from_operation(&operation->transfer.values[i]);
    IREE_RETURN_IF_ERROR(iree_hal_metal_batch_prepare_transfer(
        batch, &transfer, iree_hal_buffer_binding_table_empty(), sequence));
    iree_hal_buffer_t* buffers[2] = {transfer.source_ref.buffer,
                                     transfer.target_ref.buffer};
    IREE_RETURN_IF_ERROR(iree_hal_resource_set_insert(
        batch->resource_set, IREE_ARRAYSIZE(buffers), buffers));
  }
  return iree_ok_status();
}

//===----------------------------------------------------------------------===//
// Command buffers
//===----------------------------------------------------------------------===//

static iree_status_t iree_hal_metal_operation_retain_execute(
    const iree_hal_metal_operation_t* operation,
    iree_hal_resource_set_t* resource_set) {
  IREE_RETURN_IF_ERROR(iree_hal_resource_set_insert(
      resource_set, 1, &operation->execute.command_buffer));
  if (iree_any_bit_set(
          operation->execute.flags,
          IREE_HAL_QUEUE_EXECUTE_FLAG_BORROW_BINDING_TABLE_LIFETIME)) {
    return iree_ok_status();
  }
  const iree_hal_buffer_binding_table_t table =
      operation->execute.binding_table;
  return iree_hal_resource_set_insert_strided(
      resource_set, table.count, table.bindings,
      offsetof(iree_hal_buffer_binding_t, buffer), sizeof(*table.bindings));
}

static iree_status_t iree_hal_metal_batch_prepare_execute_operation(
    iree_hal_metal_batch_t* batch, const iree_hal_metal_operation_t* operation,
    iree_hal_metal_command_sequence_t* sequence) {
  const iree_hal_metal_command_list_t commands =
      iree_hal_metal_command_buffer_commands(operation->execute.command_buffer);
  if (commands.has_transfers) {
    IREE_RETURN_IF_ERROR(iree_hal_metal_native_queue_prepare_transfers(
        batch->queue->native_queue));
  }
  iree_host_size_t i = 0;
  for (const iree_hal_metal_command_t* command = commands.head; command;
       command = command->next, ++i) {
    // Stays pending if the command turns out to be empty.
    sequence->has_pending_barrier |= command->needs_barrier;
    iree_status_t status =
        command->type == IREE_HAL_METAL_COMMAND_TYPE_DISPATCH
            ? iree_hal_metal_batch_prepare_dispatch(
                  batch, &command->dispatch, operation->execute.binding_table,
                  sequence)
            : iree_hal_metal_batch_prepare_transfer(
                  batch, &command->transfer, operation->execute.binding_table,
                  sequence);
    if (!iree_status_is_ok(status)) {
      return iree_status_annotate_f(status, "command %" PRIhsz, i);
    }
  }
  return iree_hal_metal_operation_retain_execute(operation,
                                                 batch->resource_set);
}

//===----------------------------------------------------------------------===//
// Scheduling
//===----------------------------------------------------------------------===//

// Adds |operation| to the open batch. On failure nothing was scheduled and
// |signals| are untouched. The mutex must be held, and the caller retires
// batches before releasing it.
static iree_status_t iree_hal_metal_queue_schedule_operation(
    iree_hal_metal_queue_t* queue, const iree_hal_metal_operation_t* operation,
    iree_hal_metal_dependencies_t dependencies,
    iree_hal_semaphore_list_t signals) {
  iree_hal_metal_batch_t* batch = NULL;
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_queue_prepare_batch(queue, &dependencies, &batch));
  iree_hal_metal_batch_signal_point_t* points = NULL;
  iree_status_t status =
      iree_hal_metal_batch_reserve_signals(batch, signals.count, &points);
  iree_hal_metal_command_sequence_t sequence = {0};
  if (iree_status_is_ok(status)) {
    switch (operation->type) {
      case IREE_HAL_METAL_OPERATION_TYPE_DISPATCH:
        status = iree_hal_metal_batch_prepare_dispatch_operation(
            batch, operation, &sequence);
        break;
      case IREE_HAL_METAL_OPERATION_TYPE_TRANSFER:
        status = iree_hal_metal_batch_prepare_transfer_operation(
            batch, operation, &sequence);
        break;
      case IREE_HAL_METAL_OPERATION_TYPE_EXECUTE:
        status = iree_hal_metal_batch_prepare_execute_operation(
            batch, operation, &sequence);
        break;
      default:
        // Barriers only pass on semaphores.
        break;
    }
  }
  iree_host_size_t next_level = 0;
  if (iree_status_is_ok(status)) {
    status = iree_hal_metal_schedule_append(
        &batch->schedule, dependencies.start_level, sequence.head, &next_level);
  }
  if (iree_status_is_ok(status)) {
    iree_hal_metal_batch_append_signals(batch, signals, next_level, points);
    ++batch->operation_count;
  }
  // Also commits a batch left empty by a failure, which then just retires.
  iree_hal_metal_queue_maybe_commit(queue);
  return status;
}

//===----------------------------------------------------------------------===//
// Held operations
//===----------------------------------------------------------------------===//

// An operation waiting for semaphores or running on the host.
typedef struct iree_hal_metal_held_operation_t {
  // Wait for |waits|.
  iree_async_semaphore_wait_operation_t wait_operation;
  iree_hal_metal_queue_t* queue;
  // Owns this struct and everything |operation| points to.
  iree_arena_allocator_t arena;
  // Retains the buffers, executables and semaphores of the operation.
  iree_hal_resource_set_t* resource_set;
  iree_hal_metal_operation_t operation;
  // Semaphores in |arena|, retained.
  iree_hal_semaphore_list_t waits;
  iree_hal_semaphore_list_t signals;
} iree_hal_metal_held_operation_t;

static iree_status_t iree_hal_metal_arena_copy(iree_arena_allocator_t* arena,
                                               const void* source,
                                               iree_host_size_t length,
                                               const void** out_copy) {
  void* copy = NULL;
  if (length) {
    IREE_RETURN_IF_ERROR(iree_arena_allocate(arena, length, &copy));
    memcpy(copy, source, length);
  }
  *out_copy = copy;
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_held_operation_capture_dispatch(
    iree_hal_metal_held_operation_t* held) {
  iree_hal_metal_operation_t* operation = &held->operation;
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_operation_retain_dispatch(operation, held->resource_set));
  IREE_RETURN_IF_ERROR(iree_hal_metal_arena_copy(
      &held->arena, operation->dispatch.constants.data,
      operation->dispatch.constants.data_length,
      (const void**)&operation->dispatch.constants.data));
  return iree_hal_metal_arena_copy(
      &held->arena, operation->dispatch.bindings.values,
      operation->dispatch.bindings.count * sizeof(iree_hal_buffer_ref_t),
      (const void**)&operation->dispatch.bindings.values);
}

// Copies the descriptions and inline data of all transfers. Uploads and
// downloads keep borrowing host memory, as the caller agreed to.
static iree_status_t iree_hal_metal_held_operation_capture_transfer(
    iree_hal_metal_held_operation_t* held) {
  iree_arena_allocator_t* arena = &held->arena;
  iree_hal_metal_operation_t* operation = &held->operation;
  iree_hal_transfer_operation_t* values = NULL;
  IREE_RETURN_IF_ERROR(iree_hal_metal_arena_copy(
      arena, operation->transfer.values,
      operation->transfer.count * sizeof(*values), (const void**)&values));
  operation->transfer.values = values;
  for (iree_host_size_t i = 0; i < operation->transfer.count; ++i) {
    iree_hal_transfer_operation_t* value = &values[i];
    const iree_host_size_t length =
        (iree_host_size_t)iree_hal_transfer_operation_length(value);
    iree_hal_buffer_t* buffers[2] = {NULL, NULL};
    iree_hal_transfer_region_t* region = NULL;
    switch (value->type) {
      case IREE_HAL_TRANSFER_OPERATION_TYPE_FILL:
        buffers[0] = value->fill.target_buffer;
        IREE_RETURN_IF_ERROR(iree_hal_metal_arena_copy(
            arena, value->fill.region, sizeof(*value->fill.region),
            (const void**)&value->fill.region));
        IREE_RETURN_IF_ERROR(iree_hal_metal_arena_copy(
            arena, value->fill.pattern, value->fill.pattern_length,
            &value->fill.pattern));
        break;
      case IREE_HAL_TRANSFER_OPERATION_TYPE_UPDATE: {
        buffers[0] = value->update.target_buffer;
        IREE_RETURN_IF_ERROR(
            iree_hal_metal_arena_copy(arena, value->update.region,
                                      sizeof(*region), (const void**)&region));
        value->update.region = region;
        if (!length) {
          break;
        }
        // Keep only the useful bytes.
        uint8_t* data = NULL;
        IREE_RETURN_IF_ERROR(iree_arena_allocate(arena, length, (void**)&data));
        iree_hal_transfer_gather_host(
            (const uint8_t*)value->update.source_buffer +
                value->update.source_offset,
            region, 0, length, data);
        value->update.source_buffer = data;
        value->update.source_offset = 0;
        region->source_strides.row_stride = region->row_length;
        region->source_strides.slice_stride =
            region->row_length * region->row_count;
        break;
      }
      case IREE_HAL_TRANSFER_OPERATION_TYPE_COPY:
        buffers[0] = value->copy.source_buffer;
        buffers[1] = value->copy.target_buffer;
        IREE_RETURN_IF_ERROR(iree_hal_metal_arena_copy(
            arena, value->copy.region, sizeof(*region),
            (const void**)&value->copy.region));
        break;
      case IREE_HAL_TRANSFER_OPERATION_TYPE_UPLOAD:
        buffers[0] = value->upload.target_buffer;
        IREE_RETURN_IF_ERROR(iree_hal_metal_arena_copy(
            arena, value->upload.region, sizeof(*region),
            (const void**)&value->upload.region));
        break;
      case IREE_HAL_TRANSFER_OPERATION_TYPE_DOWNLOAD:
        buffers[0] = value->download.source_buffer;
        IREE_RETURN_IF_ERROR(iree_hal_metal_arena_copy(
            arena, value->download.region, sizeof(*region),
            (const void**)&value->download.region));
        break;
    }
    IREE_RETURN_IF_ERROR(
        iree_hal_resource_set_insert(held->resource_set, 2, buffers));
  }
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_held_operation_capture_execute(
    iree_hal_metal_held_operation_t* held) {
  iree_hal_metal_operation_t* operation = &held->operation;
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_operation_retain_execute(operation, held->resource_set));
  iree_hal_buffer_binding_table_t* table = &operation->execute.binding_table;
  return iree_hal_metal_arena_copy(&held->arena, table->bindings,
                                   table->count * sizeof(*table->bindings),
                                   (const void**)&table->bindings);
}

static iree_status_t iree_hal_metal_held_operation_capture_dealloca(
    iree_hal_metal_held_operation_t* held) {
  iree_hal_metal_operation_t* operation = &held->operation;
  const iree_host_size_t count = operation->dealloca.count;
  IREE_RETURN_IF_ERROR(iree_hal_resource_set_insert(
      held->resource_set, count, operation->dealloca.buffers));
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_arena_copy(&held->arena, operation->dealloca.buffers,
                                count * sizeof(iree_hal_buffer_t*),
                                (const void**)&operation->dealloca.buffers));
  return iree_arena_allocate_array(&held->arena, count,
                                   sizeof(*operation->dealloca.reservations),
                                   (void**)&operation->dealloca.reservations);
}

static iree_status_t iree_hal_metal_held_operation_capture(
    iree_hal_metal_held_operation_t* held) {
  switch (held->operation.type) {
    case IREE_HAL_METAL_OPERATION_TYPE_DISPATCH:
      return iree_hal_metal_held_operation_capture_dispatch(held);
    case IREE_HAL_METAL_OPERATION_TYPE_TRANSFER:
      return iree_hal_metal_held_operation_capture_transfer(held);
    case IREE_HAL_METAL_OPERATION_TYPE_EXECUTE:
      return iree_hal_metal_held_operation_capture_execute(held);
    case IREE_HAL_METAL_OPERATION_TYPE_HOST_CALL:
      return iree_hal_resource_set_insert(
          held->resource_set, 1, &held->operation.host_call.call.resource);
    case IREE_HAL_METAL_OPERATION_TYPE_DEALLOCA:
      return iree_hal_metal_held_operation_capture_dealloca(held);
    default:
      return iree_ok_status();
  }
}

// Releases |held| without touching its semaphores' state.
static void iree_hal_metal_held_operation_free(
    iree_hal_metal_held_operation_t* held) {
  iree_hal_metal_queue_t* queue = held->queue;
  iree_hal_semaphore_list_release(held->waits);
  iree_hal_semaphore_list_release(held->signals);
  iree_hal_resource_set_free(held->resource_set);
  iree_arena_allocator_t arena = held->arena;
  iree_arena_deinitialize(&arena);
  iree_slim_mutex_lock(&queue->mutex);
  --queue->held_count;
  iree_notification_post(&queue->idle_notification, IREE_ALL_WAITERS);
  iree_slim_mutex_unlock(&queue->mutex);
}

// Copies |operation| so that it can outlive the submitting call.
static iree_status_t iree_hal_metal_queue_hold_operation(
    iree_hal_metal_queue_t* queue, const iree_hal_metal_operation_t* operation,
    iree_hal_semaphore_list_t waits, iree_hal_semaphore_list_t signals,
    iree_hal_metal_held_operation_t** out_held) {
  *out_held = NULL;
  iree_arena_allocator_t arena;
  iree_arena_initialize(&queue->block_pool, &arena);
  iree_hal_metal_held_operation_t* held = NULL;
  iree_status_t status =
      iree_arena_allocate(&arena, sizeof(*held), (void**)&held);
  if (!iree_status_is_ok(status)) {
    iree_arena_deinitialize(&arena);
    return status;
  }
  memset(held, 0, sizeof(*held));
  held->queue = queue;
  held->arena = arena;
  held->operation = *operation;
  iree_slim_mutex_lock(&queue->mutex);
  ++queue->held_count;
  iree_slim_mutex_unlock(&queue->mutex);
  status =
      iree_hal_resource_set_allocate(&queue->block_pool, &held->resource_set);
  if (iree_status_is_ok(status)) {
    status = iree_hal_semaphore_list_clone(
        &waits, iree_arena_allocator(&held->arena), &held->waits);
  }
  if (iree_status_is_ok(status)) {
    status = iree_hal_semaphore_list_clone(
        &signals, iree_arena_allocator(&held->arena), &held->signals);
  }
  if (iree_status_is_ok(status)) {
    status = iree_hal_metal_held_operation_capture(held);
  }
  if (iree_status_is_ok(status)) {
    *out_held = held;
  } else {
    iree_hal_metal_held_operation_free(held);
  }
  return status;
}

// Completes |held| with |status| and frees it.
static void iree_hal_metal_held_operation_complete(
    iree_hal_metal_held_operation_t* held, iree_status_t status) {
  iree_hal_metal_operation_t* operation = &held->operation;
  if (operation->type == IREE_HAL_METAL_OPERATION_TYPE_ALLOCA) {
    iree_hal_metal_allocation_destroy(operation->alloca.allocation);
  } else if (operation->type == IREE_HAL_METAL_OPERATION_TYPE_DEALLOCA &&
             operation->dealloca.is_begun) {
    for (iree_host_size_t i = 0; i < operation->dealloca.count; ++i) {
      iree_hal_buffer_allocation_abort_dealloca(operation->dealloca.buffers[i]);
    }
  }
  // Callers may expect to own the only references once signaled.
  iree_hal_resource_set_free(held->resource_set);
  held->resource_set = NULL;
  if (iree_status_is_ok(status)) {
    status = iree_hal_semaphore_list_signal(held->signals, /*frontier=*/NULL);
  }
  if (!iree_status_is_ok(status)) {
    iree_hal_semaphore_list_fail(held->signals, status);
  }
  iree_hal_metal_held_operation_free(held);
}

static void iree_hal_metal_held_operation_run_transfer(void* user_data) {
  iree_hal_metal_held_operation_t* held = user_data;
  iree_hal_metal_held_operation_complete(
      held, iree_hal_metal_transfers_run_on_host(&held->operation));
}

// Reads the number of transfers of |batch| and starts iterating over them.
static iree_status_t iree_hal_metal_file_transfer_batch_begin(
    const iree_hal_file_transfer_batch_t* batch,
    iree_hal_file_transfer_iterator_t* out_iterator) {
  const iree_hal_file_transfer_list_t* transfers = &batch->transfers;
  if (transfers->type == IREE_HAL_FILE_TRANSFER_LIST_TYPE_HOST) {
    return iree_hal_file_transfer_iterator_initialize(
        batch, transfers->host.count, /*records=*/NULL, out_iterator);
  }
  iree_hal_metal_buffer_span_t span;
  IREE_RETURN_IF_ERROR(iree_hal_metal_buffer_resolve(
      transfers->indirect.count_buffer, transfers->indirect.count_offset,
      sizeof(uint64_t), &span));
  const uint64_t count = iree_unaligned_load_le_u64(span.host_pointer);
  // Checks |count| against the capacity of the record buffer.
  IREE_RETURN_IF_ERROR(iree_hal_file_transfer_iterator_initialize(
      batch, count, /*records=*/NULL, out_iterator));
  if (!count) {
    return iree_ok_status();
  }
  const iree_hal_buffer_binding_t records = transfers->indirect.records;
  IREE_RETURN_IF_ERROR(iree_hal_metal_buffer_resolve(
      records.buffer, records.offset,
      count * sizeof(iree_hal_file_transfer_record_t), &span));
  iree_hal_file_transfer_iterator_acquire(
      out_iterator, (const iree_hal_file_transfer_record_t*)span.host_pointer,
      (iree_host_size_t)count);
  return iree_ok_status();
}

// Runs all file transfers of |operation| on the calling thread. Files access
// buffer memory directly.
static iree_status_t iree_hal_metal_file_transfers_run(
    const iree_hal_metal_operation_t* operation) {
  const iree_hal_file_transfer_batch_t* batch = &operation->file_transfer.batch;
  iree_hal_file_transfer_iterator_t iterator;
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_file_transfer_batch_begin(batch, &iterator));
  while (true) {
    iree_hal_file_transfer_range_t range;
    IREE_RETURN_IF_ERROR(
        iree_hal_file_transfer_iterator_peek(&iterator, &range));
    if (!range.length) {
      return iree_ok_status();
    }
    const iree_hal_file_binding_t file =
        batch->files.bindings[range.file_binding];
    const iree_hal_buffer_binding_t buffer =
        batch->buffers.bindings[range.buffer_binding];
    iree_hal_metal_buffer_span_t span;
    IREE_RETURN_IF_ERROR(iree_hal_metal_buffer_resolve(
        buffer.buffer, buffer.offset + range.buffer_offset, range.length,
        &span));
    const uint64_t file_offset = file.offset + range.file_offset;
    const iree_byte_span_t bytes = iree_make_byte_span(
        span.host_pointer, (iree_host_size_t)span.byte_length);
    if (operation->file_transfer.file_access == IREE_HAL_MEMORY_ACCESS_READ) {
      IREE_RETURN_IF_ERROR(iree_hal_file_read(file.file, file_offset, bytes));
    } else {
      IREE_RETURN_IF_ERROR(iree_hal_file_write(
          file.file, file_offset, iree_const_cast_byte_span(bytes)));
    }
    iree_hal_file_transfer_iterator_advance(&iterator, range.length);
  }
}

static void iree_hal_metal_held_operation_run_file_transfer(void* user_data) {
  iree_hal_metal_held_operation_t* held = user_data;
  iree_hal_metal_held_operation_complete(
      held, iree_hal_metal_file_transfers_run(&held->operation));
}

static void iree_hal_metal_held_operation_run_host_call(void* user_data) {
  iree_hal_metal_held_operation_t* held = user_data;
  const iree_hal_metal_operation_t* operation = &held->operation;
  const iree_hal_host_call_t call = operation->host_call.call;
  iree_hal_host_call_context_t context = {.queue = operation->host_call.queue};
  if (iree_any_bit_set(operation->host_call.flags,
                       IREE_HAL_HOST_CALL_FLAG_NON_BLOCKING)) {
    iree_status_t status =
        iree_hal_semaphore_list_signal(held->signals, /*frontier=*/NULL);
    if (!iree_status_is_ok(status)) {
      iree_hal_semaphore_list_fail(held->signals, status);
    }
    // Nobody is waiting for the result.
    iree_status_free(
        call.fn(call.user_data, operation->host_call.args, &context));
    iree_hal_metal_held_operation_free(held);
    return;
  }
  context.signal_semaphore_list = held->signals;
  iree_status_t status =
      call.fn(call.user_data, operation->host_call.args, &context);
  if (iree_status_is_deferred(status)) {
    // The callee signals its own copy of the list.
    iree_status_free(status);
    iree_hal_metal_held_operation_free(held);
  } else {
    iree_hal_metal_held_operation_complete(held, status);
  }
}

static void iree_hal_metal_held_operation_run_dealloca(
    iree_hal_metal_held_operation_t* held) {
  iree_hal_metal_operation_t* operation = &held->operation;
  const iree_host_size_t count = operation->dealloca.count;
  for (iree_host_size_t i = 0; i < count; ++i) {
    iree_hal_buffer_t* buffer = operation->dealloca.buffers[i];
    iree_hal_pool_t* pool = NULL;
    iree_hal_buffer_allocation_take_dealloca_reservation(
        buffer, &pool, &operation->dealloca.reservations[i]);
    iree_hal_buffer_allocation_decommit(buffer);
  }
  operation->dealloca.is_begun = false;
  // The waits have resolved on the host, so nothing uses the memory anymore.
  iree_hal_pool_advise_asan_reservations(
      operation->dealloca.pool, count, operation->dealloca.reservations,
      IREE_HAL_ASAN_RANGE_ADVICE_FLAG_RELEASED);
  iree_hal_pool_release_reservations(operation->dealloca.pool, count,
                                     operation->dealloca.reservations,
                                     /*death_frontier=*/NULL);
  iree_hal_metal_held_operation_complete(held, iree_ok_status());
}

static void iree_hal_metal_held_operation_allocated(void* user_data,
                                                    iree_status_t status) {
  iree_hal_metal_held_operation_complete(user_data, status);
}

// Runs |held| after its waits have resolved. Takes ownership.
static void iree_hal_metal_held_operation_run(
    iree_hal_metal_held_operation_t* held) {
  switch (held->operation.type) {
    case IREE_HAL_METAL_OPERATION_TYPE_HOST_CALL:
      iree_hal_metal_native_run_on_worker(
          iree_hal_metal_held_operation_run_host_call, held);
      return;
    case IREE_HAL_METAL_OPERATION_TYPE_FILE_TRANSFER:
      iree_hal_metal_native_run_on_worker(
          iree_hal_metal_held_operation_run_file_transfer, held);
      return;
    case IREE_HAL_METAL_OPERATION_TYPE_ALLOCA:
      iree_hal_metal_allocation_start(held->operation.alloca.allocation,
                                      iree_hal_metal_held_operation_allocated,
                                      held);
      return;
    case IREE_HAL_METAL_OPERATION_TYPE_DEALLOCA:
      iree_hal_metal_held_operation_run_dealloca(held);
      return;
    default:
      break;
  }
  if (held->operation.is_host_operation) {
    iree_hal_metal_native_run_on_worker(
        iree_hal_metal_held_operation_run_transfer, held);
    return;
  }
  iree_hal_metal_queue_t* queue = held->queue;
  iree_slim_mutex_lock(&queue->mutex);
  iree_status_t status = iree_hal_metal_queue_schedule_operation(
      queue, &held->operation, (iree_hal_metal_dependencies_t){0},
      held->signals);
  iree_hal_metal_queue_retire_and_unlock(queue);
  if (iree_status_is_ok(status)) {
    iree_hal_metal_held_operation_free(held);
  } else {
    iree_hal_metal_held_operation_complete(held, status);
  }
}

static void iree_hal_metal_held_operation_waits_resolved(
    void* user_data, iree_async_operation_t* base_operation,
    iree_status_t status, iree_async_completion_flags_t flags) {
  iree_hal_metal_held_operation_t* held = user_data;
  if (iree_status_is_ok(status)) {
    iree_hal_metal_held_operation_run(held);
  } else {
    iree_hal_metal_held_operation_complete(held, status);
  }
}

// Runs |held| once its waits resolve. Takes ownership.
static void iree_hal_metal_held_operation_start(
    iree_hal_metal_held_operation_t* held) {
  if (iree_hal_semaphore_list_poll(held->waits)) {
    iree_hal_metal_held_operation_run(held);
    return;
  }
  iree_async_semaphore_wait_operation_t* wait = &held->wait_operation;
  iree_async_operation_initialize(
      &wait->base, IREE_ASYNC_OPERATION_TYPE_SEMAPHORE_WAIT,
      IREE_ASYNC_OPERATION_FLAG_NONE,
      iree_hal_metal_held_operation_waits_resolved, held);
  wait->semaphores = (iree_async_semaphore_t**)held->waits.semaphores;
  wait->values = held->waits.payload_values;
  wait->count = held->waits.count;
  wait->mode = IREE_ASYNC_WAIT_MODE_ALL;
  iree_status_t status =
      iree_async_proactor_submit_one(held->queue->proactor, &wait->base);
  if (!iree_status_is_ok(status)) {
    iree_hal_metal_held_operation_complete(held, status);
  }
}

//===----------------------------------------------------------------------===//
// Submission
//===----------------------------------------------------------------------===//

// Tries to run |operation| without holding it. Sets |out_accepted| to false if
// it has to be held.
static iree_status_t iree_hal_metal_queue_try_submit(
    iree_hal_metal_queue_t* queue, const iree_hal_metal_operation_t* operation,
    iree_hal_semaphore_list_t waits, iree_hal_semaphore_list_t signals,
    bool* out_accepted) {
  *out_accepted = false;
  if (operation->is_host_operation) {
    return iree_ok_status();
  }
  iree_slim_mutex_lock(&queue->mutex);
  const iree_hal_metal_dependencies_t dependencies =
      iree_hal_metal_queue_resolve_waits(queue, waits);
  iree_status_t status = iree_ok_status();
  if (!dependencies.on_host) {
    *out_accepted = true;
    status = iree_hal_metal_queue_schedule_operation(queue, operation,
                                                     dependencies, signals);
  }
  iree_hal_metal_queue_retire_and_unlock(queue);
  return status;
}

// Submits an operation other than an allocation. On failure |signals| are
// untouched.
static iree_status_t iree_hal_metal_queue_submit(
    iree_hal_metal_queue_t* queue, const iree_hal_metal_operation_t* operation,
    iree_hal_semaphore_list_t waits, iree_hal_semaphore_list_t signals) {
  bool is_accepted = false;
  IREE_RETURN_IF_ERROR(iree_hal_metal_queue_try_submit(queue, operation, waits,
                                                       signals, &is_accepted));
  if (is_accepted) {
    return iree_ok_status();
  }
  iree_hal_metal_held_operation_t* held = NULL;
  IREE_RETURN_IF_ERROR(iree_hal_metal_queue_hold_operation(
      queue, operation, waits, signals, &held));
  iree_hal_metal_held_operation_start(held);
  return iree_ok_status();
}

static iree_hal_metal_queue_t* iree_hal_metal_queue_cast(
    iree_hal_queue_t* base_queue) {
  return ((iree_hal_metal_queue_port_t*)base_queue)->queue;
}

static iree_status_t iree_hal_metal_queue_barrier(
    iree_hal_queue_t* base_queue, const iree_hal_semaphore_list_t waits,
    const iree_hal_semaphore_list_t signals,
    const iree_hal_queue_barriers_t* barriers,
    iree_hal_queue_barrier_flags_t flags) {
  // Memory is coherent once work is ordered by semaphores, so here and in other
  // operations |barriers| add nothing.
  const iree_hal_metal_operation_t operation = {
      .type = IREE_HAL_METAL_OPERATION_TYPE_BARRIER,
  };
  if (iree_hal_semaphore_list_poll(waits)) {
    return iree_hal_semaphore_list_signal(signals, /*frontier=*/NULL);
  }
  return iree_hal_metal_queue_submit(iree_hal_metal_queue_cast(base_queue),
                                     &operation, waits, signals);
}

static iree_status_t iree_hal_metal_queue_host_call(
    iree_hal_queue_t* base_queue, const iree_hal_semaphore_list_t waits,
    const iree_hal_semaphore_list_t signals, iree_hal_host_call_t call,
    const uint64_t args[4], iree_hal_host_call_flags_t flags) {
  iree_hal_metal_operation_t operation = {
      .type = IREE_HAL_METAL_OPERATION_TYPE_HOST_CALL,
      .is_host_operation = true,
      .host_call =
          {
              .queue = base_queue,
              .call = call,
              .args = {args[0], args[1], args[2], args[3]},
              .flags = flags,
          },
  };
  return iree_hal_metal_queue_submit(iree_hal_metal_queue_cast(base_queue),
                                     &operation, waits, signals);
}

static iree_status_t iree_hal_metal_queue_dispatch(
    iree_hal_queue_t* base_queue, const iree_hal_semaphore_list_t waits,
    const iree_hal_semaphore_list_t signals, iree_hal_executable_t* executable,
    iree_hal_executable_function_t function,
    const iree_hal_dispatch_config_t config, iree_const_byte_span_t constants,
    const iree_hal_buffer_ref_list_t bindings,
    const iree_hal_queue_barriers_t* barriers,
    iree_hal_dispatch_flags_t flags) {
  iree_hal_metal_operation_t operation = {
      .type = IREE_HAL_METAL_OPERATION_TYPE_DISPATCH,
  };
  IREE_RETURN_IF_ERROR(iree_hal_metal_dispatch_initialize(
      iree_hal_queue_family(base_queue), executable, function, &config,
      constants, bindings, flags, /*binding_capacity=*/0, &operation.dispatch));
  if (iree_hal_metal_dispatch_is_empty(&operation.dispatch)) {
    return iree_hal_metal_queue_barrier(base_queue, waits, signals, barriers,
                                        IREE_HAL_QUEUE_BARRIER_FLAG_NONE);
  }
  return iree_hal_metal_queue_submit(iree_hal_metal_queue_cast(base_queue),
                                     &operation, waits, signals);
}

static iree_status_t iree_hal_metal_queue_execute(
    iree_hal_queue_t* base_queue, const iree_hal_semaphore_list_t waits,
    const iree_hal_semaphore_list_t signals,
    iree_hal_command_buffer_t* command_buffer,
    iree_hal_buffer_binding_table_t binding_table,
    iree_hal_queue_execute_flags_t flags) {
  if (!iree_hal_metal_command_buffer_commands(command_buffer).count) {
    return iree_hal_metal_queue_barrier(base_queue, waits, signals,
                                        /*barriers=*/NULL,
                                        IREE_HAL_QUEUE_BARRIER_FLAG_NONE);
  }
  const iree_hal_metal_operation_t operation = {
      .type = IREE_HAL_METAL_OPERATION_TYPE_EXECUTE,
      .execute =
          {
              .command_buffer = command_buffer,
              .binding_table = binding_table,
              .flags = flags,
          },
  };
  return iree_hal_metal_queue_submit(iree_hal_metal_queue_cast(base_queue),
                                     &operation, waits, signals);
}

static iree_status_t iree_hal_metal_queue_transfer(
    iree_hal_queue_t* base_queue, const iree_hal_semaphore_list_t waits,
    const iree_hal_semaphore_list_t signals, iree_host_size_t operation_count,
    const iree_hal_transfer_operation_t* operations,
    const iree_hal_queue_barriers_t* barriers) {
  iree_hal_metal_operation_t operation = {
      .type = IREE_HAL_METAL_OPERATION_TYPE_TRANSFER,
      .transfer = {.count = operation_count, .values = operations},
  };
  uint64_t total_length = 0;
  uint64_t upload_length = 0;
  for (iree_host_size_t i = 0; i < operation_count; ++i) {
    const uint64_t length = iree_hal_transfer_operation_length(&operations[i]);
    // Saturate; only comparisons with small limits follow.
    total_length += iree_min(length, UINT64_MAX - total_length);
    if (operations[i].type == IREE_HAL_TRANSFER_OPERATION_TYPE_UPLOAD) {
      upload_length += iree_min(length, UINT64_MAX - upload_length);
    } else if (operations[i].type ==
                   IREE_HAL_TRANSFER_OPERATION_TYPE_DOWNLOAD &&
               length) {
      operation.is_host_operation = true;
    }
  }
  if (!total_length) {
    return iree_hal_metal_queue_barrier(base_queue, waits, signals, barriers,
                                        IREE_HAL_QUEUE_BARRIER_FLAG_NONE);
  }
  if (total_length <= IREE_HAL_METAL_MAX_INLINE_TRANSFER_LENGTH &&
      iree_hal_semaphore_list_poll(waits)) {
    IREE_RETURN_IF_ERROR(iree_hal_metal_transfers_run_on_host(&operation));
    return iree_hal_semaphore_list_signal(signals, /*frontier=*/NULL);
  }
  if (upload_length > IREE_HAL_METAL_MAX_STAGED_UPLOAD_LENGTH) {
    operation.is_host_operation = true;
  }
  return iree_hal_metal_queue_submit(iree_hal_metal_queue_cast(base_queue),
                                     &operation, waits, signals);
}

static iree_status_t iree_hal_metal_queue_alloca(
    iree_hal_queue_t* base_queue, const iree_hal_semaphore_list_t waits,
    const iree_hal_semaphore_list_t signals, iree_hal_pool_t* pool,
    iree_host_size_t request_count,
    const iree_hal_pool_reservation_request_t* requests,
    iree_hal_buffer_t** IREE_RESTRICT out_buffers) {
  iree_hal_metal_queue_t* queue = iree_hal_metal_queue_cast(base_queue);
  const iree_hal_metal_operation_t operation = {
      .type = IREE_HAL_METAL_OPERATION_TYPE_ALLOCA,
      .is_host_operation = true,
  };
  iree_hal_metal_held_operation_t* held = NULL;
  IREE_RETURN_IF_ERROR(iree_hal_metal_queue_hold_operation(
      queue, &operation, waits, signals, &held));
  iree_status_t status = iree_hal_metal_allocation_create(
      iree_hal_queue_family(base_queue), queue->frontier_tracker, pool,
      request_count, requests, queue->host_allocator, out_buffers,
      &held->operation.alloca.allocation);
  if (!iree_status_is_ok(status)) {
    iree_hal_metal_held_operation_free(held);
    return status;
  }
  iree_hal_metal_held_operation_start(held);
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_queue_dealloca(
    iree_hal_queue_t* base_queue, const iree_hal_semaphore_list_t waits,
    const iree_hal_semaphore_list_t signals, iree_host_size_t buffer_count,
    iree_hal_buffer_t* const* buffers) {
  const iree_hal_metal_operation_t operation = {
      .type = IREE_HAL_METAL_OPERATION_TYPE_DEALLOCA,
      .is_host_operation = true,
      .dealloca = {.count = buffer_count, .buffers = buffers},
  };
  iree_hal_metal_held_operation_t* held = NULL;
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_queue_hold_operation(iree_hal_metal_queue_cast(base_queue),
                                          &operation, waits, signals, &held));
  // Marks every buffer or none.
  iree_hal_pool_t* pool = NULL;
  iree_host_size_t begun_count = 0;
  iree_status_t status = iree_ok_status();
  while (begun_count < buffer_count && iree_status_is_ok(status)) {
    iree_hal_pool_t* buffer_pool = NULL;
    status = iree_hal_buffer_allocation_begin_dealloca(buffers[begun_count],
                                                       &buffer_pool);
    if (iree_status_is_ok(status)) {
      ++begun_count;
      if (pool && buffer_pool != pool) {
        status = iree_make_status(
            IREE_STATUS_INVALID_ARGUMENT,
            "buffers deallocated together must come from the same pool");
      }
      pool = buffer_pool;
    }
  }
  if (!iree_status_is_ok(status)) {
    while (begun_count > 0) {
      iree_hal_buffer_allocation_abort_dealloca(buffers[--begun_count]);
    }
    iree_hal_metal_held_operation_free(held);
    return status;
  }
  held->operation.dealloca.pool = pool;
  held->operation.dealloca.is_begun = true;
  iree_hal_metal_held_operation_start(held);
  return iree_ok_status();
}

// Copies the descriptions of file transfers into |held| and retains what they
// use.
static iree_status_t iree_hal_metal_held_operation_capture_file_transfer(
    iree_hal_metal_held_operation_t* held, iree_hal_queue_t* base_queue,
    iree_hal_file_binding_table_t files,
    iree_hal_buffer_binding_table_t buffers,
    const iree_hal_file_transfer_list_t* transfers) {
  iree_host_size_t storage_size = 0;
  IREE_RETURN_IF_ERROR(iree_hal_file_transfer_batch_storage_size(
      files, buffers, transfers, &storage_size));
  void* storage = NULL;
  IREE_RETURN_IF_ERROR(
      iree_arena_allocate(&held->arena, storage_size, &storage));
  IREE_RETURN_IF_ERROR(iree_hal_file_transfer_batch_capture(
      base_queue, held->operation.file_transfer.file_access, files, buffers,
      transfers, storage, &held->operation.file_transfer.batch));
  for (iree_host_size_t i = 0; i < files.count; ++i) {
    if (!iree_hal_file_supports_synchronous_io(files.bindings[i].file)) {
      return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                              "file %" PRIhsz " has no host I/O", i);
    }
  }
  IREE_RETURN_IF_ERROR(iree_hal_resource_set_insert_strided(
      held->resource_set, files.count, files.bindings,
      offsetof(iree_hal_file_binding_t, file), sizeof(*files.bindings)));
  if (transfers->type == IREE_HAL_FILE_TRANSFER_LIST_TYPE_INDIRECT) {
    iree_hal_buffer_t* metadata[2] = {transfers->indirect.records.buffer,
                                      transfers->indirect.count_buffer};
    IREE_RETURN_IF_ERROR(iree_hal_resource_set_insert(
        held->resource_set, IREE_ARRAYSIZE(metadata), metadata));
  }
  return iree_hal_resource_set_insert_strided(
      held->resource_set, buffers.count, buffers.bindings,
      offsetof(iree_hal_buffer_binding_t, buffer), sizeof(*buffers.bindings));
}

static iree_status_t iree_hal_metal_queue_transfer_files(
    iree_hal_queue_t* base_queue, iree_hal_memory_access_t file_access,
    iree_hal_semaphore_list_t waits, iree_hal_semaphore_list_t signals,
    iree_hal_file_binding_table_t files,
    iree_hal_buffer_binding_table_t buffers,
    const iree_hal_file_transfer_list_t* transfers) {
  const iree_hal_metal_operation_t operation = {
      .type = IREE_HAL_METAL_OPERATION_TYPE_FILE_TRANSFER,
      .is_host_operation = true,
      .file_transfer = {.file_access = file_access},
  };
  iree_hal_metal_held_operation_t* held = NULL;
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_queue_hold_operation(iree_hal_metal_queue_cast(base_queue),
                                          &operation, waits, signals, &held));
  iree_status_t status = iree_hal_metal_held_operation_capture_file_transfer(
      held, base_queue, files, buffers, transfers);
  if (!iree_status_is_ok(status)) {
    iree_hal_metal_held_operation_free(held);
    return status;
  }
  iree_hal_metal_held_operation_start(held);
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_queue_read(
    iree_hal_queue_t* base_queue, iree_hal_semaphore_list_t waits,
    iree_hal_semaphore_list_t signals, iree_hal_file_binding_table_t files,
    iree_hal_buffer_binding_table_t buffers,
    const iree_hal_file_transfer_list_t* transfers,
    const iree_hal_queue_barriers_t* barriers, iree_hal_read_flags_t flags) {
  return iree_hal_metal_queue_transfer_files(
      base_queue, IREE_HAL_MEMORY_ACCESS_READ, waits, signals, files, buffers,
      transfers);
}

static iree_status_t iree_hal_metal_queue_write(
    iree_hal_queue_t* base_queue, iree_hal_semaphore_list_t waits,
    iree_hal_semaphore_list_t signals, iree_hal_buffer_binding_table_t buffers,
    iree_hal_file_binding_table_t files,
    const iree_hal_file_transfer_list_t* transfers,
    const iree_hal_queue_barriers_t* barriers, iree_hal_write_flags_t flags) {
  return iree_hal_metal_queue_transfer_files(
      base_queue, IREE_HAL_MEMORY_ACCESS_WRITE, waits, signals, files, buffers,
      transfers);
}

// A flush may publish work early but need not. While enough batches are running
// the open one is left to grow, and their completion commits it.
static iree_status_t iree_hal_metal_queue_flush(iree_hal_queue_t* base_queue) {
  iree_hal_metal_queue_t* queue = iree_hal_metal_queue_cast(base_queue);
  iree_slim_mutex_lock(&queue->mutex);
  iree_hal_metal_queue_maybe_commit(queue);
  iree_hal_metal_queue_retire_and_unlock(queue);
  return iree_ok_status();
}

//===----------------------------------------------------------------------===//
// Unimplemented operations
//===----------------------------------------------------------------------===//

static iree_status_t iree_hal_metal_queue_unimplemented(const char* operation) {
  return iree_make_status(IREE_STATUS_UNIMPLEMENTED,
                          "Metal queues do not support %s", operation);
}

static iree_status_t iree_hal_metal_queue_query_dispatch_concurrency(
    iree_hal_queue_t* queue, iree_hal_executable_t* executable,
    iree_hal_executable_function_t function,
    iree_hal_queue_dispatch_concurrency_params_t params,
    iree_hal_queue_dispatch_concurrency_flags_t flags,
    iree_hal_queue_dispatch_concurrency_t* out_concurrency) {
  return iree_hal_metal_queue_unimplemented("dispatch concurrency queries");
}

static iree_status_t iree_hal_metal_queue_atomic_wait(
    iree_hal_queue_t* queue, const iree_hal_semaphore_list_t waits,
    const iree_hal_semaphore_list_t signals, iree_hal_buffer_t* target_buffer,
    iree_device_size_t target_offset, iree_hal_atomic_wait_params_t params,
    const iree_hal_queue_barriers_t* barriers) {
  return iree_hal_metal_queue_unimplemented("atomic waits");
}

static iree_status_t iree_hal_metal_queue_atomic_store(
    iree_hal_queue_t* queue, const iree_hal_semaphore_list_t waits,
    const iree_hal_semaphore_list_t signals, iree_hal_buffer_t* target_buffer,
    iree_device_size_t target_offset, iree_hal_atomic_store_params_t params,
    const iree_hal_queue_barriers_t* barriers) {
  return iree_hal_metal_queue_unimplemented("atomic stores");
}

static iree_status_t iree_hal_metal_queue_atomic_rmw(
    iree_hal_queue_t* queue, const iree_hal_semaphore_list_t waits,
    const iree_hal_semaphore_list_t signals, iree_hal_buffer_t* target_buffer,
    iree_device_size_t target_offset, iree_hal_atomic_rmw_params_t params,
    const iree_hal_queue_barriers_t* barriers) {
  return iree_hal_metal_queue_unimplemented("atomic read-modify-write");
}

static iree_status_t iree_hal_metal_queue_timestamp(
    iree_hal_queue_t* queue, const iree_hal_semaphore_list_t waits,
    const iree_hal_semaphore_list_t signals, iree_hal_buffer_t* target_buffer,
    iree_device_size_t target_offset, const iree_hal_queue_barriers_t* barriers,
    iree_hal_timestamp_flags_t flags) {
  return iree_hal_metal_queue_unimplemented("timestamps");
}

//===----------------------------------------------------------------------===//
// Lifetime
//===----------------------------------------------------------------------===//

static bool iree_hal_metal_queue_is_idle(void* user_data) {
  iree_hal_metal_queue_t* queue = user_data;
  iree_slim_mutex_lock(&queue->mutex);
  const bool is_idle = !queue->open_batch && !queue->committed_head &&
                       !queue->is_retiring && !queue->held_count;
  iree_slim_mutex_unlock(&queue->mutex);
  return is_idle;
}

void iree_hal_metal_queue_wait_idle(iree_hal_metal_queue_t* queue) {
  iree_notification_await(&queue->idle_notification,
                          iree_hal_metal_queue_is_idle, queue,
                          iree_infinite_timeout());
}

void iree_hal_metal_queue_set_frontier(iree_hal_metal_queue_t* queue,
                                       iree_async_frontier_tracker_t* tracker,
                                       iree_async_axis_t axis) {
  queue->frontier_tracker = tracker;
  queue->axis = axis;
}

// The device owns the storage, and the ports share everything else.
static void iree_hal_metal_queue_port_destroy(iree_hal_queue_t* base_queue) {}

void iree_hal_metal_queue_deinitialize(iree_hal_metal_queue_t* queue) {
  iree_hal_metal_queue_wait_idle(queue);
  for (iree_host_size_t i = 0; i < IREE_ARRAYSIZE(queue->ports); ++i) {
    iree_hal_queue_t* port = &queue->ports[i].base;
    iree_atomic_ref_count_abort_if_uses(&port->resource.ref_count);
    iree_hal_queue_release(port);
  }
  while (queue->free_head) {
    iree_hal_metal_batch_t* batch = queue->free_head;
    queue->free_head = batch->next;
    iree_hal_metal_batch_destroy(batch);
  }
  iree_status_free(queue->failure_status);
  iree_hal_metal_native_queue_destroy(queue->native_queue);
  iree_arena_block_pool_deinitialize(&queue->block_pool);
  iree_notification_deinitialize(&queue->idle_notification);
  iree_slim_mutex_deinitialize(&queue->mutex);
}

static const iree_hal_queue_vtable_t iree_hal_metal_queue_vtable = {
    .destroy = iree_hal_metal_queue_port_destroy,
    .barrier = iree_hal_metal_queue_barrier,
    .execute = iree_hal_metal_queue_execute,
    .host_call = iree_hal_metal_queue_host_call,
    .query_dispatch_concurrency =
        iree_hal_metal_queue_query_dispatch_concurrency,
    .dispatch = iree_hal_metal_queue_dispatch,
    .atomic_wait = iree_hal_metal_queue_atomic_wait,
    .atomic_store = iree_hal_metal_queue_atomic_store,
    .atomic_rmw = iree_hal_metal_queue_atomic_rmw,
    .timestamp = iree_hal_metal_queue_timestamp,
    .flush = iree_hal_metal_queue_flush,
    .alloca = iree_hal_metal_queue_alloca,
    .dealloca = iree_hal_metal_queue_dealloca,
    .transfer = iree_hal_metal_queue_transfer,
    .read = iree_hal_metal_queue_read,
    .write = iree_hal_metal_queue_write,
};

iree_status_t iree_hal_metal_queue_initialize(
    const iree_hal_queue_family_t* queue_family,
    iree_hal_metal_native_device_t* native_device,
    iree_async_proactor_t* proactor, iree_allocator_t host_allocator,
    iree_hal_metal_queue_t* out_queue) {
  memset(out_queue, 0, sizeof(*out_queue));
  IREE_RETURN_IF_ERROR(iree_hal_metal_native_queue_create(
      native_device, &out_queue->native_queue));
  iree_hal_queue_params_t params;
  iree_hal_queue_params_initialize(&params);
  for (iree_host_size_t i = 0; i < IREE_ARRAYSIZE(out_queue->ports); ++i) {
    iree_hal_queue_initialize(queue_family, &params,
                              &iree_hal_metal_queue_vtable,
                              &out_queue->ports[i].base);
    out_queue->ports[i].queue = out_queue;
  }
  out_queue->host_allocator = host_allocator;
  out_queue->proactor = proactor;
  out_queue->native_device = native_device;
  iree_arena_block_pool_initialize(/*total_block_size=*/16 * 1024,
                                   host_allocator, &out_queue->block_pool);
  iree_slim_mutex_initialize(&out_queue->mutex);
  iree_notification_initialize(&out_queue->idle_notification);
  return iree_ok_status();
}

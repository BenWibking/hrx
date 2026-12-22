// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/allocation.h"

#include "iree/base/internal/atomics.h"
#include "iree/hal/driver/metal/transient_buffer.h"
#include "iree/hal/pool_wait.h"

struct iree_hal_metal_allocation_t {
  // Allocator of this object.
  iree_allocator_t host_allocator;
  // Resolves reservations that are still in use elsewhere. Borrowed.
  iree_async_frontier_tracker_t* frontier_tracker;
  // Source of the memory. Borrowed.
  iree_hal_pool_t* pool;
  // Length of the arrays below, which follow this struct.
  iree_host_size_t count;
  // Requested sizes and alignments.
  iree_hal_pool_reservation_request_t* requests;
  // Retained buffers to commit memory to.
  iree_hal_buffer_t** buffers;
  // Memory backing each buffer, valid while |has_reservations|.
  iree_hal_pool_reservation_t* reservations;
  // When each reservation becomes usable.
  iree_hal_pool_acquire_info_t* acquire_infos;
  // Views of the reservations, only set while committing.
  iree_hal_buffer_t** backings;
  // Whether this owns |reservations|.
  bool has_reservations;
  // Observes the pool's capacity. Created when the pool first runs out.
  iree_hal_pool_wait_t* capacity_wait;
  // Whether |capacity_wait| is observing, so that a release is not missed.
  bool is_observing_capacity;
  // Acquisition completes when both the pool's callback and the call that
  // started it are done.
  iree_atomic_int32_t pending_acquire_count;
  // Owned result of the acquisition.
  iree_status_t acquire_status;
  iree_hal_pool_acquire_result_t acquire_result;
  // Everything the reservations wait for, allocated on demand.
  iree_async_frontier_t* wait_frontier;
  iree_async_frontier_waiter_t frontier_waiter;
  // Receives the result.
  iree_hal_metal_allocation_callback_t callback;
  void* user_data;
};

// Rejects what the pool can never provide.
static iree_status_t iree_hal_metal_allocation_validate_request(
    const iree_hal_pool_capabilities_t* capabilities, iree_host_size_t index,
    const iree_hal_pool_reservation_request_t* request) {
  if (capabilities->max_allocation_size != 0 &&
      request->allocation_size > capabilities->max_allocation_size) {
    return iree_make_status(IREE_STATUS_RESOURCE_EXHAUSTED,
                            "allocation request %" PRIhsz " needs %" PRIdsz
                            " bytes; the pool allows %" PRIdsz,
                            index, request->allocation_size,
                            capabilities->max_allocation_size);
  }
  if (request->min_alignment > capabilities->max_allocation_alignment) {
    return iree_make_status(
        IREE_STATUS_INVALID_ARGUMENT,
        "allocation request %" PRIhsz " needs alignment %" PRIdsz
        "; the pool allows %" PRIdsz,
        index, request->min_alignment, capabilities->max_allocation_alignment);
  }
  return iree_ok_status();
}

iree_status_t iree_hal_metal_allocation_create(
    const iree_hal_queue_family_t* queue_family,
    iree_async_frontier_tracker_t* frontier_tracker, iree_hal_pool_t* pool,
    iree_host_size_t request_count,
    const iree_hal_pool_reservation_request_t* requests,
    iree_allocator_t host_allocator, iree_hal_buffer_t** out_buffers,
    iree_hal_metal_allocation_t** out_allocation) {
  iree_hal_pool_capabilities_t capabilities;
  iree_hal_pool_query_capabilities(pool, &capabilities);

  iree_hal_metal_allocation_t* allocation = NULL;
  iree_host_size_t requests_offset = 0;
  iree_host_size_t buffers_offset = 0;
  iree_host_size_t reservations_offset = 0;
  iree_host_size_t acquire_infos_offset = 0;
  iree_host_size_t backings_offset = 0;
  iree_host_size_t total_size = 0;
  IREE_RETURN_IF_ERROR(IREE_STRUCT_LAYOUT(
      sizeof(*allocation), &total_size,
      IREE_STRUCT_FIELD(request_count, iree_hal_pool_reservation_request_t,
                        &requests_offset),
      IREE_STRUCT_FIELD(request_count, iree_hal_buffer_t*, &buffers_offset),
      IREE_STRUCT_FIELD(request_count, iree_hal_pool_reservation_t,
                        &reservations_offset),
      IREE_STRUCT_FIELD(request_count, iree_hal_pool_acquire_info_t,
                        &acquire_infos_offset),
      IREE_STRUCT_FIELD(request_count, iree_hal_buffer_t*, &backings_offset)));
  IREE_RETURN_IF_ERROR(
      iree_allocator_malloc(host_allocator, total_size, (void**)&allocation));
  memset(allocation, 0, total_size);
  uint8_t* storage = (uint8_t*)allocation;
  allocation->host_allocator = host_allocator;
  allocation->frontier_tracker = frontier_tracker;
  allocation->pool = pool;
  allocation->count = request_count;
  allocation->requests =
      (iree_hal_pool_reservation_request_t*)(storage + requests_offset);
  allocation->buffers = (iree_hal_buffer_t**)(storage + buffers_offset);
  allocation->reservations =
      (iree_hal_pool_reservation_t*)(storage + reservations_offset);
  allocation->acquire_infos =
      (iree_hal_pool_acquire_info_t*)(storage + acquire_infos_offset);
  allocation->backings = (iree_hal_buffer_t**)(storage + backings_offset);

  const iree_hal_memory_contract_t* contract = pool->memory_contract;
  const iree_hal_buffer_placement_t placement = {
      .device = iree_hal_queue_family_device(queue_family),
      .queue_family_affinity = capabilities.queue_family_affinity,
      .flags = IREE_HAL_BUFFER_PLACEMENT_FLAG_ASYNCHRONOUS,
  };
  iree_status_t status = iree_ok_status();
  for (iree_host_size_t i = 0; i < request_count && iree_status_is_ok(status);
       ++i) {
    allocation->requests[i] = requests[i];
    status = iree_hal_metal_allocation_validate_request(
        &capabilities, i, &allocation->requests[i]);
    if (iree_status_is_ok(status)) {
      status = iree_hal_metal_transient_buffer_create(
          placement, capabilities.memory_type,
          contract ? contract->allowed_access : capabilities.allowed_access,
          contract ? contract->allowed_usage : capabilities.supported_usage,
          requests[i].allocation_size, pool, host_allocator,
          &allocation->buffers[i]);
    }
  }
  if (!iree_status_is_ok(status)) {
    iree_hal_metal_allocation_destroy(allocation);
    return status;
  }
  for (iree_host_size_t i = 0; i < request_count; ++i) {
    iree_hal_buffer_retain(allocation->buffers[i]);
    out_buffers[i] = allocation->buffers[i];
  }
  *out_allocation = allocation;
  return iree_ok_status();
}

void iree_hal_metal_allocation_destroy(
    iree_hal_metal_allocation_t* allocation) {
  for (iree_host_size_t i = 0; i < allocation->count; ++i) {
    iree_hal_buffer_release(allocation->buffers[i]);
  }
  if (allocation->capacity_wait) {
    iree_hal_pool_wait_free(allocation->capacity_wait);
  }
  iree_allocator_free(allocation->host_allocator, allocation->wait_frontier);
  iree_allocator_free(allocation->host_allocator, allocation);
}

// Reports |status|. The allocation may be gone afterwards.
static void iree_hal_metal_allocation_complete(
    iree_hal_metal_allocation_t* allocation, iree_status_t status) {
  if (allocation->has_reservations) {
    // Nothing used the memory, so its earlier uses still decide when it is
    // free.
    for (iree_host_size_t i = 0; i < allocation->count; ++i) {
      iree_hal_pool_release_reservations(
          allocation->pool, 1, &allocation->reservations[i],
          allocation->acquire_infos[i].reuse_frontier);
    }
    allocation->has_reservations = false;
  }
  allocation->callback(allocation->user_data, status);
}

static void iree_hal_metal_allocation_commit(
    iree_hal_metal_allocation_t* allocation) {
  iree_status_t status = iree_hal_pool_materialize_reservations(
      allocation->pool, allocation->count, allocation->requests,
      allocation->reservations, IREE_HAL_POOL_MATERIALIZE_FLAG_NONE,
      allocation->backings);
  if (iree_status_is_ok(status)) {
    iree_hal_pool_advise_asan_reservations(
        allocation->pool, allocation->count, allocation->reservations,
        IREE_HAL_ASAN_RANGE_ADVICE_FLAG_ALLOCATED);
    for (iree_host_size_t i = 0; i < allocation->count; ++i) {
      iree_hal_metal_transient_buffer_commit(allocation->buffers[i],
                                             &allocation->reservations[i],
                                             allocation->backings[i]);
      iree_hal_buffer_release(allocation->backings[i]);
      allocation->backings[i] = NULL;
    }
    allocation->has_reservations = false;
  }
  iree_hal_metal_allocation_complete(allocation, status);
}

static void iree_hal_metal_allocation_frontier_reached(void* user_data,
                                                       iree_status_t status) {
  iree_hal_metal_allocation_t* allocation = user_data;
  if (iree_status_is_ok(status)) {
    iree_hal_metal_allocation_commit(allocation);
  } else {
    iree_hal_metal_allocation_complete(allocation, status);
  }
}

// Commits once every earlier use of the reserved memory is done.
static iree_status_t iree_hal_metal_allocation_wait_for_frontier(
    iree_hal_metal_allocation_t* allocation) {
  if (!allocation->frontier_tracker) {
    return iree_make_status(IREE_STATUS_FAILED_PRECONDITION,
                            "reused memory needs a device in a device group");
  }
  if (!allocation->wait_frontier) {
    iree_host_size_t frontier_size = 0;
    IREE_RETURN_IF_ERROR(iree_async_frontier_size(UINT8_MAX, &frontier_size));
    IREE_RETURN_IF_ERROR(
        iree_allocator_malloc(allocation->host_allocator, frontier_size,
                              (void**)&allocation->wait_frontier));
  }
  iree_async_frontier_initialize(allocation->wait_frontier, /*entry_count=*/0);
  for (iree_host_size_t i = 0; i < allocation->count; ++i) {
    const iree_hal_pool_acquire_info_t* info = &allocation->acquire_infos[i];
    if (info->result == IREE_HAL_POOL_ACQUIRE_OK_NEEDS_WAIT &&
        !iree_async_frontier_merge(allocation->wait_frontier, UINT8_MAX,
                                   info->reuse_frontier)) {
      return iree_make_status(IREE_STATUS_RESOURCE_EXHAUSTED,
                              "reused memory depends on more than %d timelines",
                              UINT8_MAX);
    }
  }
  // May run the callback, after which |allocation| may be gone.
  return iree_async_frontier_tracker_wait(
      allocation->frontier_tracker, allocation->wait_frontier,
      iree_hal_metal_allocation_frontier_reached, allocation,
      &allocation->frontier_waiter);
}

static void iree_hal_metal_allocation_acquire(
    iree_hal_metal_allocation_t* allocation);

static void iree_hal_metal_allocation_capacity_changed(void* user_data,
                                                       iree_status_t status) {
  iree_hal_metal_allocation_t* allocation = user_data;
  if (iree_status_is_ok(status)) {
    iree_hal_metal_allocation_acquire(allocation);
  } else {
    iree_hal_metal_allocation_complete(allocation, status);
  }
}

// Handles a pool without room. The first time it starts observing the pool and
// tries again, so that memory released in between is noticed.
static iree_status_t iree_hal_metal_allocation_wait_for_capacity(
    iree_hal_metal_allocation_t* allocation) {
  if (allocation->is_observing_capacity) {
    allocation->is_observing_capacity = false;
    iree_hal_pool_wait_commit(
        allocation->capacity_wait, iree_infinite_timeout(),
        (iree_hal_pool_wait_callback_t){
            .fn = iree_hal_metal_allocation_capacity_changed,
            .user_data = allocation,
        });
    return iree_ok_status();
  }
  if (!allocation->capacity_wait) {
    IREE_RETURN_IF_ERROR(iree_hal_pool_wait_allocate(
        allocation->pool, allocation->host_allocator,
        &allocation->capacity_wait));
  }
  iree_hal_pool_wait_prepare(allocation->capacity_wait);
  allocation->is_observing_capacity = true;
  iree_hal_metal_allocation_acquire(allocation);
  return iree_ok_status();
}

static void iree_hal_metal_allocation_acquired(
    iree_hal_metal_allocation_t* allocation) {
  iree_status_t status = allocation->acquire_status;
  allocation->acquire_status = iree_ok_status();
  const iree_hal_pool_acquire_result_t result = allocation->acquire_result;
  const bool is_exhausted = iree_status_is_ok(status) &&
                            (result == IREE_HAL_POOL_ACQUIRE_EXHAUSTED ||
                             result == IREE_HAL_POOL_ACQUIRE_OVER_BUDGET);
  if (allocation->is_observing_capacity && !is_exhausted) {
    iree_hal_pool_wait_abort(allocation->capacity_wait);
    allocation->is_observing_capacity = false;
  }
  if (iree_status_is_ok(status)) {
    if (is_exhausted) {
      status = iree_hal_metal_allocation_wait_for_capacity(allocation);
    } else {
      allocation->has_reservations = true;
      if (result != IREE_HAL_POOL_ACQUIRE_OK_NEEDS_WAIT) {
        iree_hal_metal_allocation_commit(allocation);
        return;
      }
      status = iree_hal_metal_allocation_wait_for_frontier(allocation);
    }
  }
  // On success another callback now owns the allocation.
  if (!iree_status_is_ok(status)) {
    iree_hal_metal_allocation_complete(allocation, status);
  }
}

static void iree_hal_metal_allocation_finish_acquire(
    iree_hal_metal_allocation_t* allocation) {
  if (iree_atomic_fetch_sub(&allocation->pending_acquire_count, 1,
                            iree_memory_order_acq_rel) == 1) {
    iree_hal_metal_allocation_acquired(allocation);
  }
}

static void iree_hal_metal_allocation_acquire_callback(
    void* user_data, iree_status_t status,
    iree_hal_pool_acquire_result_t result) {
  iree_hal_metal_allocation_t* allocation = user_data;
  allocation->acquire_status = status;
  allocation->acquire_result = result;
  iree_hal_metal_allocation_finish_acquire(allocation);
}

static void iree_hal_metal_allocation_acquire(
    iree_hal_metal_allocation_t* allocation) {
  iree_atomic_store(&allocation->pending_acquire_count, 2,
                    iree_memory_order_relaxed);
  iree_status_t status = iree_hal_pool_acquire_reservations(
      allocation->pool, allocation->count, allocation->requests,
      /*requester_frontier=*/NULL,
      (iree_hal_pool_acquire_callback_t){
          .fn = iree_hal_metal_allocation_acquire_callback,
          .user_data = allocation,
      },
      IREE_HAL_POOL_RESERVE_FLAG_ALLOW_WAIT_FRONTIER, allocation->reservations,
      allocation->acquire_infos);
  if (!iree_status_is_ok(status)) {
    // The pool does not call back when it rejects the request.
    iree_hal_metal_allocation_acquire_callback(allocation, status,
                                               IREE_HAL_POOL_ACQUIRE_NONE);
  }
  iree_hal_metal_allocation_finish_acquire(allocation);
}

void iree_hal_metal_allocation_start(
    iree_hal_metal_allocation_t* allocation,
    iree_hal_metal_allocation_callback_t callback, void* user_data) {
  allocation->callback = callback;
  allocation->user_data = user_data;
  iree_hal_metal_allocation_acquire(allocation);
}

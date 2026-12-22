// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Ordering, batching and failure propagation of the Metal queue.

#include <algorithm>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

#include "iree/base/api.h"
#include "iree/hal/api.h"
#include "iree/hal/cts/util/registry.h"
#include "iree/hal/cts/util/test_base.h"
#include "iree/io/file_handle.h"
#include "iree/testing/gtest.h"
#include "iree/testing/status_matchers.h"

namespace iree::hal::cts {
namespace {

using ::iree::testing::status::StatusIs;
using ::testing::Each;

// Matches queue_test.loom.
constexpr iree_device_size_t kElementCount = 1 << 20;
constexpr iree_device_size_t kByteLength = kElementCount * sizeof(uint32_t);

// One timepoint of one semaphore as a list.
struct Timepoint {
  iree_hal_semaphore_t* semaphore;
  uint64_t value;
  operator iree_hal_semaphore_list_t() {
    return iree_hal_semaphore_list_t{1, &semaphore, &value};
  }
};

// Value of an element that starts at 0 after |count| steps.
uint32_t ValueAfter(uint32_t count) {
  uint32_t value = 0;
  for (uint32_t i = 0; i < count; ++i) {
    value = value * 3 + 1;
  }
  return value;
}

class MetalQueueTest : public CtsTestBase<> {
 protected:
  // Submits one step of |executable| from |source| to |target|.
  iree_status_t Advance(iree_hal_executable_t* executable,
                        iree_hal_semaphore_list_t waits,
                        iree_hal_semaphore_list_t signals,
                        iree_hal_buffer_t* source, iree_hal_buffer_t* target) {
    const iree_hal_buffer_ref_t bindings[2] = {
        iree_hal_make_buffer_ref(source, 0, kByteLength),
        iree_hal_make_buffer_ref(target, 0, kByteLength),
    };
    return iree_hal_queue_dispatch(
        transfer_queue_, waits, signals, executable,
        iree_hal_executable_function_from_index(0),
        iree_hal_make_static_dispatch_config(kElementCount / 64, 1, 1),
        iree_const_byte_span_empty(),
        iree_hal_buffer_ref_list_t{IREE_ARRAYSIZE(bindings), bindings},
        /*barriers=*/nullptr, IREE_HAL_DISPATCH_FLAG_NONE);
  }

  static iree_status_t Wait(iree_hal_semaphore_t* semaphore, uint64_t value) {
    return iree_hal_semaphore_wait(semaphore, value, iree_infinite_timeout(),
                                   IREE_ASYNC_WAIT_FLAG_NONE);
  }
};

class MetalQueueDispatchTest : public MetalQueueTest {
 protected:
  void SetUp() override {
    MetalQueueTest::SetUp();
    if (HasFatalFailure() || IsSkipped()) {
      return;
    }
    LoadExecutableOrSkipUnsupported("queue_test.bin", executable_.out());
    for (auto& buffer : buffers_) {
      IREE_ASSERT_OK(CreateZeroedDeviceBuffer(kByteLength, buffer.out()));
    }
  }

  void TearDown() override {
    executable_.reset();
    for (auto& buffer : buffers_) {
      buffer.reset();
    }
    MetalQueueTest::TearDown();
  }

  // Submits step |i|, which waits for value i and signals i + 1.
  iree_status_t SubmitStep(iree_hal_semaphore_t* semaphore, uint32_t i) {
    return Advance(executable_, Timepoint{semaphore, i},
                   Timepoint{semaphore, i + 1}, buffers_[i % 2],
                   buffers_[(i + 1) % 2]);
  }

  void ExpectSteps(uint32_t count) {
    EXPECT_THAT(ReadBufferData<uint32_t>(buffers_[count % 2]),
                Each(ValueAfter(count)));
  }

  Ref<iree_hal_executable_t> executable_;
  // Steps alternate between these.
  Ref<iree_hal_buffer_t> buffers_[2];
};

TEST_P(MetalQueueDispatchTest, ChainRunsInOrder) {
  // More than one full batch.
  constexpr uint32_t kCount = 201;
  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  for (uint32_t i = 0; i < kCount; ++i) {
    IREE_ASSERT_OK(SubmitStep(semaphore, i));
  }
  IREE_ASSERT_OK(Wait(semaphore, kCount));
  ExpectSteps(kCount);
}

TEST_P(MetalQueueDispatchTest, ChainSubmittedInReverse) {
  constexpr uint32_t kCount = 40;
  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  for (uint32_t i = kCount; i > 0; --i) {
    IREE_ASSERT_OK(SubmitStep(semaphore, i - 1));
  }
  IREE_ASSERT_OK(Wait(semaphore, kCount));
  ExpectSteps(kCount);
}

TEST_P(MetalQueueDispatchTest, ChainWaitsForHost) {
  constexpr uint32_t kCount = 20;
  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  // Step 0 waits for value 0, so the host starts the chain at step 1.
  for (uint32_t i = 1; i <= kCount; ++i) {
    IREE_ASSERT_OK(SubmitStep(semaphore, i));
  }
  IREE_ASSERT_OK(iree_hal_queue_flush(transfer_queue_));
  uint64_t value = 0;
  IREE_ASSERT_OK(iree_hal_semaphore_query(semaphore, &value));
  EXPECT_EQ(value, 0u);
  // The held steps must see what the host writes before signaling.
  const std::vector<uint32_t> start(kElementCount, 1);
  IREE_ASSERT_OK(UploadBufferData(start.data(), buffers_[1], 0, kByteLength));
  IREE_ASSERT_OK(iree_hal_semaphore_signal(semaphore, 1, /*frontier=*/nullptr));
  IREE_ASSERT_OK(Wait(semaphore, kCount + 1));
  ExpectSteps(kCount + 1);
}

// Work that does not depend on running work still has its own order.
TEST_P(MetalQueueDispatchTest, IndependentChainsInterleave) {
  constexpr uint32_t kCount = 60;
  constexpr uint32_t kChainCount = 3;
  Ref<iree_hal_semaphore_t> semaphores[kChainCount];
  Ref<iree_hal_buffer_t> buffers[kChainCount][2];
  for (uint32_t c = 0; c < kChainCount; ++c) {
    *semaphores[c].out() = CreateSemaphore();
    for (auto& buffer : buffers[c]) {
      IREE_ASSERT_OK(CreateZeroedDeviceBuffer(kByteLength, buffer.out()));
    }
  }
  for (uint32_t i = 0; i < kCount; ++i) {
    for (uint32_t c = 0; c < kChainCount; ++c) {
      IREE_ASSERT_OK(Advance(executable_, Timepoint{semaphores[c], i},
                             Timepoint{semaphores[c], i + 1}, buffers[c][i % 2],
                             buffers[c][(i + 1) % 2]));
    }
  }
  for (uint32_t c = 0; c < kChainCount; ++c) {
    IREE_ASSERT_OK(Wait(semaphores[c], kCount));
    EXPECT_THAT(ReadBufferData<uint32_t>(buffers[c][kCount % 2]),
                Each(ValueAfter(kCount)));
  }
}

TEST_P(MetalQueueDispatchTest, ConcurrentSubmitters) {
  constexpr uint32_t kCount = 60;
  constexpr uint32_t kThreadCount = 4;
  Ref<iree_hal_semaphore_t> semaphores[kThreadCount];
  Ref<iree_hal_buffer_t> buffers[kThreadCount][2];
  for (uint32_t t = 0; t < kThreadCount; ++t) {
    *semaphores[t].out() = CreateSemaphore();
    for (auto& buffer : buffers[t]) {
      IREE_ASSERT_OK(CreateZeroedDeviceBuffer(kByteLength, buffer.out()));
    }
  }
  std::vector<std::thread> threads;
  for (uint32_t t = 0; t < kThreadCount; ++t) {
    threads.emplace_back([&, t] {
      for (uint32_t i = 0; i < kCount; ++i) {
        IREE_ASSERT_OK(Advance(executable_, Timepoint{semaphores[t], i},
                               Timepoint{semaphores[t], i + 1},
                               buffers[t][i % 2], buffers[t][(i + 1) % 2]));
        if (i % 16 == t) {
          IREE_ASSERT_OK(Wait(semaphores[t], i + 1));
        }
      }
      IREE_ASSERT_OK(Wait(semaphores[t], kCount));
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  for (uint32_t t = 0; t < kThreadCount; ++t) {
    EXPECT_THAT(ReadBufferData<uint32_t>(buffers[t][kCount % 2]),
                Each(ValueAfter(kCount)));
  }
}

// Work flushed while the GPU is busy completes without any further call that
// waits for it.
TEST_P(MetalQueueDispatchTest, FlushedWorkCompletesWhilePolling) {
  constexpr uint32_t kCount = 50;
  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  for (uint32_t i = 0; i < kCount; ++i) {
    IREE_ASSERT_OK(SubmitStep(semaphore, i));
    IREE_ASSERT_OK(iree_hal_queue_flush(transfer_queue_));
  }
  const iree_time_t deadline = iree_time_now() + 30 * 1000000000ll;
  uint64_t value = 0;
  while (value < kCount && iree_time_now() < deadline) {
    IREE_ASSERT_OK(iree_hal_semaphore_query(semaphore, &value));
    std::this_thread::yield();
  }
  ASSERT_EQ(value, kCount);
  ExpectSteps(kCount);
}

// Host calls see the queue they were submitted to.
TEST_P(MetalQueueDispatchTest, HostCallsReportTheirQueue) {
  constexpr uint32_t kQueueCount = 4;
  EXPECT_EQ(iree_hal_device_queue(device_, 0, kQueueCount), nullptr);
  iree_hal_queue_t* seen[kQueueCount] = {};
  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  const uint64_t args[4] = {0, 0, 0, 0};
  for (uint32_t i = 0; i < kQueueCount; ++i) {
    const iree_hal_host_call_t call = iree_hal_make_host_call(
        [](void* user_data, const uint64_t args[4],
           iree_hal_host_call_context_t* context) {
          *static_cast<iree_hal_queue_t**>(user_data) = context->queue;
          return iree_ok_status();
        },
        &seen[i]);
    IREE_ASSERT_OK(iree_hal_queue_host_call(
        iree_hal_device_queue(device_, 0, i), Timepoint{semaphore, i},
        Timepoint{semaphore, i + 1}, call, args, IREE_HAL_HOST_CALL_FLAG_NONE));
  }
  IREE_ASSERT_OK(Wait(semaphore, kQueueCount));
  for (uint32_t i = 0; i < kQueueCount; ++i) {
    EXPECT_EQ(seen[i], iree_hal_device_queue(device_, 0, i));
    EXPECT_NE(seen[i], seen[(i + 1) % kQueueCount]);
  }
}

// Alternates between the GPU, copies, host calls and barriers.
TEST_P(MetalQueueDispatchTest, ChainAcrossOperationTypes) {
  constexpr uint32_t kRounds = 12;
  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  uint64_t value = 0;
  uint32_t steps = 0;
  int call_count = 0;
  const iree_hal_host_call_t call = iree_hal_make_host_call(
      [](void* user_data, const uint64_t args[4],
         iree_hal_host_call_context_t* context) {
        // Unsynchronized on purpose: the chain orders the calls.
        *static_cast<int*>(user_data) += 1;
        return iree_ok_status();
      },
      &call_count);
  const uint64_t args[4] = {0, 0, 0, 0};
  for (uint32_t round = 0; round < kRounds; ++round) {
    IREE_ASSERT_OK(Advance(executable_, Timepoint{semaphore, value},
                           Timepoint{semaphore, value + 1}, buffers_[0],
                           buffers_[1]));
    ++value;
    ++steps;
    IREE_ASSERT_OK(iree_hal_queue_barrier(
        transfer_queue_, Timepoint{semaphore, value},
        Timepoint{semaphore, value + 1}, /*barriers=*/nullptr,
        IREE_HAL_QUEUE_BARRIER_FLAG_NONE));
    ++value;
    IREE_ASSERT_OK(iree_hal_queue_copy_linear(
        transfer_queue_, Timepoint{semaphore, value},
        Timepoint{semaphore, value + 1}, buffers_[1], 0, buffers_[0], 0,
        kByteLength, /*barriers=*/nullptr, IREE_HAL_COPY_FLAG_NONE));
    ++value;
    if (round % 4 == 3) {
      IREE_ASSERT_OK(
          iree_hal_queue_host_call(transfer_queue_, Timepoint{semaphore, value},
                                   Timepoint{semaphore, value + 1}, call, args,
                                   IREE_HAL_HOST_CALL_FLAG_NONE));
      ++value;
    }
  }
  IREE_ASSERT_OK(Wait(semaphore, value));
  EXPECT_EQ(call_count, 3);
  EXPECT_THAT(ReadBufferData<uint32_t>(buffers_[0]), Each(ValueAfter(steps)));
}

TEST_P(MetalQueueDispatchTest, FailedWaitFailsTheRestOfTheChain) {
  Ref<iree_hal_semaphore_t> gate;
  Ref<iree_hal_semaphore_t> semaphore;
  *gate.out() = CreateSemaphore();
  *semaphore.out() = CreateSemaphore();
  IREE_ASSERT_OK(Advance(executable_, Timepoint{gate, 1},
                         Timepoint{semaphore, 1}, buffers_[0], buffers_[1]));
  IREE_ASSERT_OK(Advance(executable_, Timepoint{semaphore, 1},
                         Timepoint{semaphore, 2}, buffers_[1], buffers_[0]));
  iree_hal_semaphore_fail(
      gate, iree_make_status(IREE_STATUS_DATA_LOSS, "test failure"));
  EXPECT_THAT(Status(Wait(semaphore, 2)), StatusIs(StatusCode::kDataLoss));
  // Nothing ran, and the queue is still usable.
  EXPECT_THAT(ReadBufferData<uint32_t>(buffers_[1]), Each(0u));
  Ref<iree_hal_semaphore_t> other;
  *other.out() = CreateSemaphore();
  IREE_ASSERT_OK(SubmitStep(other, 0));
  IREE_ASSERT_OK(Wait(other, 1));
  ExpectSteps(1);
}

TEST_P(MetalQueueDispatchTest, RejectedDispatchLeavesSemaphoresAlone) {
  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  const iree_hal_buffer_ref_t binding =
      iree_hal_make_buffer_ref(buffers_[0], 0, kByteLength);
  EXPECT_THAT(
      Status(iree_hal_queue_dispatch(
          transfer_queue_, iree_hal_semaphore_list_empty(),
          Timepoint{semaphore, 1}, executable_,
          iree_hal_executable_function_from_index(0),
          iree_hal_make_static_dispatch_config(1, 1, 1),
          iree_const_byte_span_empty(), iree_hal_buffer_ref_list_t{1, &binding},
          /*barriers=*/nullptr, IREE_HAL_DISPATCH_FLAG_NONE)),
      StatusIs(StatusCode::kInvalidArgument));
  IREE_ASSERT_OK(SubmitStep(semaphore, 0));
  IREE_ASSERT_OK(Wait(semaphore, 1));
  ExpectSteps(1);
}

CTS_REGISTER_EXECUTABLE_TEST_SUITE(MetalQueueDispatchTest);

class MetalCommandBufferTest : public MetalQueueDispatchTest {
 protected:
  // Records one step with the given references.
  iree_status_t RecordStep(
      iree_hal_command_buffer_t* command_buffer,
      const std::vector<iree_hal_buffer_ref_t>& bindings,
      iree_const_byte_span_t constants = iree_const_byte_span_empty(),
      iree_hal_dispatch_flags_t flags = IREE_HAL_DISPATCH_FLAG_NONE) {
    return iree_hal_command_buffer_dispatch(
        command_buffer, executable_, iree_hal_executable_function_from_index(0),
        iree_hal_make_static_dispatch_config(kElementCount / 64, 1, 1),
        constants, iree_hal_buffer_ref_list_t{bindings.size(), bindings.data()},
        flags);
  }

  // Orders all dispatches and transfers.
  static iree_status_t RecordBarrier(
      iree_hal_command_buffer_t* command_buffer) {
    const iree_hal_execution_stage_t stages =
        IREE_HAL_EXECUTION_STAGE_DISPATCH | IREE_HAL_EXECUTION_STAGE_TRANSFER |
        IREE_HAL_EXECUTION_STAGE_COMMAND_PROCESS;
    iree_hal_barrier_t barrier = {};
    barrier.source_stage_mask = stages;
    barrier.target_stage_mask = stages;
    return iree_hal_command_buffer_barrier(command_buffer, &barrier);
  }

  // Creates a command buffer that runs |count| steps between slots 0 and 1.
  iree_status_t CreateSteps(uint32_t count, iree_hal_command_buffer_t** out) {
    IREE_RETURN_IF_ERROR(CreateCommandBuffer(
        IREE_HAL_COMMAND_BUFFER_MODE_DEFAULT,
        IREE_HAL_COMMAND_CATEGORY_DISPATCH, /*binding_capacity=*/2, out));
    IREE_RETURN_IF_ERROR(iree_hal_command_buffer_begin(*out));
    for (uint32_t i = 0; i < count; ++i) {
      IREE_RETURN_IF_ERROR(RecordStep(
          *out,
          {iree_hal_make_indirect_buffer_ref(i % 2, 0, kByteLength),
           iree_hal_make_indirect_buffer_ref((i + 1) % 2, 0, kByteLength)}));
      IREE_RETURN_IF_ERROR(RecordBarrier(*out));
    }
    return iree_hal_command_buffer_end(*out);
  }

  // Executes |command_buffer| with |first| and |second| in slots 0 and 1. The
  // table does not outlive the call.
  iree_status_t Execute(iree_hal_semaphore_list_t waits,
                        iree_hal_semaphore_list_t signals,
                        iree_hal_command_buffer_t* command_buffer,
                        iree_hal_buffer_t* first, iree_hal_buffer_t* second) {
    iree_hal_buffer_binding_t bindings[2] = {
        {first, 0, IREE_HAL_WHOLE_BUFFER},
        {second, 0, IREE_HAL_WHOLE_BUFFER},
    };
    iree_status_t status = iree_hal_queue_execute(
        transfer_queue_, waits, signals, command_buffer,
        iree_hal_buffer_binding_table_t{IREE_ARRAYSIZE(bindings), bindings},
        IREE_HAL_QUEUE_EXECUTE_FLAG_NONE);
    memset(bindings, 0xCD, sizeof(bindings));
    return status;
  }

  // Returns the address kernels use for the start of |buffer|.
  static uint64_t DeviceAddress(iree_hal_buffer_t* buffer) {
    // The driver's native bindings are the host and the device address.
    iree_hal_buffer_native_binding_slot_t slot = {};
    slot.index = 1;
    slot.type = IREE_HAL_BUFFER_INTERFACE_DEVICE_ADDRESS;
    return iree_hal_buffer_native_binding(buffer, slot).device_address;
  }
};

TEST_P(MetalCommandBufferTest, BarriersOrderCommands) {
  constexpr uint32_t kCount = 101;
  Ref<iree_hal_command_buffer_t> command_buffer;
  IREE_ASSERT_OK(CreateSteps(kCount, command_buffer.out()));
  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  IREE_ASSERT_OK(Execute(iree_hal_semaphore_list_empty(),
                         Timepoint{semaphore, 1}, command_buffer, buffers_[0],
                         buffers_[1]));
  IREE_ASSERT_OK(Wait(semaphore, 1));
  ExpectSteps(kCount);
}

// Runs one command buffer many times, alternating with plain dispatches and
// swapping its buffers each time.
TEST_P(MetalCommandBufferTest, ReuseInChain) {
  constexpr uint32_t kExecuteCount = 40;
  Ref<iree_hal_command_buffer_t> command_buffer;
  IREE_ASSERT_OK(CreateSteps(3, command_buffer.out()));
  for (bool is_held : {false, true}) {
    for (auto& buffer : buffers_) {
      buffer.reset();
      IREE_ASSERT_OK(CreateZeroedDeviceBuffer(kByteLength, buffer.out()));
    }
    Ref<iree_hal_semaphore_t> semaphore;
    *semaphore.out() = CreateSemaphore();
    uint64_t value = is_held ? 1 : 0;
    uint32_t steps = 0;
    for (uint32_t i = 0; i < kExecuteCount; ++i) {
      IREE_ASSERT_OK(Execute(Timepoint{semaphore, value},
                             Timepoint{semaphore, value + 1}, command_buffer,
                             buffers_[steps % 2], buffers_[(steps + 1) % 2]));
      ++value;
      steps += 3;
      if (i % 3 == 0) {
        IREE_ASSERT_OK(Advance(executable_, Timepoint{semaphore, value},
                               Timepoint{semaphore, value + 1},
                               buffers_[steps % 2], buffers_[(steps + 1) % 2]));
        ++value;
        ++steps;
      }
    }
    if (is_held) {
      IREE_ASSERT_OK(
          iree_hal_semaphore_signal(semaphore, 1, /*frontier=*/nullptr));
    }
    IREE_ASSERT_OK(Wait(semaphore, value));
    ExpectSteps(steps);
  }
}

// Runs random operations on shared buffers from several in-order streams, each
// operation on any of the queues. Each
// waits for its stream and for the operations it conflicts with, so the result
// matches running them in submission order, while the rest may overlap.
TEST_P(MetalCommandBufferTest, RandomGraphsMatchHost) {
  constexpr uint32_t kGraphCount = 4;
  constexpr uint32_t kOperationCount = 250;
  constexpr uint32_t kStreamCount = 4;
  constexpr uint32_t kBufferCount = 8;
  constexpr uint32_t kMaxStepCount = 3;
  // By number of steps.
  Ref<iree_hal_command_buffer_t> command_buffers[kMaxStepCount + 1];
  for (uint32_t i = 1; i <= kMaxStepCount; ++i) {
    IREE_ASSERT_OK(CreateSteps(i, command_buffers[i].out()));
  }
  for (uint32_t seed = 0; seed < kGraphCount; ++seed) {
    SCOPED_TRACE(seed);
    std::mt19937 random(seed);
    Ref<iree_hal_semaphore_t> semaphores[kStreamCount];
    uint64_t values[kStreamCount] = {};
    for (auto& semaphore : semaphores) {
      *semaphore.out() = CreateSemaphore();
    }
    struct {
      Ref<iree_hal_buffer_t> buffer;
      uint32_t expected = 0;
      // Last writes and later reads by stream, or 0.
      uint64_t writes[kStreamCount] = {};
      uint64_t reads[kStreamCount] = {};
    } buffers[kBufferCount];
    for (auto& buffer : buffers) {
      IREE_ASSERT_OK(
          CreateZeroedDeviceBuffer(kByteLength, buffer.buffer.out()));
    }
    for (uint32_t i = 0; i < kOperationCount; ++i) {
      const uint32_t stream = random() % kStreamCount;
      // Streams are tied to semaphores, not queues.
      transfer_queue_ = iree_hal_device_queue(device_, /*family_ordinal=*/0,
                                              /*queue_ordinal=*/random() % 4);
      ASSERT_NE(transfer_queue_, nullptr);
      const uint32_t type = random() % 8;
      auto& source = buffers[random() % kBufferCount];
      auto* target_pointer = &source;
      while (target_pointer == &source) {
        target_pointer = &buffers[random() % kBufferCount];
      }
      auto& target = *target_pointer;
      const uint32_t step_count = 1 + random() % kMaxStepCount;
      const bool is_fill = type == 0;
      const bool is_barrier = type == 1;
      // Steps use both buffers alternately.
      const bool writes_source = type >= 5 && step_count > 1;

      uint64_t wait_values[kStreamCount] = {};
      wait_values[stream] = values[stream];
      const uint64_t value = ++values[stream];
      for (uint32_t j = 0; j < kStreamCount && !is_barrier; ++j) {
        wait_values[j] =
            std::max({wait_values[j], target.writes[j], target.reads[j]});
        if (!is_fill) {
          wait_values[j] = std::max(wait_values[j], source.writes[j]);
        }
        if (writes_source) {
          wait_values[j] = std::max(wait_values[j], source.reads[j]);
        }
      }
      // Barriers join a second stream.
      if (is_barrier) {
        const uint32_t other = random() % kStreamCount;
        wait_values[other] =
            std::max(wait_values[other], values[other] - (other == stream));
      }
      iree_hal_semaphore_t* wait_semaphores[kStreamCount];
      iree_host_size_t wait_count = 0;
      for (uint32_t j = 0; j < kStreamCount; ++j) {
        if (wait_values[j]) {
          wait_semaphores[wait_count] = semaphores[j];
          wait_values[wait_count++] = wait_values[j];
        }
      }
      const iree_hal_semaphore_list_t waits = {wait_count, wait_semaphores,
                                               wait_values};
      Timepoint signal = {semaphores[stream], value};
      if (is_barrier) {
        IREE_ASSERT_OK(iree_hal_queue_barrier(
            transfer_queue_, waits, signal, /*barriers=*/nullptr,
            IREE_HAL_QUEUE_BARRIER_FLAG_NONE));
        continue;
      }
      if (is_fill) {
        IREE_ASSERT_OK(iree_hal_queue_fill_linear(
            transfer_queue_, waits, signal, target.buffer, 0, kByteLength, &i,
            sizeof(i), /*barriers=*/nullptr, IREE_HAL_FILL_FLAG_NONE));
        target.expected = i;
      } else if (type < 3) {
        IREE_ASSERT_OK(iree_hal_queue_copy_linear(
            transfer_queue_, waits, signal, source.buffer, 0, target.buffer, 0,
            kByteLength, /*barriers=*/nullptr, IREE_HAL_COPY_FLAG_NONE));
        target.expected = source.expected;
      } else if (type < 5) {
        IREE_ASSERT_OK(
            Advance(executable_, waits, signal, source.buffer, target.buffer));
        target.expected = source.expected * 3 + 1;
      } else {
        IREE_ASSERT_OK(Execute(waits, signal, command_buffers[step_count],
                               source.buffer, target.buffer));
        uint32_t* expected[2] = {&source.expected, &target.expected};
        for (uint32_t j = 0; j < step_count; ++j) {
          *expected[(j + 1) % 2] = *expected[j % 2] * 3 + 1;
        }
      }
      target.writes[stream] = value;
      if (writes_source) {
        source.writes[stream] = value;
      } else if (!is_fill) {
        source.reads[stream] = value;
      }
    }
    for (uint32_t j = 0; j < kStreamCount; ++j) {
      IREE_ASSERT_OK(Wait(semaphores[j], values[j]));
    }
    for (auto& buffer : buffers) {
      EXPECT_THAT(ReadBufferData<uint32_t>(buffer.buffer),
                  Each(buffer.expected));
    }
  }
}

// A barrier in the open batch passes on a committed batch even if the operation
// waiting for the barrier is the first that no longer fits in the open batch.
TEST_P(MetalCommandBufferTest, BarrierOrdersAcrossBatches) {
  constexpr uint32_t kCount = 301;
  // With the barrier, as many operations as fit in a batch.
  constexpr uint32_t kFillCount = 1023;
  Ref<iree_hal_command_buffer_t> command_buffer;
  IREE_ASSERT_OK(CreateSteps(kCount, command_buffer.out()));
  Ref<iree_hal_buffer_t> scratch;
  IREE_ASSERT_OK(
      CreateZeroedDeviceBuffer(kFillCount * sizeof(uint32_t), scratch.out()));
  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  Ref<iree_hal_semaphore_t> fill_semaphore;
  *fill_semaphore.out() = CreateSemaphore();
  IREE_ASSERT_OK(Execute(iree_hal_semaphore_list_empty(),
                         Timepoint{semaphore, 1}, command_buffer, buffers_[0],
                         buffers_[1]));
  IREE_ASSERT_OK(iree_hal_queue_barrier(
      transfer_queue_, Timepoint{semaphore, 1}, Timepoint{semaphore, 2},
      /*barriers=*/nullptr, IREE_HAL_QUEUE_BARRIER_FLAG_NONE));
  for (uint32_t i = 0; i < kFillCount; ++i) {
    IREE_ASSERT_OK(iree_hal_queue_fill_linear(
        transfer_queue_, iree_hal_semaphore_list_empty(),
        Timepoint{fill_semaphore, i + 1}, scratch, i * sizeof(i), sizeof(i), &i,
        sizeof(i), /*barriers=*/nullptr, IREE_HAL_FILL_FLAG_NONE));
  }
  IREE_ASSERT_OK(Advance(executable_, Timepoint{semaphore, 2},
                         Timepoint{semaphore, 3}, buffers_[kCount % 2],
                         buffers_[(kCount + 1) % 2]));
  IREE_ASSERT_OK(Wait(semaphore, 3));
  IREE_ASSERT_OK(Wait(fill_semaphore, kFillCount));
  ExpectSteps(kCount + 1);
  const std::vector<uint32_t> filled = ReadBufferData<uint32_t>(scratch);
  for (uint32_t i = 0; i < kFillCount; ++i) {
    ASSERT_EQ(filled[i], i);
  }
}

// The second command cannot run, so neither may.
TEST_P(MetalCommandBufferTest, RejectedExecuteRunsNothing) {
  Ref<iree_hal_buffer_t> short_buffer;
  IREE_ASSERT_OK(CreateZeroedDeviceBuffer(64, short_buffer.out()));
  Ref<iree_hal_command_buffer_t> command_buffer;
  IREE_ASSERT_OK(CreateCommandBuffer(
      IREE_HAL_COMMAND_BUFFER_MODE_UNVALIDATED,
      IREE_HAL_COMMAND_CATEGORY_ANY & ~IREE_HAL_COMMAND_CATEGORY_ATOMIC,
      /*binding_capacity=*/2, command_buffer.out()));
  IREE_ASSERT_OK(iree_hal_command_buffer_begin(command_buffer));
  IREE_ASSERT_OK(RecordStep(
      command_buffer, {iree_hal_make_buffer_ref(buffers_[0], 0, kByteLength),
                       iree_hal_make_buffer_ref(buffers_[1], 0, kByteLength)}));
  IREE_ASSERT_OK(RecordBarrier(command_buffer));
  IREE_ASSERT_OK(iree_hal_command_buffer_copy_buffer_linear(
      command_buffer, iree_hal_make_indirect_buffer_ref(0, 0, 4096),
      iree_hal_make_indirect_buffer_ref(1, 0, 4096), IREE_HAL_COPY_FLAG_NONE));
  IREE_ASSERT_OK(iree_hal_command_buffer_end(command_buffer));

  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  EXPECT_THAT(
      Status(Execute(iree_hal_semaphore_list_empty(), Timepoint{semaphore, 1},
                     command_buffer, short_buffer, buffers_[0])),
      StatusIs(StatusCode::kOutOfRange));
  // A held execute reports the same through its semaphore.
  IREE_ASSERT_OK(Execute(Timepoint{semaphore, 1}, Timepoint{semaphore, 2},
                         command_buffer, short_buffer, buffers_[0]));
  IREE_ASSERT_OK(iree_hal_semaphore_signal(semaphore, 1, /*frontier=*/nullptr));
  EXPECT_THAT(Status(Wait(semaphore, 2)), StatusIs(StatusCode::kOutOfRange));
  EXPECT_THAT(ReadBufferData<uint32_t>(buffers_[1]), Each(0u));
}

// Passes the kernel's two buffer addresses in each supported way.
TEST_P(MetalCommandBufferTest, CustomArguments) {
  const uint64_t block[2] = {DeviceAddress(buffers_[0]),
                             DeviceAddress(buffers_[1])};
  const iree_const_byte_span_t constants =
      iree_make_const_byte_span(block, sizeof(block));
  Ref<iree_hal_buffer_t> zero_buffer;
  Ref<iree_hal_buffer_t> block_buffer;
  IREE_ASSERT_OK(CreateZeroedDeviceBuffer(kByteLength, zero_buffer.out()));
  IREE_ASSERT_OK(CreateZeroedDeviceBuffer(256, block_buffer.out()));
  IREE_ASSERT_OK(
      UploadBufferData(block, block_buffer, /*offset=*/64, sizeof(block)));
  for (const iree_hal_dispatch_flags_t flags : {
           IREE_HAL_DISPATCH_FLAG_CUSTOM_DIRECT_ARGUMENTS,
           IREE_HAL_DISPATCH_FLAG_STATIC_INDIRECT_ARGUMENTS,
           IREE_HAL_DISPATCH_FLAG_DYNAMIC_INDIRECT_ARGUMENTS,
       }) {
    const bool is_direct =
        flags == IREE_HAL_DISPATCH_FLAG_CUSTOM_DIRECT_ARGUMENTS;
    for (const bool is_recorded : {false, true}) {
      SCOPED_TRACE(::testing::Message() << flags << " " << is_recorded);
      const uint32_t clear = 0;
      Ref<iree_hal_semaphore_t> semaphore;
      *semaphore.out() = CreateSemaphore();
      IREE_ASSERT_OK(iree_hal_queue_fill_linear(
          transfer_queue_, iree_hal_semaphore_list_empty(),
          Timepoint{semaphore, 1}, buffers_[1], 0, kByteLength, &clear,
          sizeof(clear), /*barriers=*/nullptr, IREE_HAL_FILL_FLAG_NONE));
      if (is_recorded) {
        Ref<iree_hal_command_buffer_t> command_buffer;
        IREE_ASSERT_OK(CreateCommandBuffer(IREE_HAL_COMMAND_BUFFER_MODE_DEFAULT,
                                           IREE_HAL_COMMAND_CATEGORY_DISPATCH,
                                           /*binding_capacity=*/2,
                                           command_buffer.out()));
        IREE_ASSERT_OK(iree_hal_command_buffer_begin(command_buffer));
        IREE_ASSERT_OK(is_direct
                           ? RecordStep(command_buffer, {}, constants, flags)
                           : RecordStep(command_buffer,
                                        {iree_hal_make_indirect_buffer_ref(
                                            1, 64, sizeof(block))},
                                        iree_const_byte_span_empty(), flags));
        IREE_ASSERT_OK(iree_hal_command_buffer_end(command_buffer));
        IREE_ASSERT_OK(Execute(Timepoint{semaphore, 1}, Timepoint{semaphore, 2},
                               command_buffer, zero_buffer, block_buffer));
      } else {
        const iree_hal_buffer_ref_t binding =
            iree_hal_make_buffer_ref(block_buffer, 64, sizeof(block));
        IREE_ASSERT_OK(iree_hal_queue_dispatch(
            transfer_queue_, Timepoint{semaphore, 1}, Timepoint{semaphore, 2},
            executable_, iree_hal_executable_function_from_index(0),
            iree_hal_make_static_dispatch_config(kElementCount / 64, 1, 1),
            is_direct ? constants : iree_const_byte_span_empty(),
            iree_hal_buffer_ref_list_t{is_direct ? 0u : 1u, &binding},
            /*barriers=*/nullptr, flags));
      }
      IREE_ASSERT_OK(Wait(semaphore, 2));
      ExpectSteps(1);
    }
  }
}

// Commands may write the arguments of later dispatches.
TEST_P(MetalCommandBufferTest, DynamicArgumentsAreReadLate) {
  constexpr uint32_t kCount = 5;
  Ref<iree_hal_buffer_t> block_buffer;
  IREE_ASSERT_OK(CreateZeroedDeviceBuffer(256, block_buffer.out()));
  Ref<iree_hal_command_buffer_t> command_buffer;
  IREE_ASSERT_OK(CreateCommandBuffer(
      IREE_HAL_COMMAND_BUFFER_MODE_DEFAULT,
      IREE_HAL_COMMAND_CATEGORY_TRANSFER | IREE_HAL_COMMAND_CATEGORY_DISPATCH,
      /*binding_capacity=*/0, command_buffer.out()));
  IREE_ASSERT_OK(iree_hal_command_buffer_begin(command_buffer));
  for (uint32_t i = 0; i < kCount; ++i) {
    const uint64_t block[2] = {DeviceAddress(buffers_[i % 2]),
                               DeviceAddress(buffers_[(i + 1) % 2])};
    const iree_hal_buffer_ref_t ref =
        iree_hal_make_buffer_ref(block_buffer, 0, sizeof(block));
    IREE_ASSERT_OK(iree_hal_command_buffer_update_buffer_linear(
        command_buffer, block, 0, ref, IREE_HAL_UPDATE_FLAG_NONE));
    IREE_ASSERT_OK(RecordBarrier(command_buffer));
    IREE_ASSERT_OK(
        RecordStep(command_buffer, {ref}, iree_const_byte_span_empty(),
                   IREE_HAL_DISPATCH_FLAG_DYNAMIC_INDIRECT_ARGUMENTS));
    IREE_ASSERT_OK(RecordBarrier(command_buffer));
  }
  IREE_ASSERT_OK(iree_hal_command_buffer_end(command_buffer));
  IREE_ASSERT_OK(SubmitCommandBufferAndWait(command_buffer));
  ExpectSteps(kCount);
}

TEST_P(MetalCommandBufferTest, RejectsBadArgumentBlocks) {
  Ref<iree_hal_buffer_t> block_buffer;
  IREE_ASSERT_OK(CreateZeroedDeviceBuffer(256, block_buffer.out()));
  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  auto dispatch = [&](iree_device_size_t offset, iree_device_size_t length) {
    const iree_hal_buffer_ref_t binding =
        iree_hal_make_buffer_ref(block_buffer, offset, length);
    return Status(iree_hal_queue_dispatch(
        transfer_queue_, iree_hal_semaphore_list_empty(),
        Timepoint{semaphore, 1}, executable_,
        iree_hal_executable_function_from_index(0),
        iree_hal_make_static_dispatch_config(1, 1, 1),
        iree_const_byte_span_empty(), iree_hal_buffer_ref_list_t{1, &binding},
        /*barriers=*/nullptr,
        IREE_HAL_DISPATCH_FLAG_STATIC_INDIRECT_ARGUMENTS));
  };
  EXPECT_THAT(dispatch(0, 12), StatusIs(StatusCode::kOutOfRange));
  EXPECT_THAT(dispatch(4, 16), StatusIs(StatusCode::kInvalidArgument));
  uint64_t value = 0;
  IREE_ASSERT_OK(iree_hal_semaphore_query(semaphore, &value));
  EXPECT_EQ(value, 0u);
}

CTS_REGISTER_EXECUTABLE_TEST_SUITE(MetalCommandBufferTest);

// Applies random transfers to a buffer and to a host copy of it. The transfers
// wait for a semaphore that is signaled last, so the GPU runs all of them.
class MetalQueueTransferTest : public MetalQueueTest {
 protected:
  static constexpr iree_device_size_t kLength = 256 * 1024;

  // Returns a region with rows of up to |max_row_length| bytes and its extent.
  iree_hal_transfer_region_t RandomRegion(uint64_t max_row_length,
                                          bool is_aligned) {
    const uint64_t unit = is_aligned ? 16 : 1;
    auto random = [&](uint64_t low, uint64_t high) {
      return std::uniform_int_distribution<uint64_t>(low, high)(rng_);
    };
    iree_hal_transfer_region_t region = {};
    region.row_length = random(1, max_row_length / unit) * unit;
    region.row_count = random(1, 5);
    region.slice_count = random(1, 3);
    for (auto* strides : {&region.source_strides, &region.target_strides}) {
      strides->row_stride = region.row_length + random(0, 9) * unit;
      strides->slice_stride =
          strides->row_stride * region.row_count + random(0, 9) * unit;
    }
    return region;
  }

  static uint64_t Extent(const iree_hal_transfer_region_t& region,
                         uint64_t row_stride, uint64_t slice_stride) {
    return (region.slice_count - 1) * slice_stride +
           (region.row_count - 1) * row_stride + region.row_length;
  }

  uint64_t RandomOffset(uint64_t extent, uint64_t length, bool is_aligned) {
    const uint64_t unit = is_aligned ? 16 : 1;
    return std::uniform_int_distribution<uint64_t>(
               0, (length - extent) / unit)(rng_) *
           unit;
  }

  // Records |operation|, which is not an upload, with references to a binding
  // table and executes it. Everything is released before it runs.
  iree_status_t SubmitRecorded(const iree_hal_transfer_operation_t& operation,
                               iree_hal_semaphore_list_t waits,
                               iree_hal_semaphore_list_t signals) {
    Ref<iree_hal_command_buffer_t> command_buffer;
    IREE_RETURN_IF_ERROR(
        CreateCommandBuffer(IREE_HAL_COMMAND_BUFFER_MODE_ONE_SHOT,
                            IREE_HAL_COMMAND_CATEGORY_TRANSFER,
                            /*binding_capacity=*/2, command_buffer.out()));
    IREE_RETURN_IF_ERROR(iree_hal_command_buffer_begin(command_buffer));
    iree_hal_buffer_binding_t bindings[2] = {};
    auto slot_ref = [](uint32_t slot, iree_device_size_t offset) {
      return iree_hal_make_indirect_buffer_ref(slot, offset, kLength - offset);
    };
    iree_status_t status = iree_ok_status();
    switch (operation.type) {
      case IREE_HAL_TRANSFER_OPERATION_TYPE_FILL:
        bindings[0] = {operation.fill.target_buffer, 0, kLength};
        status = iree_hal_command_buffer_fill_buffer(
            command_buffer, slot_ref(0, operation.fill.target_offset),
            operation.fill.pattern, operation.fill.pattern_length,
            operation.fill.region, IREE_HAL_FILL_FLAG_NONE);
        break;
      case IREE_HAL_TRANSFER_OPERATION_TYPE_UPDATE:
        bindings[0] = {operation.update.target_buffer, 0, kLength};
        status = iree_hal_command_buffer_update_buffer(
            command_buffer, operation.update.source_buffer,
            operation.update.source_offset,
            slot_ref(0, operation.update.target_offset),
            operation.update.region, IREE_HAL_UPDATE_FLAG_NONE);
        break;
      default:
        bindings[0] = {operation.copy.target_buffer, 0, kLength};
        bindings[1] = {operation.copy.source_buffer, 0, kLength};
        status = iree_hal_command_buffer_copy_buffer(
            command_buffer, slot_ref(1, operation.copy.source_offset),
            slot_ref(0, operation.copy.target_offset), operation.copy.region,
            IREE_HAL_COPY_FLAG_NONE);
        break;
    }
    IREE_RETURN_IF_ERROR(status);
    IREE_RETURN_IF_ERROR(iree_hal_command_buffer_end(command_buffer));
    return iree_hal_queue_execute(transfer_queue_, waits, signals,
                                  command_buffer,
                                  iree_hal_buffer_binding_table_t{2, bindings},
                                  IREE_HAL_QUEUE_EXECUTE_FLAG_NONE);
  }

  std::mt19937 rng_{1234};
};

TEST_P(MetalQueueTransferTest, RandomTransfersMatchHost) {
  constexpr uint32_t kCount = 600;
  std::vector<uint8_t> source(kLength);
  std::vector<uint8_t> expected(kLength);
  for (auto& byte : source) {
    byte = static_cast<uint8_t>(rng_());
  }
  for (auto& byte : expected) {
    byte = static_cast<uint8_t>(rng_());
  }
  Ref<iree_hal_buffer_t> source_buffer;
  Ref<iree_hal_buffer_t> target_buffer;
  IREE_ASSERT_OK(
      CreateDeviceBufferWithData(source.data(), kLength, source_buffer.out()));
  IREE_ASSERT_OK(CreateDeviceBufferWithData(expected.data(), kLength,
                                            target_buffer.out()));
  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  for (uint32_t i = 0; i < kCount; ++i) {
    const bool is_aligned = rng_() % 2;
    const iree_hal_transfer_region_t region =
        RandomRegion(rng_() % 2 ? 40 : 8000, is_aligned);
    const uint64_t source_offset =
        RandomOffset(Extent(region, region.source_strides.row_stride,
                            region.source_strides.slice_stride),
                     kLength, is_aligned);
    const uint64_t target_offset =
        RandomOffset(Extent(region, region.target_strides.row_stride,
                            region.target_strides.slice_stride),
                     kLength, is_aligned);
    const uint32_t pattern = rng_();
    iree_hal_transfer_operation_t operation = {};
    const iree_hal_fill_region_t fill_region = {
        .row_length = region.row_length,
        .row_count = region.row_count,
        .slice_count = region.slice_count,
        .target_strides = region.target_strides,
    };
    uint64_t pattern_length = 0;
    switch (i % 4) {
      case 0: {
        // Rows of a fill hold whole patterns at aligned offsets.
        const uint64_t lengths[] = {1, 2, 4};
        pattern_length = is_aligned ? lengths[rng_() % 3] : 1;
        operation.type = IREE_HAL_TRANSFER_OPERATION_TYPE_FILL;
        operation.fill.target_buffer = target_buffer;
        operation.fill.target_offset = target_offset;
        operation.fill.region = &fill_region;
        operation.fill.pattern = &pattern;
        operation.fill.pattern_length = pattern_length;
        break;
      }
      case 1:
        operation.type = IREE_HAL_TRANSFER_OPERATION_TYPE_UPDATE;
        operation.update.source_buffer = source.data();
        operation.update.source_offset = source_offset;
        operation.update.target_buffer = target_buffer;
        operation.update.target_offset = target_offset;
        operation.update.region = &region;
        break;
      case 2:
        operation.type = IREE_HAL_TRANSFER_OPERATION_TYPE_COPY;
        operation.copy.source_buffer = source_buffer;
        operation.copy.source_offset = source_offset;
        operation.copy.target_buffer = target_buffer;
        operation.copy.target_offset = target_offset;
        operation.copy.region = &region;
        break;
      case 3:
        operation.type = IREE_HAL_TRANSFER_OPERATION_TYPE_UPLOAD;
        operation.upload.source = source.data() + source_offset;
        operation.upload.target_buffer = target_buffer;
        operation.upload.target_offset = target_offset;
        operation.upload.region = &region;
        break;
    }
    const bool can_record =
        operation.type != IREE_HAL_TRANSFER_OPERATION_TYPE_UPLOAD &&
        (operation.type != IREE_HAL_TRANSFER_OPERATION_TYPE_UPDATE ||
         iree_hal_transfer_region_length(&region) <=
             IREE_HAL_COMMAND_BUFFER_MAX_UPDATE_SIZE);
    if (can_record && rng_() % 2) {
      IREE_ASSERT_OK(SubmitRecorded(operation, Timepoint{semaphore, i + 1},
                                    Timepoint{semaphore, i + 2}));
    } else {
      IREE_ASSERT_OK(iree_hal_queue_transfer(
          transfer_queue_, Timepoint{semaphore, i + 1},
          Timepoint{semaphore, i + 2}, 1, &operation, /*barriers=*/nullptr));
    }
    for (uint64_t z = 0; z < region.slice_count; ++z) {
      for (uint64_t y = 0; y < region.row_count; ++y) {
        uint8_t* target_row = expected.data() + target_offset +
                              z * region.target_strides.slice_stride +
                              y * region.target_strides.row_stride;
        const uint8_t* source_row = source.data() + source_offset +
                                    z * region.source_strides.slice_stride +
                                    y * region.source_strides.row_stride;
        for (uint64_t x = 0; x < region.row_length; ++x) {
          target_row[x] =
              pattern_length
                  ? static_cast<uint8_t>(pattern >> (8 * (x % pattern_length)))
                  : source_row[x];
        }
      }
    }
  }
  IREE_ASSERT_OK(iree_hal_semaphore_signal(semaphore, 1, /*frontier=*/nullptr));
  IREE_ASSERT_OK(Wait(semaphore, kCount + 1));
  const std::vector<uint8_t> actual =
      ReadBufferBytes(target_buffer, 0, kLength);
  const auto mismatch =
      std::mismatch(actual.begin(), actual.end(), expected.begin());
  EXPECT_TRUE(mismatch.first == actual.end())
      << "first difference at byte " << (mismatch.first - actual.begin());
}

// Reads and writes a file with a transfer list that the queue itself writes.
TEST_P(MetalQueueTransferTest, FileTransfersFromDeviceRecords) {
  constexpr uint32_t kRowLength = 24;
  constexpr uint32_t kRowCount = 3;
  std::vector<uint8_t> contents(4096);
  for (auto& byte : contents) {
    byte = static_cast<uint8_t>(rng_());
  }
  const std::vector<uint8_t> original = contents;
  iree_io_file_handle_t* handle = nullptr;
  IREE_ASSERT_OK(iree_io_file_handle_wrap_host_allocation(
      IREE_IO_FILE_ACCESS_READ | IREE_IO_FILE_ACCESS_WRITE,
      iree_make_byte_span(contents.data(), contents.size()),
      iree_io_file_handle_release_callback_null(), iree_allocator_system(),
      &handle));
  iree_hal_file_t* file = nullptr;
  iree_status_t status = iree_hal_file_import(
      device_, /*storage_pool=*/nullptr, IREE_HAL_QUEUE_FAMILY_AFFINITY_ANY,
      IREE_HAL_MEMORY_ACCESS_READ | IREE_HAL_MEMORY_ACCESS_WRITE, handle,
      IREE_HAL_EXTERNAL_FILE_FLAG_NONE, &file);
  iree_io_file_handle_release(handle);
  IREE_ASSERT_OK(status);

  // Record 0 moves one range and record 1 a rectangle. Record 2 is malformed
  // but beyond the live count.
  iree_hal_file_transfer_record_t records[3] = {};
  records[0].words[0] = 5;
  records[0].words[1] = 7;
  records[0].words[2] = 90;
  records[1].words[0] = 1000;
  records[1].words[1] = 500;
  records[1].words[2] = UINT64_C(1) << 48 | kRowLength;
  records[1].words[3] = uint64_t{kRowCount} << 48 | 100;
  records[1].words[4] = 40;
  records[1].words[5] = UINT64_C(1) << 48;
  records[2].words[2] = UINT64_C(7) << 48 | 1;
  const uint64_t count = 2;
  Ref<iree_hal_buffer_t> metadata;
  Ref<iree_hal_buffer_t> buffer;
  IREE_ASSERT_OK(CreateZeroedDeviceBuffer(1024, metadata.out()));
  IREE_ASSERT_OK(CreateZeroedDeviceBuffer(4096, buffer.out()));
  const iree_hal_file_binding_t file_binding = {file, 0, contents.size()};
  const iree_hal_buffer_binding_t buffer_binding = {buffer, 0, 4096};
  iree_hal_file_transfer_list_t transfers = {};
  transfers.type = IREE_HAL_FILE_TRANSFER_LIST_TYPE_INDIRECT;
  transfers.indirect.records = {metadata, 0, sizeof(records)};
  transfers.indirect.count_buffer = metadata;
  transfers.indirect.count_offset = 512;

  // The read is accepted before its records exist.
  Ref<iree_hal_semaphore_t> semaphore;
  *semaphore.out() = CreateSemaphore();
  const uint8_t bump = 0xA5;
  IREE_ASSERT_OK(iree_hal_queue_read(
      transfer_queue_, Timepoint{semaphore, 3}, Timepoint{semaphore, 4},
      iree_hal_file_binding_table_t{1, &file_binding},
      iree_hal_buffer_binding_table_t{1, &buffer_binding}, &transfers,
      /*barriers=*/nullptr, IREE_HAL_READ_FLAG_NONE));
  IREE_ASSERT_OK(iree_hal_queue_update_linear(
      transfer_queue_, Timepoint{semaphore, 1}, Timepoint{semaphore, 2},
      records, 0, metadata, 0, sizeof(records), /*barriers=*/nullptr,
      IREE_HAL_UPDATE_FLAG_NONE));
  IREE_ASSERT_OK(iree_hal_queue_update_linear(
      transfer_queue_, Timepoint{semaphore, 2}, Timepoint{semaphore, 3}, &count,
      0, metadata, 512, sizeof(count), /*barriers=*/nullptr,
      IREE_HAL_UPDATE_FLAG_NONE));
  IREE_ASSERT_OK(iree_hal_semaphore_signal(semaphore, 1, /*frontier=*/nullptr));
  IREE_ASSERT_OK(Wait(semaphore, 4));
  std::vector<uint8_t> expected(4096);
  std::copy_n(original.begin() + 5, 90, expected.begin() + 7);
  for (uint32_t y = 0; y < kRowCount; ++y) {
    std::copy_n(original.begin() + 1000 + y * 100, kRowLength,
                expected.begin() + 500 + y * 40);
  }
  EXPECT_EQ(ReadBufferBytes(buffer, 0, 4096), expected);

  // Write back different bytes with the same records.
  IREE_ASSERT_OK(iree_hal_queue_fill_linear(
      transfer_queue_, Timepoint{semaphore, 4}, Timepoint{semaphore, 5}, buffer,
      0, 4096, &bump, sizeof(bump), /*barriers=*/nullptr,
      IREE_HAL_FILL_FLAG_NONE));
  IREE_ASSERT_OK(iree_hal_queue_write(
      transfer_queue_, Timepoint{semaphore, 5}, Timepoint{semaphore, 6},
      iree_hal_buffer_binding_table_t{1, &buffer_binding},
      iree_hal_file_binding_table_t{1, &file_binding}, &transfers,
      /*barriers=*/nullptr, IREE_HAL_WRITE_FLAG_NONE));
  IREE_ASSERT_OK(Wait(semaphore, 6));
  expected = original;
  std::fill_n(expected.begin() + 5, 90, bump);
  for (uint32_t y = 0; y < kRowCount; ++y) {
    std::fill_n(expected.begin() + 1000 + y * 100, kRowLength, bump);
  }
  EXPECT_EQ(contents, expected);

  // A count beyond the capacity fails the signal.
  const uint64_t bad_count = 4;
  IREE_ASSERT_OK(UploadBufferData(&bad_count, metadata, 512, 8));
  IREE_ASSERT_OK(iree_hal_queue_read(
      transfer_queue_, Timepoint{semaphore, 6}, Timepoint{semaphore, 7},
      iree_hal_file_binding_table_t{1, &file_binding},
      iree_hal_buffer_binding_table_t{1, &buffer_binding}, &transfers,
      /*barriers=*/nullptr, IREE_HAL_READ_FLAG_NONE));
  EXPECT_FALSE(Status(Wait(semaphore, 7)).ok());
  iree_hal_file_release(file);
}

// Destroys devices while completion handlers may still be returning.
TEST_P(MetalQueueTransferTest, DeviceTeardownAfterWork) {
  constexpr iree_device_size_t kFillLength = 1024 * 1024;
  for (int i = 0; i < 40; ++i) {
    DeviceCreateContext context;
    IREE_ASSERT_OK(context.Initialize(iree_allocator_system()));
    iree_hal_driver_t* driver = nullptr;
    Ref<iree_hal_device_t> device;
    IREE_ASSERT_OK(GetParam().factory(context.params(), &driver, device.out()));
    Ref<iree_hal_device_group_t> group;
    IREE_ASSERT_OK(iree_hal_device_group_create_from_device(
        device, context.frontier_tracker(), iree_allocator_system(),
        group.out()));
    const iree_hal_pool_family_access_t family = {
        .family = iree_hal_device_queue_family(device, 0),
        .usage = IREE_HAL_BUFFER_USAGE_TRANSFER,
    };
    iree_hal_slab_pool_options_t options;
    iree_hal_slab_pool_options_initialize(&options);
    Ref<iree_hal_pool_t> pool;
    IREE_ASSERT_OK(iree_hal_slab_pool_create(
        group, iree_hal_pool_scope_t{.family_count = 1, .families = &family},
        &options, iree_allocator_system(), pool.out()));
    Ref<iree_hal_buffer_t> buffer;
    IREE_ASSERT_OK(iree_hal_pool_allocate_buffer(
        pool, iree_hal_make_pool_reservation_request(kFillLength, 16),
        iree_infinite_timeout(), buffer.out()));
    Ref<iree_hal_semaphore_t> semaphore;
    IREE_ASSERT_OK(iree_hal_semaphore_create(
        device, IREE_HAL_QUEUE_FAMILY_AFFINITY_ANY, 0,
        IREE_HAL_SEMAPHORE_FLAG_NONE, semaphore.out()));
    const uint8_t pattern = 7;
    for (uint32_t step = 0; step < 4; ++step) {
      IREE_ASSERT_OK(iree_hal_queue_fill_linear(
          iree_hal_device_queue(device, 0, 0), Timepoint{semaphore, step},
          Timepoint{semaphore, step + 1}, buffer, 0, kFillLength, &pattern,
          sizeof(pattern), /*barriers=*/nullptr, IREE_HAL_FILL_FLAG_NONE));
    }
    IREE_ASSERT_OK(Wait(semaphore, 4));
    buffer.reset();
    semaphore.reset();
    pool.reset();
    group.reset();
    device.reset();
    iree_hal_driver_release(driver);
    context.Deinitialize();
  }
}

CTS_REGISTER_TEST_SUITE(MetalQueueTransferTest);

}  // namespace
}  // namespace iree::hal::cts

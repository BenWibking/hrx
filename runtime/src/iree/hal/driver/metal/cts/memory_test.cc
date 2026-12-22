// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Shared-memory behavior specific to the Metal HAL.

#include <cstring>
#include <vector>

#include "iree/base/api.h"
#include "iree/hal/api.h"
#include "iree/hal/cts/util/registry.h"
#include "iree/hal/cts/util/test_base.h"
#include "iree/testing/gtest.h"
#include "iree/testing/status_matchers.h"

namespace iree::hal::cts {
namespace {

constexpr iree_device_size_t kPageSize = 16384;

class MetalMemoryTest : public CtsTestBase<> {
 protected:
  void SetUp() override {
    CtsTestBase::SetUp();
    if (HasFatalFailure() || IsSkipped()) {
      return;
    }
    const iree_hal_pool_family_access_t family = {
        .family = iree_hal_device_queue_family(device_, 0),
        .usage = IREE_HAL_BUFFER_USAGE_TRANSFER | IREE_HAL_BUFFER_USAGE_STORAGE,
        .interfaces = UINT64_C(1) << IREE_HAL_BUFFER_INTERFACE_DEVICE_ADDRESS,
    };
    const iree_hal_pool_scope_t scope = {
        .family_count = 1,
        .families = &family,
        .host = {.access = IREE_HAL_MEMORY_ACCESS_ALL,
                 .modes = IREE_HAL_MAPPING_MODE_SCOPED |
                          IREE_HAL_MAPPING_MODE_PERSISTENT},
    };
    const iree_hal_pool_import_class_t import_class = {
        .storage_class = iree_hal_make_external_storage_class(
            IREE_HAL_EXTERNAL_STORAGE_TYPE_HOST_POINTER),
    };
    iree_hal_slab_pool_options_t options;
    iree_hal_slab_pool_options_initialize(&options);
    options.imports.class_count = 1;
    options.imports.classes = &import_class;
    IREE_ASSERT_OK(iree_hal_slab_pool_create(
        device_group_, scope, &options, iree_allocator_system(), pool_.out()));
    iree_hal_memory_scope_t memory_scope;
    IREE_ASSERT_OK(iree_hal_device_group_resolve_memory_scope(
        device_group_, {IREE_HAL_MEMORY_SITE_QUEUE, family.family},
        &memory_scope));
    IREE_ASSERT_OK(iree_hal_pool_resolve_binding(
        pool_, memory_scope, IREE_HAL_BUFFER_INTERFACE_DEVICE_ADDRESS,
        &device_slot_));
  }

  void TearDown() override {
    pool_.reset();
    CtsTestBase::TearDown();
  }

  uint64_t DeviceAddress(iree_hal_buffer_t* buffer) {
    return iree_hal_buffer_native_binding(buffer, device_slot_).device_address;
  }

  iree_status_t Import(void* host_pointer, iree_device_size_t byte_length,
                       iree_hal_buffer_t** out_buffer) {
    iree_hal_external_storage_t storage = {
        .storage_class = iree_hal_make_external_storage_class(
            IREE_HAL_EXTERNAL_STORAGE_TYPE_HOST_POINTER),
    };
    storage.payload.host_pointer = host_pointer;
    storage.byte_length = byte_length;
    storage.host_properties = IREE_HAL_HOST_MEMORY_PROPERTY_READ_CACHED |
                              IREE_HAL_HOST_MEMORY_PROPERTY_WRITE_BACK;
    storage.maintenance_range = iree_hal_make_buffer_range(0, byte_length);
    return iree_hal_pool_import_buffer(
        pool_, &storage, iree_hal_make_buffer_range(0, IREE_HAL_WHOLE_BUFFER),
        out_buffer);
  }

  Ref<iree_hal_pool_t> pool_;
  iree_hal_buffer_native_binding_slot_t device_slot_ = {};
};

TEST_P(MetalMemoryTest, PublishesDeviceAddresses) {
  Ref<iree_hal_buffer_t> buffer;
  IREE_ASSERT_OK(iree_hal_pool_allocate_buffer(
      pool_, iree_hal_make_pool_reservation_request(100, kPageSize),
      iree_infinite_timeout(), buffer.out()));
  const uint64_t address = DeviceAddress(buffer);
  EXPECT_NE(address, 0u);
  EXPECT_EQ(address % kPageSize, 0u);

  Ref<iree_hal_buffer_t> subspan;
  IREE_ASSERT_OK(iree_hal_buffer_subspan(
      buffer, /*byte_offset=*/20,
      /*byte_length=*/40, iree_allocator_system(), subspan.out()));
  EXPECT_EQ(DeviceAddress(subspan), address + 20);
}

TEST_P(MetalMemoryTest, RejectsAlignmentAbovePageSize) {
  Ref<iree_hal_buffer_t> buffer;
  iree_status_t status = iree_hal_pool_allocate_buffer(
      pool_, iree_hal_make_pool_reservation_request(100, 2 * kPageSize),
      iree_immediate_timeout(), buffer.out());
  EXPECT_FALSE(Status(std::move(status)).ok());
  EXPECT_FALSE(buffer);
}

// Metal would otherwise page, and later submissions could fail.
TEST_P(MetalMemoryTest, RejectsAllocationsBeyondWorkingSet) {
  iree_hal_pool_capabilities_t capabilities;
  iree_hal_pool_query_capabilities(pool_, &capabilities);
  ASSERT_NE(capabilities.physical_capacity, 0u);
  ASSERT_NE(capabilities.max_allocation_size, 0u);
  // No pages are touched, so this does not load the machine.
  std::vector<Ref<iree_hal_buffer_t>> buffers;
  uint64_t allocated = 0;
  iree_status_t status = iree_ok_status();
  while (iree_status_is_ok(status) &&
         allocated <= capabilities.physical_capacity) {
    const iree_device_size_t byte_length =
        iree_min(capabilities.max_allocation_size, UINT64_C(1) << 30);
    Ref<iree_hal_buffer_t> buffer;
    status = iree_hal_pool_allocate_buffer(
        pool_, iree_hal_make_pool_reservation_request(byte_length, 1),
        iree_immediate_timeout(), buffer.out());
    if (iree_status_is_ok(status)) {
      allocated += byte_length;
      buffers.push_back(std::move(buffer));
    }
  }
  IREE_EXPECT_STATUS_IS(IREE_STATUS_RESOURCE_EXHAUSTED, status);
  EXPECT_LE(allocated, capabilities.physical_capacity);
}

TEST_P(MetalMemoryTest, ImportsHostMemoryWithoutCopying) {
  void* host_pointer = nullptr;
  IREE_ASSERT_OK(iree_allocator_malloc_aligned(iree_allocator_system(),
                                               2 * kPageSize, kPageSize,
                                               /*offset=*/0, &host_pointer));
  {
    Ref<iree_hal_buffer_t> buffer;
    IREE_ASSERT_OK(Import(host_pointer, 2 * kPageSize, buffer.out()));
    EXPECT_NE(DeviceAddress(buffer), 0u);
    std::memset(host_pointer, 0x5A, 2 * kPageSize);
    uint8_t value = 0;
    IREE_ASSERT_OK(iree_hal_buffer_map_read(buffer, 2 * kPageSize - 1, &value,
                                            sizeof(value)));
    EXPECT_EQ(value, 0x5A);
  }
  pool_.reset();
  iree_allocator_free_aligned(iree_allocator_system(), host_pointer);
}

// Only the pages the caller lets the driver maintain are attached.
TEST_P(MetalMemoryTest, ImportsPartOfAllocation) {
  void* host_pointer = nullptr;
  IREE_ASSERT_OK(iree_allocator_malloc_aligned(iree_allocator_system(),
                                               2 * kPageSize, kPageSize,
                                               /*offset=*/0, &host_pointer));
  std::memset(host_pointer, 0, 2 * kPageSize);
  static_cast<uint8_t*>(host_pointer)[kPageSize + 8] = 0x5A;
  {
    iree_hal_external_storage_t storage = {
        .storage_class = iree_hal_make_external_storage_class(
            IREE_HAL_EXTERNAL_STORAGE_TYPE_HOST_POINTER),
    };
    storage.payload.host_pointer = host_pointer;
    storage.byte_length = 2 * kPageSize;
    storage.host_properties = IREE_HAL_HOST_MEMORY_PROPERTY_READ_CACHED |
                              IREE_HAL_HOST_MEMORY_PROPERTY_WRITE_BACK;
    storage.maintenance_range =
        iree_hal_make_buffer_range(kPageSize, kPageSize);
    Ref<iree_hal_buffer_t> buffer;
    IREE_ASSERT_OK(iree_hal_pool_import_buffer(
        pool_, &storage, iree_hal_make_buffer_range(kPageSize + 8, 16),
        buffer.out()));
    EXPECT_EQ(DeviceAddress(buffer) % kPageSize, 8u);
    uint8_t value = 0;
    IREE_ASSERT_OK(iree_hal_buffer_map_read(buffer, 0, &value, sizeof(value)));
    EXPECT_EQ(value, 0x5A);
  }
  pool_.reset();
  iree_allocator_free_aligned(iree_allocator_system(), host_pointer);
}

TEST_P(MetalMemoryTest, RejectsPartialPageImports) {
  void* host_pointer = nullptr;
  IREE_ASSERT_OK(iree_allocator_malloc_aligned(iree_allocator_system(),
                                               2 * kPageSize, kPageSize,
                                               /*offset=*/0, &host_pointer));
  Ref<iree_hal_buffer_t> buffer;
  EXPECT_FALSE(Status(Import(static_cast<uint8_t*>(host_pointer) + 4096,
                             kPageSize, buffer.out()))
                   .ok());
  EXPECT_FALSE(Status(Import(host_pointer, kPageSize + 1, buffer.out())).ok());
  EXPECT_FALSE(buffer);
  pool_.reset();
  iree_allocator_free_aligned(iree_allocator_system(), host_pointer);
}

CTS_REGISTER_TEST_SUITE(MetalMemoryTest);

}  // namespace
}  // namespace iree::hal::cts

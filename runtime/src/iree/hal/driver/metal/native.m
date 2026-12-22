// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/native.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <os/lock.h>

API_AVAILABLE(macos(26.0))
@interface IREEHALMetalDevice : NSObject {
 @public
  id<MTLDevice> device;
  id<MTL4Compiler> compiler;
  // Guards |residencySet| and the working set check.
  os_unfair_lock lock;
  id<MTLResidencySet> residencySet;
}
@end
@implementation IREEHALMetalDevice
@end

static const char* iree_hal_metal_error_string(NSError* error) {
  return error ? error.localizedDescription.UTF8String : "no error reported";
}

//===----------------------------------------------------------------------===//
// Devices
//===----------------------------------------------------------------------===//

API_AVAILABLE(macos(26.0))
static NSArray<id<MTLDevice>>* iree_hal_metal_copy_devices(void) {
  NSMutableArray<id<MTLDevice>>* devices = [NSMutableArray array];
  id<MTLDevice> default_device = MTLCreateSystemDefaultDevice();
  if (default_device) {
    [devices addObject:default_device];
  }
  for (id<MTLDevice> device in MTLCopyAllDevices()) {
    if (device.registryID != default_device.registryID) {
      [devices addObject:device];
    }
  }
  [devices filterUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(id<MTLDevice> device,
                                                                      NSDictionary* bindings) {
             return [device supportsFamily:MTLGPUFamilyMetal4] &&
                    [device supportsFamily:MTLGPUFamilyApple7];
           }]];
  return devices;
}

void iree_hal_metal_native_enumerate_devices(
    iree_hal_metal_native_device_info_t out_infos[IREE_HAL_METAL_NATIVE_MAX_DEVICE_COUNT],
    iree_host_size_t* out_count) {
  *out_count = 0;
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      for (id<MTLDevice> device in iree_hal_metal_copy_devices()) {
        if (*out_count == IREE_HAL_METAL_NATIVE_MAX_DEVICE_COUNT) {
          break;
        }
        iree_hal_metal_native_device_info_t* info = &out_infos[(*out_count)++];
        *info = (iree_hal_metal_native_device_info_t){
            .registry_id = device.registryID,
            .gpu_family = 7,
            .maximum_buffer_length = device.maxBufferLength,
            .working_set_size = device.recommendedMaxWorkingSetSize,
            .maximum_threadgroup_size =
                {
                    (uint32_t)device.maxThreadsPerThreadgroup.width,
                    (uint32_t)device.maxThreadsPerThreadgroup.height,
                    (uint32_t)device.maxThreadsPerThreadgroup.depth,
                },
            .threadgroup_memory_length = (uint32_t)device.maxThreadgroupMemoryLength,
        };
        strlcpy(info->name, device.name.UTF8String, sizeof(info->name));
        while (info->gpu_family < 10 &&
               [device supportsFamily:(MTLGPUFamily)(MTLGPUFamilyApple1 + info->gpu_family)]) {
          ++info->gpu_family;
        }
      }
    }
  }
}

iree_status_t iree_hal_metal_native_device_create(uint64_t registry_id,
                                                  iree_hal_metal_native_device_t** out_device) {
  *out_device = NULL;
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      IREEHALMetalDevice* wrapper = [[IREEHALMetalDevice alloc] init];
      wrapper->lock = OS_UNFAIR_LOCK_INIT;
      for (id<MTLDevice> device in iree_hal_metal_copy_devices()) {
        if (device.registryID == registry_id) {
          wrapper->device = device;
        }
      }
      if (!wrapper->device) {
        return iree_make_status(IREE_STATUS_NOT_FOUND, "no Metal 4 device 0x%016" PRIx64,
                                registry_id);
      }
      NSError* error = nil;
      wrapper->compiler =
          [wrapper->device newCompilerWithDescriptor:[[MTL4CompilerDescriptor alloc] init]
                                               error:&error];
      if (!wrapper->compiler) {
        return iree_make_status(IREE_STATUS_INTERNAL, "creating a Metal compiler: %s",
                                iree_hal_metal_error_string(error));
      }
      wrapper->residencySet =
          [wrapper->device newResidencySetWithDescriptor:[[MTLResidencySetDescriptor alloc] init]
                                                   error:&error];
      if (!wrapper->residencySet) {
        return iree_make_status(IREE_STATUS_INTERNAL, "creating a Metal residency set: %s",
                                iree_hal_metal_error_string(error));
      }
      *out_device = (iree_hal_metal_native_device_t*)CFBridgingRetain(wrapper);
      return iree_ok_status();
    }
  }
  return iree_make_status(IREE_STATUS_UNAVAILABLE, "the Metal driver requires macOS 26");
}

void iree_hal_metal_native_device_destroy(iree_hal_metal_native_device_t* device) {
  if (device) {
    CFBridgingRelease(device);
  }
}

//===----------------------------------------------------------------------===//
// Buffers
//===----------------------------------------------------------------------===//

// Allocates when |contents| is NULL and imports otherwise.
API_AVAILABLE(macos(26.0))
static iree_status_t iree_hal_metal_buffer_create(IREEHALMetalDevice* device, void* contents,
                                                  uint64_t byte_length,
                                                  iree_hal_metal_native_buffer_t** out_buffer) {
  const uint64_t page_mask = IREE_HAL_METAL_NATIVE_PAGE_SIZE - 1;
  if (byte_length == 0 || (byte_length & page_mask) || ((uintptr_t)contents & page_mask)) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                            "Metal memory must cover whole %d-byte pages",
                            IREE_HAL_METAL_NATIVE_PAGE_SIZE);
  }
  if (byte_length > device->device.maxBufferLength) {
    return iree_make_status(IREE_STATUS_RESOURCE_EXHAUSTED,
                            "%" PRIu64 " bytes exceed the largest Metal buffer, %" PRIu64,
                            byte_length, (uint64_t)device->device.maxBufferLength);
  }
  // The driver tracks hazards with semaphores.
  const MTLResourceOptions options =
      MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
  id<MTLBuffer> buffer = nil;
  uint64_t used = 0;
  const uint64_t capacity = device->device.recommendedMaxWorkingSetSize;
  os_unfair_lock_lock(&device->lock);
  used = device->device.currentAllocatedSize;
  if (used <= capacity && byte_length <= capacity - used) {
    buffer = contents ? [device->device newBufferWithBytesNoCopy:contents
                                                          length:byte_length
                                                         options:options
                                                     deallocator:nil]
                      : [device->device newBufferWithLength:byte_length options:options];
  }
  if (buffer) {
    [device->residencySet addAllocation:buffer];
    [device->residencySet commit];
  }
  os_unfair_lock_unlock(&device->lock);
  if (!buffer) {
    return iree_make_status(IREE_STATUS_RESOURCE_EXHAUSTED,
                            "Metal cannot provide %" PRIu64 " bytes; %" PRIu64 " of %" PRIu64
                            " are in use",
                            byte_length, used, capacity);
  }
  *out_buffer = (iree_hal_metal_native_buffer_t*)CFBridgingRetain(buffer);
  return iree_ok_status();
}

iree_status_t iree_hal_metal_native_buffer_allocate(iree_hal_metal_native_device_t* device,
                                                    uint64_t byte_length,
                                                    iree_hal_metal_native_buffer_t** out_buffer) {
  *out_buffer = NULL;
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      return iree_hal_metal_buffer_create((__bridge IREEHALMetalDevice*)device, NULL, byte_length,
                                          out_buffer);
    }
  }
  return iree_status_from_code(IREE_STATUS_UNAVAILABLE);
}

iree_status_t iree_hal_metal_native_buffer_import(iree_hal_metal_native_device_t* device,
                                                  void* contents, uint64_t byte_length,
                                                  iree_hal_metal_native_buffer_t** out_buffer) {
  *out_buffer = NULL;
  if (!contents) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT, "imported host memory is NULL");
  }
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      return iree_hal_metal_buffer_create((__bridge IREEHALMetalDevice*)device, contents,
                                          byte_length, out_buffer);
    }
  }
  return iree_status_from_code(IREE_STATUS_UNAVAILABLE);
}

void iree_hal_metal_native_buffer_release(iree_hal_metal_native_device_t* base_device,
                                          iree_hal_metal_native_buffer_t* base_buffer) {
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      IREEHALMetalDevice* device = (__bridge IREEHALMetalDevice*)base_device;
      id<MTLBuffer> buffer = CFBridgingRelease(base_buffer);
      os_unfair_lock_lock(&device->lock);
      [device->residencySet removeAllocation:buffer];
      [device->residencySet commit];
      os_unfair_lock_unlock(&device->lock);
    }
  }
}

uint8_t* iree_hal_metal_native_buffer_contents(iree_hal_metal_native_buffer_t* buffer) {
  return (uint8_t*)((__bridge id<MTLBuffer>)buffer).contents;
}

uint64_t iree_hal_metal_native_buffer_device_address(iree_hal_metal_native_buffer_t* buffer) {
  if (@available(macOS 26.0, *)) {
    return ((__bridge id<MTLBuffer>)buffer).gpuAddress;
  }
  return 0;
}

//===----------------------------------------------------------------------===//
// Pipelines
//===----------------------------------------------------------------------===//

// Describes one pipeline after checking what Metal would otherwise abort on.
API_AVAILABLE(macos(26.0))
static iree_status_t iree_hal_metal_pipeline_descriptor_create(
    id<MTLDevice> device, id<MTLLibrary> library, NSSet<NSString*>* library_names,
    const iree_hal_metal_native_pipeline_params_t* params,
    MTL4ComputePipelineDescriptor* __strong* out_descriptor) {
  NSString* name = [[NSString alloc] initWithBytes:params->name.data
                                            length:params->name.size
                                          encoding:NSUTF8StringEncoding];
  if (!name || ![library_names containsObject:name]) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT, "Metal library has no kernel '%.*s'",
                            (int)params->name.size, params->name.data);
  }
  const uint32_t* size = params->threadgroup_size;
  const MTLSize limit = device.maxThreadsPerThreadgroup;
  if (size[0] > limit.width || size[1] > limit.height || size[2] > limit.depth) {
    return iree_make_status(IREE_STATUS_INCOMPATIBLE,
                            "kernel '%.*s' needs a %ux%ux%u threadgroup; the device allows "
                            "%lux%lux%lu",
                            (int)params->name.size, params->name.data, size[0], size[1], size[2],
                            (unsigned long)limit.width, (unsigned long)limit.height,
                            (unsigned long)limit.depth);
  }
  MTL4LibraryFunctionDescriptor* function = [[MTL4LibraryFunctionDescriptor alloc] init];
  function.library = library;
  function.name = name;
  MTL4ComputePipelineDescriptor* descriptor = [[MTL4ComputePipelineDescriptor alloc] init];
  descriptor.computeFunctionDescriptor = function;
  descriptor.requiredThreadsPerThreadgroup = MTLSizeMake(size[0], size[1], size[2]);
  *out_descriptor = descriptor;
  return iree_ok_status();
}

API_AVAILABLE(macos(26.0))
static iree_status_t iree_hal_metal_pipelines_create(
    IREEHALMetalDevice* device, iree_const_byte_span_t library_data, iree_host_size_t count,
    const iree_hal_metal_native_pipeline_params_t* params,
    iree_hal_metal_native_pipeline_t** out_pipelines) {
  // The default destructor makes a copy, so the caller's bytes are not retained.
  dispatch_data_t data = dispatch_data_create(library_data.data, library_data.data_length, nil,
                                              DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  NSError* error = nil;
  id<MTLLibrary> library = [device->device newLibraryWithData:data error:&error];
  if (!library) {
    return iree_make_status(IREE_STATUS_INVALID_ARGUMENT, "Metal rejected the library: %s",
                            iree_hal_metal_error_string(error));
  }
  NSSet<NSString*>* library_names = [NSSet setWithArray:library.functionNames];
  NSMutableArray<MTL4ComputePipelineDescriptor*>* descriptors = [NSMutableArray array];
  for (iree_host_size_t i = 0; i < count; ++i) {
    MTL4ComputePipelineDescriptor* descriptor = nil;
    IREE_RETURN_IF_ERROR(iree_hal_metal_pipeline_descriptor_create(
        device->device, library, library_names, &params[i], &descriptor));
    [descriptors addObject:descriptor];
  }

  // Handlers run on Metal's threads; |results| is only touched on |queue|.
  NSMutableDictionary<NSNumber*, id>* results = [NSMutableDictionary dictionary];
  dispatch_queue_t queue = dispatch_queue_create("iree.hal.metal.pipelines", DISPATCH_QUEUE_SERIAL);
  dispatch_group_t group = dispatch_group_create();
  for (iree_host_size_t i = 0; i < count; ++i) {
    dispatch_group_enter(group);
    [device->compiler newComputePipelineStateWithDescriptor:descriptors[i]
                                        compilerTaskOptions:nil
                                          completionHandler:^(id<MTLComputePipelineState> pipeline,
                                                              NSError* pipeline_error) {
                                            dispatch_async(queue, ^{
                                              results[@(i)] =
                                                  pipeline ? pipeline : (id)pipeline_error;
                                              dispatch_group_leave(group);
                                            });
                                          }];
  }
  dispatch_group_wait(group, DISPATCH_TIME_FOREVER);

  for (iree_host_size_t i = 0; i < count; ++i) {
    id result = results[@(i)];
    if (![result conformsToProtocol:@protocol(MTLComputePipelineState)]) {
      // Compiler crashes surface here with little detail, so name the kernel.
      return iree_make_status(IREE_STATUS_INTERNAL, "Metal failed to compile kernel '%.*s': %s",
                              (int)params[i].name.size, params[i].name.data,
                              iree_hal_metal_error_string(result));
    }
  }
  for (iree_host_size_t i = 0; i < count; ++i) {
    out_pipelines[i] = (iree_hal_metal_native_pipeline_t*)CFBridgingRetain(results[@(i)]);
  }
  return iree_ok_status();
}

iree_status_t iree_hal_metal_native_pipelines_create(
    iree_hal_metal_native_device_t* device, iree_const_byte_span_t library, iree_host_size_t count,
    const iree_hal_metal_native_pipeline_params_t* params,
    iree_hal_metal_native_pipeline_t** out_pipelines) {
  memset(out_pipelines, 0, count * sizeof(*out_pipelines));
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      return iree_hal_metal_pipelines_create((__bridge IREEHALMetalDevice*)device, library, count,
                                             params, out_pipelines);
    }
  }
  return iree_status_from_code(IREE_STATUS_UNAVAILABLE);
}

iree_hal_metal_native_pipeline_info_t iree_hal_metal_native_pipeline_info(
    iree_hal_metal_native_pipeline_t* base_pipeline) {
  id<MTLComputePipelineState> pipeline = (__bridge id<MTLComputePipelineState>)base_pipeline;
  return (iree_hal_metal_native_pipeline_info_t){
      .maximum_total_threads = (uint32_t)pipeline.maxTotalThreadsPerThreadgroup,
      .threadgroup_memory_length = (uint32_t)pipeline.staticThreadgroupMemoryLength,
  };
}

void iree_hal_metal_native_pipeline_release(iree_hal_metal_native_pipeline_t* pipeline) {
  if (pipeline) {
    CFBridgingRelease(pipeline);
  }
}

//===----------------------------------------------------------------------===//
// Queues
//===----------------------------------------------------------------------===//

// Compiled by the system at run time so that building needs no Metal toolchain.
static NSString* const iree_hal_metal_transfer_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "struct Arguments {\n"
     "  ulong source_address;\n"
     "  ulong target_address;\n"
     "  ulong source_row_stride;\n"
     "  ulong source_slice_stride;\n"
     "  ulong target_row_stride;\n"
     "  ulong target_slice_stride;\n"
     "  uint pattern;\n"
     "  uint reserved;\n"
     "};\n"
     "\n"
     "template <typename T>\n"
     "device T* element(ulong address, ulong row_stride, ulong slice_stride, uint3 id) {\n"
     "  return reinterpret_cast<device T*>(address + id.z * slice_stride + id.y * row_stride +\n"
     "                                     id.x * ulong(sizeof(T)));\n"
     "}\n"
     "\n"
     "template <typename T>\n"
     "kernel void copy(constant Arguments& args [[buffer(0)]], uint3 id "
     "[[thread_position_in_grid]]) {\n"
     "  *element<T>(args.target_address, args.target_row_stride, args.target_slice_stride, id) =\n"
     "      *element<T>(args.source_address, args.source_row_stride, args.source_slice_stride, "
     "id);\n"
     "}\n"
     "template [[host_name(\"copy_1\")]] kernel void copy<uchar>(constant Arguments&, uint3);\n"
     "template [[host_name(\"copy_4\")]] kernel void copy<uint>(constant Arguments&, uint3);\n"
     "template [[host_name(\"copy_16\")]] kernel void copy<uint4>(constant Arguments&, uint3);\n"
     "\n"
     "kernel void fill_1(constant Arguments& args [[buffer(0)]], uint3 id "
     "[[thread_position_in_grid]]) {\n"
     "  *element<uchar>(args.target_address, args.target_row_stride, args.target_slice_stride, id) "
     "=\n"
     "      uchar(args.pattern >> (8 * (id.x & 3)));\n"
     "}\n"
     "kernel void fill_4(constant Arguments& args [[buffer(0)]], uint3 id "
     "[[thread_position_in_grid]]) {\n"
     "  *element<uint>(args.target_address, args.target_row_stride, args.target_slice_stride, id) "
     "=\n"
     "      args.pattern;\n"
     "}\n"
     "kernel void fill_16(constant Arguments& args [[buffer(0)]], uint3 id "
     "[[thread_position_in_grid]]) {\n"
     "  *element<uint4>(args.target_address, args.target_row_stride, args.target_slice_stride, id) "
     "=\n"
     "      uint4(args.pattern);\n"
     "}\n";

API_AVAILABLE(macos(26.0))
@interface IREEHALMetalQueue : NSObject {
 @public
  IREEHALMetalDevice* device;
  id<MTL4CommandQueue> queue;
  // Guards creation of |transferPipelines|, which are immutable once set.
  os_unfair_lock lock;
  id<MTLComputePipelineState> transferPipelines[IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_COUNT];
}
@end
@implementation IREEHALMetalQueue
@end

API_AVAILABLE(macos(26.0))
@interface IREEHALMetalBatch : NSObject {
 @public
  IREEHALMetalQueue* queue;
  id<MTL4CommandAllocator> allocator;
  id<MTL4CommandBuffer> commandBuffer;
  // Non-nil while encoding.
  id<MTL4ComputeCommandEncoder> encoder;
  // Holds the address of the argument block; read when a dispatch is encoded.
  id<MTL4ArgumentTable> argumentTable;
}
@end
@implementation IREEHALMetalBatch
@end

iree_status_t iree_hal_metal_native_queue_create(iree_hal_metal_native_device_t* device,
                                                 iree_hal_metal_native_queue_t** out_queue) {
  *out_queue = NULL;
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      IREEHALMetalQueue* queue = [[IREEHALMetalQueue alloc] init];
      queue->device = (__bridge IREEHALMetalDevice*)device;
      queue->lock = OS_UNFAIR_LOCK_INIT;
      queue->queue = [queue->device->device newMTL4CommandQueue];
      if (!queue->queue) {
        return iree_make_status(IREE_STATUS_INTERNAL, "creating a Metal command queue");
      }
      [queue->queue addResidencySet:queue->device->residencySet];
      *out_queue = (iree_hal_metal_native_queue_t*)CFBridgingRetain(queue);
      return iree_ok_status();
    }
  }
  return iree_status_from_code(IREE_STATUS_UNAVAILABLE);
}

void iree_hal_metal_native_queue_destroy(iree_hal_metal_native_queue_t* queue) {
  if (queue) {
    CFBridgingRelease(queue);
  }
}

API_AVAILABLE(macos(26.0))
static iree_status_t iree_hal_metal_queue_create_transfer_pipelines(IREEHALMetalQueue* queue) {
  static NSString* const names[IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_COUNT] = {
      @"copy_1", @"copy_4", @"copy_16", @"fill_1", @"fill_4", @"fill_16",
  };
  id<MTLDevice> device = queue->device->device;
  NSError* error = nil;
  id<MTLLibrary> library = [device newLibraryWithSource:iree_hal_metal_transfer_source
                                                options:nil
                                                  error:&error];
  if (!library) {
    return iree_make_status(IREE_STATUS_INTERNAL, "compiling Metal transfer kernels: %s",
                            iree_hal_metal_error_string(error));
  }
  id<MTLComputePipelineState> pipelines[IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_COUNT];
  for (int i = 0; i < IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_COUNT; ++i) {
    pipelines[i] =
        [device newComputePipelineStateWithFunction:[library newFunctionWithName:names[i]]
                                              error:&error];
    if (!pipelines[i]) {
      return iree_make_status(IREE_STATUS_INTERNAL, "compiling Metal transfer kernel %s: %s",
                              names[i].UTF8String, iree_hal_metal_error_string(error));
    }
  }
  for (int i = 0; i < IREE_HAL_METAL_NATIVE_TRANSFER_KERNEL_COUNT; ++i) {
    queue->transferPipelines[i] = pipelines[i];
  }
  return iree_ok_status();
}

iree_status_t iree_hal_metal_native_queue_prepare_transfers(
    iree_hal_metal_native_queue_t* base_queue) {
  iree_status_t status = iree_ok_status();
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      IREEHALMetalQueue* queue = (__bridge IREEHALMetalQueue*)base_queue;
      os_unfair_lock_lock(&queue->lock);
      if (!queue->transferPipelines[0]) {
        status = iree_hal_metal_queue_create_transfer_pipelines(queue);
      }
      os_unfair_lock_unlock(&queue->lock);
    }
  }
  return status;
}

iree_status_t iree_hal_metal_native_batch_create(iree_hal_metal_native_queue_t* base_queue,
                                                 iree_hal_metal_native_batch_t** out_batch) {
  *out_batch = NULL;
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      IREEHALMetalBatch* batch = [[IREEHALMetalBatch alloc] init];
      batch->queue = (__bridge IREEHALMetalQueue*)base_queue;
      id<MTLDevice> device = batch->queue->device->device;
      MTL4ArgumentTableDescriptor* descriptor = [[MTL4ArgumentTableDescriptor alloc] init];
      descriptor.maxBufferBindCount = 1;
      NSError* error = nil;
      batch->allocator = [device newCommandAllocator];
      batch->commandBuffer = [device newCommandBuffer];
      batch->argumentTable = [device newArgumentTableWithDescriptor:descriptor error:&error];
      if (!batch->allocator || !batch->commandBuffer || !batch->argumentTable) {
        return iree_make_status(IREE_STATUS_RESOURCE_EXHAUSTED,
                                "creating a Metal command buffer: %s",
                                iree_hal_metal_error_string(error));
      }
      *out_batch = (iree_hal_metal_native_batch_t*)CFBridgingRetain(batch);
      return iree_ok_status();
    }
  }
  return iree_status_from_code(IREE_STATUS_UNAVAILABLE);
}

void iree_hal_metal_native_batch_destroy(iree_hal_metal_native_batch_t* base_batch) {
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      IREEHALMetalBatch* batch = CFBridgingRelease(base_batch);
      if (batch->encoder) {
        [batch->encoder endEncoding];
        [batch->commandBuffer endCommandBuffer];
      }
    }
  }
}

void iree_hal_metal_native_batch_begin(iree_hal_metal_native_batch_t* base_batch,
                                       bool after_earlier_batches) {
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      IREEHALMetalBatch* batch = (__bridge IREEHALMetalBatch*)base_batch;
      [batch->allocator reset];
      [batch->commandBuffer beginCommandBufferWithAllocator:batch->allocator];
      batch->encoder = [batch->commandBuffer computeCommandEncoder];
      [batch->encoder setArgumentTable:batch->argumentTable];
      if (after_earlier_batches) {
        [batch->encoder barrierAfterQueueStages:MTLStageDispatch
                                   beforeStages:MTLStageDispatch
                              visibilityOptions:MTL4VisibilityOptionDevice];
      }
    }
  }
}

void iree_hal_metal_native_batch_barrier(iree_hal_metal_native_batch_t* base_batch) {
  if (@available(macOS 26.0, *)) {
    IREEHALMetalBatch* batch = (__bridge IREEHALMetalBatch*)base_batch;
    [batch->encoder barrierAfterEncoderStages:MTLStageDispatch
                          beforeEncoderStages:MTLStageDispatch
                            visibilityOptions:MTL4VisibilityOptionDevice];
  }
}

void iree_hal_metal_native_batch_dispatch(iree_hal_metal_native_batch_t* base_batch,
                                          iree_hal_metal_native_pipeline_t* pipeline,
                                          uint64_t argument_address,
                                          const uint32_t threadgroup_count[3],
                                          const uint32_t threadgroup_size[3]) {
  if (@available(macOS 26.0, *)) {
    IREEHALMetalBatch* batch = (__bridge IREEHALMetalBatch*)base_batch;
    [batch->argumentTable setAddress:argument_address atIndex:0];
    [batch->encoder setComputePipelineState:(__bridge id<MTLComputePipelineState>)pipeline];
    [batch->encoder dispatchThreadgroups:MTLSizeMake(threadgroup_count[0], threadgroup_count[1],
                                                     threadgroup_count[2])
                   threadsPerThreadgroup:MTLSizeMake(threadgroup_size[0], threadgroup_size[1],
                                                     threadgroup_size[2])];
  }
}

void iree_hal_metal_native_batch_dispatch_indirect(iree_hal_metal_native_batch_t* base_batch,
                                                   iree_hal_metal_native_pipeline_t* pipeline,
                                                   uint64_t argument_address,
                                                   uint64_t count_address,
                                                   const uint32_t threadgroup_size[3]) {
  if (@available(macOS 26.0, *)) {
    IREEHALMetalBatch* batch = (__bridge IREEHALMetalBatch*)base_batch;
    [batch->argumentTable setAddress:argument_address atIndex:0];
    [batch->encoder setComputePipelineState:(__bridge id<MTLComputePipelineState>)pipeline];
    [batch->encoder
        dispatchThreadgroupsWithIndirectBuffer:count_address
                         threadsPerThreadgroup:MTLSizeMake(threadgroup_size[0], threadgroup_size[1],
                                                           threadgroup_size[2])];
  }
}

void iree_hal_metal_native_batch_transfer(iree_hal_metal_native_batch_t* base_batch,
                                          iree_hal_metal_native_transfer_kernel_t kernel,
                                          uint64_t argument_address,
                                          const uint32_t thread_count[3]) {
  if (@available(macOS 26.0, *)) {
    IREEHALMetalBatch* batch = (__bridge IREEHALMetalBatch*)base_batch;
    [batch->argumentTable setAddress:argument_address atIndex:0];
    [batch->encoder setComputePipelineState:batch->queue->transferPipelines[kernel]];
    [batch->encoder dispatchThreads:MTLSizeMake(thread_count[0], thread_count[1], thread_count[2])
              threadsPerThreadgroup:MTLSizeMake(MIN(thread_count[0], 256u), 1, 1)];
  }
}

API_AVAILABLE(macos(26.0))
static iree_status_t iree_hal_metal_commit_status(NSError* error) {
  if (!error) {
    return iree_ok_status();
  }
  iree_status_code_t code = IREE_STATUS_INTERNAL;
  if ([error.domain isEqualToString:MTL4CommandQueueErrorDomain]) {
    if (error.code == MTL4CommandQueueErrorTimeout) {
      code = IREE_STATUS_ABORTED;
    } else if (error.code == MTL4CommandQueueErrorOutOfMemory) {
      code = IREE_STATUS_RESOURCE_EXHAUSTED;
    }
  }
  return iree_make_status(code, "Metal reported a GPU error: %s",
                          iree_hal_metal_error_string(error));
}

void iree_hal_metal_native_batch_commit(iree_hal_metal_native_batch_t* base_batch,
                                        iree_hal_metal_native_batch_callback_t callback,
                                        void* user_data) {
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      IREEHALMetalBatch* batch = (__bridge IREEHALMetalBatch*)base_batch;
      [batch->encoder endEncoding];
      batch->encoder = nil;
      [batch->commandBuffer endCommandBuffer];
      MTL4CommitOptions* options = [[MTL4CommitOptions alloc] init];
      [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        callback(user_data, iree_hal_metal_commit_status(feedback.error));
      }];
      const id<MTL4CommandBuffer> command_buffers[] = {batch->commandBuffer};
      [batch->queue->queue commit:command_buffers count:1 options:options];
    }
  }
}

void iree_hal_metal_native_run_on_worker(void (*fn)(void* user_data), void* user_data) {
  dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), user_data, fn);
}

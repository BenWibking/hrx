// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loom/target/air/test/metal_host.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <string.h>

enum {
  // Metal requires 256-byte alignment for constant address-space bindings.
  LOOM_METAL_ROOT_ALIGNMENT = 256,
  LOOM_METAL_ROOT_ARENA_LENGTH = 16 * 1024 * 1024,
  LOOM_METAL_WAIT_TIMEOUT_MS = 120 * 1000,
};

API_AVAILABLE(macos(26.0))
@interface LoomMetalHost : NSObject {
 @public
  id<MTLDevice> device;
  id<MTL4Compiler> compiler;
  id<MTL4CommandQueue> queue;
  id<MTL4CommandAllocator> commandAllocator;
  id<MTL4CommandBuffer> commandBuffer;
  id<MTL4ComputeCommandEncoder> encoder;
  id<MTL4ArgumentTable> argumentTable;
  id<MTLResidencySet> residencySet;
  id<MTLSharedEvent> completionEvent;
  uint64_t completionValue;
  NSMutableArray<id<MTLBuffer>>* buffers;
  id<MTLBuffer> rootArena;
  NSUInteger rootOffset;
  NSData* description;
}
@end
@implementation LoomMetalHost
@end

API_AVAILABLE(macos(26.0))
@interface LoomMetalLibrary : NSObject {
 @public
  LoomMetalHost* host;
  id<MTLLibrary> library;
}
@end
@implementation LoomMetalLibrary
@end

static iree_status_t loom_metal_status_from_error(iree_status_code_t code, const char* operation,
                                                  NSError* error) {
  return iree_make_status(code, "%s failed: %s", operation,
                          error ? error.description.UTF8String : "no error reported");
}

iree_status_t loom_metal_host_create(iree_allocator_t allocator, loom_metal_host_t** out_host) {
  (void)allocator;
  *out_host = NULL;
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      LoomMetalHost* host = [[LoomMetalHost alloc] init];
      host->device = MTLCreateSystemDefaultDevice();
      if (!host->device) {
        host->device = MTLCopyAllDevices().firstObject;
      }
      if (!host->device || ![host->device supportsFamily:MTLGPUFamilyMetal4]) {
        return iree_make_status(IREE_STATUS_UNAVAILABLE, "no Metal 4 device");
      }
      NSError* error = nil;
      host->compiler = [host->device newCompilerWithDescriptor:[[MTL4CompilerDescriptor alloc] init]
                                                         error:&error];
      if (!host->compiler) {
        return loom_metal_status_from_error(IREE_STATUS_INTERNAL, "MTL4Compiler creation", error);
      }
      host->queue = [host->device newMTL4CommandQueue];
      host->commandAllocator = [host->device newCommandAllocator];
      host->commandBuffer = [host->device newCommandBuffer];
      host->completionEvent = [host->device newSharedEvent];
      MTL4ArgumentTableDescriptor* table = [[MTL4ArgumentTableDescriptor alloc] init];
      table.maxBufferBindCount = 1;
      host->argumentTable = [host->device newArgumentTableWithDescriptor:table error:&error];
      if (!host->argumentTable) {
        return loom_metal_status_from_error(IREE_STATUS_INTERNAL, "argument table creation", error);
      }
      host->residencySet =
          [host->device newResidencySetWithDescriptor:[[MTLResidencySetDescriptor alloc] init]
                                                error:&error];
      if (!host->residencySet) {
        return loom_metal_status_from_error(IREE_STATUS_INTERNAL, "residency set creation", error);
      }
      host->buffers = [NSMutableArray array];
      host->rootArena = [host->device newBufferWithLength:LOOM_METAL_ROOT_ARENA_LENGTH
                                                  options:MTLResourceStorageModeShared];
      if (!host->queue || !host->commandAllocator || !host->commandBuffer ||
          !host->completionEvent || !host->rootArena) {
        return iree_make_status(IREE_STATUS_RESOURCE_EXHAUSTED, "Metal host object creation");
      }
      [host->residencySet addAllocation:host->rootArena];
      [host->residencySet commit];
      [host->queue addResidencySet:host->residencySet];
      NSString* description =
          [NSString stringWithFormat:@"%@, %@", host->device.name,
                                     NSProcessInfo.processInfo.operatingSystemVersionString];
      host->description = [description dataUsingEncoding:NSUTF8StringEncoding];
      *out_host = (loom_metal_host_t*)CFBridgingRetain(host);
      return iree_ok_status();
    }
  }
  return iree_make_status(IREE_STATUS_UNAVAILABLE, "Metal 4 requires macOS 26");
}

void loom_metal_host_destroy(loom_metal_host_t* host) {
  if (host) {
    CFBridgingRelease(host);
  }
}

API_AVAILABLE(macos(26.0))
static LoomMetalHost* loom_metal_host_cast(const loom_metal_host_t* host) {
  return (__bridge LoomMetalHost*)host;
}

iree_string_view_t loom_metal_host_description(const loom_metal_host_t* base_host) {
  if (@available(macOS 26.0, *)) {
    NSData* description = loom_metal_host_cast(base_host)->description;
    return iree_make_string_view(description.bytes, description.length);
  }
  return iree_string_view_empty();
}

iree_status_t loom_metal_host_allocate(loom_metal_host_t* base_host, iree_host_size_t byte_length,
                                       loom_metal_buffer_t* out_buffer) {
  *out_buffer = (loom_metal_buffer_t){0};
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      LoomMetalHost* host = loom_metal_host_cast(base_host);
      id<MTLBuffer> buffer = [host->device newBufferWithLength:iree_max(byte_length, 16)
                                                       options:MTLResourceStorageModeShared];
      if (!buffer) {
        return iree_make_status(IREE_STATUS_RESOURCE_EXHAUSTED, "allocating %zu bytes",
                                (size_t)byte_length);
      }
      [host->buffers addObject:buffer];
      [host->residencySet addAllocation:buffer];
      [host->residencySet commit];
      *out_buffer = (loom_metal_buffer_t){
          .contents = buffer.contents,
          .device_address = buffer.gpuAddress,
          .byte_length = byte_length,
      };
      return iree_ok_status();
    }
  }
  return iree_make_status(IREE_STATUS_UNAVAILABLE);
}

API_AVAILABLE(macos(26.0))
static loom_metal_library_t* loom_metal_library_wrap(LoomMetalHost* host, id<MTLLibrary> library) {
  LoomMetalLibrary* wrapper = [[LoomMetalLibrary alloc] init];
  wrapper->host = host;
  wrapper->library = library;
  return (loom_metal_library_t*)CFBridgingRetain(wrapper);
}

iree_status_t loom_metal_library_create(loom_metal_host_t* base_host,
                                        iree_const_byte_span_t metallib,
                                        loom_metal_library_t** out_library) {
  *out_library = NULL;
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      LoomMetalHost* host = loom_metal_host_cast(base_host);
      dispatch_data_t data = dispatch_data_create(metallib.data, metallib.data_length, nil,
                                                  DISPATCH_DATA_DESTRUCTOR_DEFAULT);
      NSError* error = nil;
      id<MTLLibrary> library = [host->device newLibraryWithData:data error:&error];
      if (!library) {
        return loom_metal_status_from_error(IREE_STATUS_INVALID_ARGUMENT, "metallib load", error);
      }
      *out_library = loom_metal_library_wrap(host, library);
      return iree_ok_status();
    }
  }
  return iree_make_status(IREE_STATUS_UNAVAILABLE);
}

iree_status_t loom_metal_library_create_from_source(loom_metal_host_t* base_host,
                                                    iree_string_view_t source,
                                                    loom_metal_library_t** out_library) {
  *out_library = NULL;
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      LoomMetalHost* host = loom_metal_host_cast(base_host);
      NSString* text = [[NSString alloc] initWithBytes:source.data
                                                length:source.size
                                              encoding:NSUTF8StringEncoding];
      NSError* error = nil;
      id<MTLLibrary> library = [host->device newLibraryWithSource:text options:nil error:&error];
      if (!library) {
        return loom_metal_status_from_error(IREE_STATUS_INVALID_ARGUMENT, "MSL compile", error);
      }
      *out_library = loom_metal_library_wrap(host, library);
      return iree_ok_status();
    }
  }
  return iree_make_status(IREE_STATUS_UNAVAILABLE);
}

void loom_metal_library_destroy(loom_metal_library_t* library) {
  if (library) {
    CFBridgingRelease(library);
  }
}

iree_status_t loom_metal_pipeline_create(loom_metal_library_t* base_library,
                                         iree_string_view_t name,
                                         const uint32_t threadgroup_size[3],
                                         loom_metal_pipeline_t** out_pipeline) {
  *out_pipeline = NULL;
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      LoomMetalLibrary* library = (__bridge LoomMetalLibrary*)base_library;
      MTL4LibraryFunctionDescriptor* function = [[MTL4LibraryFunctionDescriptor alloc] init];
      function.library = library->library;
      function.name = [[NSString alloc] initWithBytes:name.data
                                               length:name.size
                                             encoding:NSUTF8StringEncoding];
      // Metal aborts the process when asked to compile an unknown function.
      if (![library->library.functionNames containsObject:function.name]) {
        return iree_make_status(IREE_STATUS_NOT_FOUND, "library does not export '%.*s'",
                                (int)name.size, name.data);
      }
      MTL4ComputePipelineDescriptor* descriptor = [[MTL4ComputePipelineDescriptor alloc] init];
      descriptor.computeFunctionDescriptor = function;
      descriptor.requiredThreadsPerThreadgroup =
          MTLSizeMake(threadgroup_size[0], threadgroup_size[1], threadgroup_size[2]);
      NSError* error = nil;
      id<MTLComputePipelineState> pipeline =
          [library->host->compiler newComputePipelineStateWithDescriptor:descriptor
                                                     compilerTaskOptions:nil
                                                                   error:&error];
      if (!pipeline) {
        return loom_metal_status_from_error(IREE_STATUS_INTERNAL, "pipeline creation", error);
      }
      *out_pipeline = (loom_metal_pipeline_t*)CFBridgingRetain(pipeline);
      return iree_ok_status();
    }
  }
  return iree_make_status(IREE_STATUS_UNAVAILABLE);
}

void loom_metal_pipeline_destroy(loom_metal_pipeline_t* pipeline) {
  if (pipeline) {
    CFBridgingRelease(pipeline);
  }
}

loom_metal_pipeline_info_t loom_metal_pipeline_info(const loom_metal_pipeline_t* base_pipeline) {
  if (@available(macOS 26.0, *)) {
    id<MTLComputePipelineState> pipeline = (__bridge id<MTLComputePipelineState>)base_pipeline;
    const MTLSize required = pipeline.requiredThreadsPerThreadgroup;
    return (loom_metal_pipeline_info_t){
        .simdgroup_width = (uint32_t)pipeline.threadExecutionWidth,
        .max_total_threads_per_threadgroup = (uint32_t)pipeline.maxTotalThreadsPerThreadgroup,
        .static_threadgroup_memory_length = (uint32_t)pipeline.staticThreadgroupMemoryLength,
        .required_threadgroup_size = {(uint32_t)required.width, (uint32_t)required.height,
                                      (uint32_t)required.depth},
    };
  }
  return (loom_metal_pipeline_info_t){0};
}

iree_status_t loom_metal_host_begin(loom_metal_host_t* base_host) {
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      LoomMetalHost* host = loom_metal_host_cast(base_host);
      [host->commandAllocator reset];
      [host->commandBuffer beginCommandBufferWithAllocator:host->commandAllocator];
      host->encoder = [host->commandBuffer computeCommandEncoder];
      [host->encoder setArgumentTable:host->argumentTable];
      host->rootOffset = 0;
      return iree_ok_status();
    }
  }
  return iree_make_status(IREE_STATUS_UNAVAILABLE);
}

iree_status_t loom_metal_host_dispatch(loom_metal_host_t* base_host,
                                       const loom_metal_pipeline_t* pipeline,
                                       iree_const_byte_span_t root,
                                       const uint32_t threadgroup_count[3],
                                       const uint32_t threadgroup_size[3]) {
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      LoomMetalHost* host = loom_metal_host_cast(base_host);
      if (host->rootOffset + root.data_length > host->rootArena.length) {
        return iree_make_status(IREE_STATUS_RESOURCE_EXHAUSTED,
                                "batch argument blocks exceed the root arena");
      }
      memcpy((uint8_t*)host->rootArena.contents + host->rootOffset, root.data, root.data_length);
      [host->argumentTable setAddress:host->rootArena.gpuAddress + host->rootOffset atIndex:0];
      host->rootOffset += iree_host_align(root.data_length, LOOM_METAL_ROOT_ALIGNMENT);
      [host->encoder setComputePipelineState:(__bridge id<MTLComputePipelineState>)pipeline];
      [host->encoder dispatchThreadgroups:MTLSizeMake(threadgroup_count[0], threadgroup_count[1],
                                                      threadgroup_count[2])
                    threadsPerThreadgroup:MTLSizeMake(threadgroup_size[0], threadgroup_size[1],
                                                      threadgroup_size[2])];
      return iree_ok_status();
    }
  }
  return iree_make_status(IREE_STATUS_UNAVAILABLE);
}

void loom_metal_host_barrier(loom_metal_host_t* base_host) {
  if (@available(macOS 26.0, *)) {
    LoomMetalHost* host = loom_metal_host_cast(base_host);
    [host->encoder barrierAfterEncoderStages:MTLStageDispatch
                         beforeEncoderStages:MTLStageDispatch
                           visibilityOptions:MTL4VisibilityOptionDevice];
  }
}

iree_status_t loom_metal_host_submit_and_wait(loom_metal_host_t* base_host,
                                              double* out_gpu_seconds) {
  if (out_gpu_seconds) {
    *out_gpu_seconds = 0.0;
  }
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      LoomMetalHost* host = loom_metal_host_cast(base_host);
      [host->encoder endEncoding];
      host->encoder = nil;
      [host->commandBuffer endCommandBuffer];

      __block NSError* commit_error = nil;
      __block double gpu_seconds = 0.0;
      dispatch_semaphore_t feedback = dispatch_semaphore_create(0);
      MTL4CommitOptions* options = [[MTL4CommitOptions alloc] init];
      [options addFeedbackHandler:^(id<MTL4CommitFeedback> commit) {
        commit_error = commit.error;
        gpu_seconds = commit.GPUEndTime - commit.GPUStartTime;
        dispatch_semaphore_signal(feedback);
      }];
      id<MTL4CommandBuffer> command_buffers[] = {host->commandBuffer};
      [host->queue commit:command_buffers count:1 options:options];
      const uint64_t value = ++host->completionValue;
      [host->queue signalEvent:host->completionEvent value:value];
      if (![host->completionEvent waitUntilSignaledValue:value
                                               timeoutMS:LOOM_METAL_WAIT_TIMEOUT_MS]) {
        return iree_make_status(IREE_STATUS_DEADLINE_EXCEEDED, "GPU work did not complete");
      }
      dispatch_semaphore_wait(feedback, DISPATCH_TIME_FOREVER);
      if (commit_error) {
        return loom_metal_status_from_error(IREE_STATUS_INTERNAL, "GPU execution", commit_error);
      }
      if (out_gpu_seconds) {
        *out_gpu_seconds = gpu_seconds;
      }
      return iree_ok_status();
    }
  }
  return iree_make_status(IREE_STATUS_UNAVAILABLE);
}

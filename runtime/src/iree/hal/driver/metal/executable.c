// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/executable.h"

#include "iree/hal/driver/metal/image/image.h"

typedef struct iree_hal_metal_executable_kernel_t {
  // Reflection data. The name points into the executable's own storage.
  iree_hal_executable_function_info_t info;
  // Argument block layout with |info.parameter_count| entries.
  const iree_hal_metal_image_parameter_t* parameters;
  // Length of the argument block.
  uint32_t argument_byte_length;
  // Owned pipeline.
  iree_hal_metal_native_pipeline_t* pipeline;
} iree_hal_metal_executable_kernel_t;

typedef struct iree_hal_metal_executable_t {
  // Common executable state.
  iree_hal_executable_t base;
  // Allocator of this object.
  iree_allocator_t host_allocator;
  // Owned storage of all kernel parameters. The library and kernel names it
  // refers to are gone once loading returns.
  iree_hal_metal_image_t* image;
  // Number of |kernels|.
  uint32_t kernel_count;
  // Kernels in image order, followed by their names.
  iree_hal_metal_executable_kernel_t kernels[];
} iree_hal_metal_executable_t;

static const iree_hal_executable_vtable_t iree_hal_metal_executable_vtable;

static iree_hal_metal_executable_t* iree_hal_metal_executable_cast(
    iree_hal_executable_t* base_value) {
  IREE_HAL_ASSERT_TYPE(base_value, &iree_hal_metal_executable_vtable);
  return (iree_hal_metal_executable_t*)base_value;
}

// Describes |kernel| in HAL terms. The dispatch constant table holds its
// constants in order without padding.
static iree_hal_executable_function_info_t iree_hal_metal_kernel_info(
    const iree_hal_metal_image_kernel_t* kernel, iree_string_view_t name) {
  iree_hal_executable_function_info_t info = {
      .name = name,
      .parameter_count = (uint16_t)kernel->parameter_count,
      .workgroup_size =
          {
              kernel->threadgroup_size[0],
              kernel->threadgroup_size[1],
              kernel->threadgroup_size[2],
          },
  };
  for (uint32_t i = 0; i < kernel->parameter_count; ++i) {
    if (kernel->parameters[i].kind ==
        IREE_HAL_METAL_IMAGE_PARAMETER_KIND_BINDING) {
      ++info.binding_count;
    } else {
      info.constant_byte_length += kernel->parameters[i].byte_length;
    }
  }
  return info;
}

// Allocates an executable for |image| without pipelines. The caller keeps
// ownership of |image| on failure.
static iree_status_t iree_hal_metal_executable_allocate(
    const iree_hal_queue_family_t* queue_family, iree_hal_metal_image_t* image,
    iree_allocator_t host_allocator,
    iree_hal_metal_executable_t** out_executable) {
  iree_host_size_t names_length = 0;
  for (uint32_t i = 0; i < image->kernel_count; ++i) {
    names_length += image->kernels[i].name.size;
  }
  iree_hal_metal_executable_t* executable = NULL;
  iree_host_size_t names_offset = 0;
  iree_host_size_t total_size = 0;
  IREE_RETURN_IF_ERROR(IREE_STRUCT_LAYOUT(
      sizeof(*executable), &total_size,
      IREE_STRUCT_FIELD_FAM(image->kernel_count,
                            iree_hal_metal_executable_kernel_t),
      IREE_STRUCT_FIELD(names_length, char, &names_offset)));
  IREE_RETURN_IF_ERROR(
      iree_allocator_malloc(host_allocator, total_size, (void**)&executable));
  memset(executable, 0, total_size);
  iree_hal_executable_initialize(
      queue_family, &iree_hal_metal_executable_vtable, &executable->base);
  executable->host_allocator = host_allocator;
  executable->image = image;
  executable->kernel_count = image->kernel_count;
  char* names = (char*)executable + names_offset;
  for (uint32_t i = 0; i < image->kernel_count; ++i) {
    const iree_hal_metal_image_kernel_t* kernel = &image->kernels[i];
    iree_string_view_t name = iree_string_view_empty();
    names += iree_string_view_append_to_buffer(kernel->name, &name, names);
    executable->kernels[i].info = iree_hal_metal_kernel_info(kernel, name);
    executable->kernels[i].parameters = kernel->parameters;
    executable->kernels[i].argument_byte_length = kernel->argument_byte_length;
  }
  *out_executable = executable;
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_executable_create_pipelines(
    iree_hal_metal_native_device_t* native_device,
    iree_hal_metal_executable_t* executable) {
  const iree_host_size_t count = executable->kernel_count;
  iree_hal_metal_native_pipeline_params_t* params = NULL;
  iree_hal_metal_native_pipeline_t** pipelines = NULL;
  iree_status_t status = iree_allocator_malloc_array(
      executable->host_allocator, count, sizeof(*params), (void**)&params);
  if (iree_status_is_ok(status)) {
    status =
        iree_allocator_malloc_array(executable->host_allocator, count,
                                    sizeof(*pipelines), (void**)&pipelines);
  }
  if (iree_status_is_ok(status)) {
    for (iree_host_size_t i = 0; i < count; ++i) {
      const iree_hal_executable_function_info_t* info =
          &executable->kernels[i].info;
      params[i].name = info->name;
      memcpy(params[i].threadgroup_size, info->workgroup_size,
             sizeof(params[i].threadgroup_size));
    }
    status = iree_hal_metal_native_pipelines_create(
        native_device, executable->image->library, count, params, pipelines);
  }
  if (iree_status_is_ok(status)) {
    for (iree_host_size_t i = 0; i < count; ++i) {
      iree_hal_metal_executable_kernel_t* kernel = &executable->kernels[i];
      const iree_hal_metal_native_pipeline_info_t native_info =
          iree_hal_metal_native_pipeline_info(pipelines[i]);
      kernel->pipeline = pipelines[i];
      kernel->info.maximum_workgroup_invocations =
          native_info.maximum_total_threads;
      kernel->info.resource_usage.provided_flags =
          IREE_HAL_EXECUTABLE_FUNCTION_RESOURCE_FLAG_WORKGROUP_LOCAL_MEMORY;
      kernel->info.resource_usage.fixed_workgroup_local_memory_size =
          native_info.threadgroup_memory_length;
    }
  }
  iree_allocator_free(executable->host_allocator, pipelines);
  iree_allocator_free(executable->host_allocator, params);
  return status;
}

iree_status_t iree_hal_metal_executable_create(
    iree_hal_metal_native_device_t* native_device, uint32_t gpu_family,
    const iree_hal_queue_family_t* queue_family,
    const iree_hal_executable_load_params_t* load_params,
    iree_allocator_t host_allocator, iree_hal_executable_t** out_executable) {
  if (load_params->constant_count) {
    return iree_make_status(
        IREE_STATUS_UNIMPLEMENTED,
        "Metal executables have no specialization constants");
  }
  IREE_TRACE_ZONE_BEGIN(z0);
  iree_hal_metal_image_t* image = NULL;
  IREE_RETURN_AND_END_ZONE_IF_ERROR(
      z0, iree_hal_metal_image_parse(load_params->executable_data,
                                     host_allocator, &image));
  iree_status_t status = iree_ok_status();
  if (image->minimum_gpu_family > gpu_family) {
    status = iree_make_status(
        IREE_STATUS_INCOMPATIBLE,
        "executable needs Apple GPU family %u; the device has family %u",
        image->minimum_gpu_family, gpu_family);
  }
  iree_hal_metal_executable_t* executable = NULL;
  if (iree_status_is_ok(status)) {
    status = iree_hal_metal_executable_allocate(queue_family, image,
                                                host_allocator, &executable);
  }
  if (!executable) {
    iree_allocator_free(host_allocator, image);
  }
  if (iree_status_is_ok(status)) {
    status =
        iree_hal_metal_executable_create_pipelines(native_device, executable);
  }
  if (iree_status_is_ok(status)) {
    *out_executable = &executable->base;
  } else if (executable) {
    iree_hal_executable_release(&executable->base);
  }
  IREE_TRACE_ZONE_END(z0);
  return status;
}

static void iree_hal_metal_executable_destroy(
    iree_hal_executable_t* base_executable) {
  iree_hal_metal_executable_t* executable =
      iree_hal_metal_executable_cast(base_executable);
  iree_allocator_t host_allocator = executable->host_allocator;
  for (uint32_t i = 0; i < executable->kernel_count; ++i) {
    iree_hal_metal_native_pipeline_release(executable->kernels[i].pipeline);
  }
  iree_allocator_free(host_allocator, executable->image);
  iree_allocator_free(host_allocator, executable);
}

static iree_status_t iree_hal_metal_executable_lookup_kernel(
    iree_hal_executable_t* base_executable,
    iree_hal_executable_function_t function,
    const iree_hal_metal_executable_kernel_t** out_kernel) {
  iree_hal_metal_executable_t* executable =
      iree_hal_metal_executable_cast(base_executable);
  if (!iree_hal_executable_function_is_index_in_range(
          function, executable->kernel_count)) {
    return iree_make_status(IREE_STATUS_OUT_OF_RANGE,
                            "function %" PRIu64
                            " is out of range; the executable has %u",
                            function.value, executable->kernel_count);
  }
  *out_kernel =
      &executable->kernels[iree_hal_executable_function_index(function)];
  return iree_ok_status();
}

iree_status_t iree_hal_metal_executable_lookup_dispatch_target(
    iree_hal_executable_t* executable, iree_hal_executable_function_t function,
    iree_hal_metal_dispatch_target_t* out_target) {
  const iree_hal_metal_executable_kernel_t* kernel = NULL;
  IREE_RETURN_IF_ERROR(
      iree_hal_metal_executable_lookup_kernel(executable, function, &kernel));
  *out_target = (iree_hal_metal_dispatch_target_t){
      .pipeline = kernel->pipeline,
      .threadgroup_size = kernel->info.workgroup_size,
      .argument_byte_length = kernel->argument_byte_length,
      .constant_byte_length = kernel->info.constant_byte_length,
      .binding_count = kernel->info.binding_count,
      .parameter_count = kernel->info.parameter_count,
      .parameters = kernel->parameters,
  };
  return iree_ok_status();
}

static iree_host_size_t iree_hal_metal_executable_function_count(
    iree_hal_executable_t* base_executable) {
  return iree_hal_metal_executable_cast(base_executable)->kernel_count;
}

static iree_status_t iree_hal_metal_executable_function_info(
    iree_hal_executable_t* base_executable,
    iree_hal_executable_function_t function,
    iree_hal_executable_function_info_t* out_info) {
  const iree_hal_metal_executable_kernel_t* kernel = NULL;
  IREE_RETURN_IF_ERROR(iree_hal_metal_executable_lookup_kernel(
      base_executable, function, &kernel));
  *out_info = kernel->info;
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_executable_function_parameters(
    iree_hal_executable_t* base_executable,
    iree_hal_executable_function_t function, iree_host_size_t capacity,
    iree_hal_executable_function_parameter_t* out_parameters) {
  const iree_hal_metal_executable_kernel_t* kernel = NULL;
  IREE_RETURN_IF_ERROR(iree_hal_metal_executable_lookup_kernel(
      base_executable, function, &kernel));
  uint16_t binding_ordinal = 0;
  uint16_t constant_offset = 0;
  const iree_host_size_t count =
      iree_min(capacity, kernel->info.parameter_count);
  for (iree_host_size_t i = 0; i < count; ++i) {
    const iree_hal_metal_image_parameter_t* source = &kernel->parameters[i];
    iree_hal_executable_function_parameter_t target = {
        .flags = IREE_HAL_EXECUTABLE_FUNCTION_PARAMETER_FLAG_NATIVE_ABI_OFFSET,
        .size = source->byte_length,
        .native_abi_offset = (uint16_t)source->byte_offset,
    };
    if (source->kind == IREE_HAL_METAL_IMAGE_PARAMETER_KIND_BINDING) {
      target.type = IREE_HAL_EXECUTABLE_FUNCTION_PARAMETER_TYPE_BINDING;
      target.offset = binding_ordinal++;
    } else {
      target.type = IREE_HAL_EXECUTABLE_FUNCTION_PARAMETER_TYPE_CONSTANT;
      target.offset = constant_offset;
      constant_offset += source->byte_length;
    }
    out_parameters[i] = target;
  }
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_executable_lookup_function_by_name(
    iree_hal_executable_t* base_executable, iree_string_view_t name,
    iree_hal_executable_function_t* out_function) {
  iree_hal_metal_executable_t* executable =
      iree_hal_metal_executable_cast(base_executable);
  for (uint32_t i = 0; i < executable->kernel_count; ++i) {
    if (iree_string_view_equal(executable->kernels[i].info.name, name)) {
      *out_function = iree_hal_executable_function_from_index(i);
      return iree_ok_status();
    }
  }
  return iree_make_status(IREE_STATUS_NOT_FOUND,
                          "executable has no function '%.*s'", (int)name.size,
                          name.data);
}

// The image format has no globals.
static iree_status_t iree_hal_metal_executable_try_lookup_global_by_name(
    iree_hal_executable_t* base_executable, iree_string_view_t name,
    bool* out_found, iree_hal_executable_global_t* out_global) {
  *out_found = false;
  *out_global = iree_hal_executable_global_invalid();
  return iree_ok_status();
}

static iree_status_t iree_hal_metal_executable_global_info(
    iree_hal_executable_t* base_executable, iree_hal_executable_global_t global,
    iree_hal_executable_global_info_t* out_info) {
  return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                          "Metal executables have no globals");
}

static iree_status_t iree_hal_metal_executable_global_buffer(
    iree_hal_executable_t* base_executable, iree_hal_executable_global_t global,
    iree_hal_buffer_t** out_buffer) {
  return iree_make_status(IREE_STATUS_INVALID_ARGUMENT,
                          "Metal executables have no globals");
}

static const iree_hal_executable_vtable_t iree_hal_metal_executable_vtable = {
    .destroy = iree_hal_metal_executable_destroy,
    .function_count = iree_hal_metal_executable_function_count,
    .function_info = iree_hal_metal_executable_function_info,
    .function_parameters = iree_hal_metal_executable_function_parameters,
    .lookup_function_by_name =
        iree_hal_metal_executable_lookup_function_by_name,
    .try_lookup_global_by_name =
        iree_hal_metal_executable_try_lookup_global_by_name,
    .global_info = iree_hal_metal_executable_global_info,
    .global_buffer = iree_hal_metal_executable_global_buffer,
};

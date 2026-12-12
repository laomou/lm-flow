// Vulkan adapter exception-safety regressions for #256/#258/#259/#260/#261.
//
// GNU ld --wrap injects failures at exact Vulkan calls. A scoped global
// operator new override injects host allocation failures without adding
// production test hooks.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include "lmflow/vulkan.hpp"
#include "scale_spv.h"

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__,  \
                   #condition);                                                \
      return EXIT_FAILURE;                                                     \
    }                                                                          \
  } while (false)

namespace {

enum class FailPoint {
  kNone,
  kShaderModule,
  kDescriptorLayout,
  kPipelineLayout,
  kPipeline,
  kDescriptorSet,
  kBufferCreate,
  kMemoryAllocate,
  kBindBuffer,
  kFlush,
  kInvalidate,
  kBeginCommand,
  kEndCommand,
  kSubmit,
};

thread_local FailPoint g_fail = FailPoint::kNone;
thread_local bool g_fail_wait = false;
thread_local long long g_alloc_fail_countdown = -1;
thread_local long long g_alloc_fail_burst = 0;
thread_local bool g_count_allocations = false;
thread_local size_t g_allocation_count = 0;

struct Counts {
  int shader_create = 0;
  int shader_destroy = 0;
  int descriptor_layout_create = 0;
  int descriptor_layout_destroy = 0;
  int pipeline_layout_create = 0;
  int pipeline_layout_destroy = 0;
  int pipeline_create = 0;
  int pipeline_destroy = 0;
  int command_alloc = 0;
  int command_free = 0;
  int descriptor_alloc = 0;
  int descriptor_free = 0;
  int buffer_create = 0;
  int buffer_destroy = 0;
  int memory_alloc = 0;
  int memory_free = 0;
  int map = 0;
  int unmap = 0;
  int flush = 0;
  int invalidate = 0;
  int begin = 0;
  int end = 0;
  int submit = 0;
  int wait = 0;
};

Counts g_counts;

void ResetCounts() { g_counts = Counts{}; }

struct ScaleParams {
  float factor;
  uint32_t count;
};

std::string UniqueEntry(const char *suffix) {
  std::string entry("main");
  entry.push_back('\0');
  entry += suffix;
  return entry;
}

template <typename F> bool Throws(F &&fn) {
  try {
    fn();
  } catch (...) {
    return true;
  }
  return false;
}

} // namespace

void *operator new(std::size_t size) {
  if (g_alloc_fail_burst > 0) {
    --g_alloc_fail_burst;
    throw std::bad_alloc();
  }
  if (g_alloc_fail_countdown == 0) {
    g_alloc_fail_countdown = -1;
    throw std::bad_alloc();
  }
  if (g_alloc_fail_countdown > 0)
    --g_alloc_fail_countdown;
  if (g_count_allocations)
    ++g_allocation_count;
  if (void *ptr = std::malloc(size == 0 ? 1 : size))
    return ptr;
  throw std::bad_alloc();
}

void *operator new[](std::size_t size) { return ::operator new(size); }

void operator delete(void *ptr) noexcept { std::free(ptr); }
void operator delete[](void *ptr) noexcept { std::free(ptr); }
void operator delete(void *ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void *ptr, std::size_t) noexcept { std::free(ptr); }

extern "C" {

VKAPI_ATTR VkResult VKAPI_CALL __real_vkCreateShaderModule(
    VkDevice device, const VkShaderModuleCreateInfo *create_info,
    const VkAllocationCallbacks *allocator, VkShaderModule *shader_module);
VKAPI_ATTR void VKAPI_CALL
__real_vkDestroyShaderModule(VkDevice device, VkShaderModule shader_module,
                             const VkAllocationCallbacks *allocator);
VKAPI_ATTR VkResult VKAPI_CALL __real_vkCreateDescriptorSetLayout(
    VkDevice device, const VkDescriptorSetLayoutCreateInfo *create_info,
    const VkAllocationCallbacks *allocator, VkDescriptorSetLayout *set_layout);
VKAPI_ATTR void VKAPI_CALL __real_vkDestroyDescriptorSetLayout(
    VkDevice device, VkDescriptorSetLayout set_layout,
    const VkAllocationCallbacks *allocator);
VKAPI_ATTR VkResult VKAPI_CALL __real_vkCreatePipelineLayout(
    VkDevice device, const VkPipelineLayoutCreateInfo *create_info,
    const VkAllocationCallbacks *allocator, VkPipelineLayout *pipeline_layout);
VKAPI_ATTR void VKAPI_CALL __real_vkDestroyPipelineLayout(
    VkDevice device, VkPipelineLayout pipeline_layout,
    const VkAllocationCallbacks *allocator);
VKAPI_ATTR VkResult VKAPI_CALL __real_vkCreateComputePipelines(
    VkDevice device, VkPipelineCache pipeline_cache, uint32_t create_info_count,
    const VkComputePipelineCreateInfo *create_infos,
    const VkAllocationCallbacks *allocator, VkPipeline *pipelines);
VKAPI_ATTR void VKAPI_CALL
__real_vkDestroyPipeline(VkDevice device, VkPipeline pipeline,
                         const VkAllocationCallbacks *allocator);
VKAPI_ATTR VkResult VKAPI_CALL __real_vkAllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo *allocate_info,
    VkCommandBuffer *command_buffers);
VKAPI_ATTR void VKAPI_CALL __real_vkFreeCommandBuffers(
    VkDevice device, VkCommandPool command_pool, uint32_t command_buffer_count,
    const VkCommandBuffer *command_buffers);
VKAPI_ATTR VkResult VKAPI_CALL __real_vkAllocateDescriptorSets(
    VkDevice device, const VkDescriptorSetAllocateInfo *allocate_info,
    VkDescriptorSet *descriptor_sets);
VKAPI_ATTR void VKAPI_CALL __real_vkFreeDescriptorSets(
    VkDevice device, VkDescriptorPool descriptor_pool,
    uint32_t descriptor_set_count, const VkDescriptorSet *descriptor_sets);
VKAPI_ATTR VkResult VKAPI_CALL
__real_vkCreateBuffer(VkDevice device, const VkBufferCreateInfo *create_info,
                      const VkAllocationCallbacks *allocator, VkBuffer *buffer);
VKAPI_ATTR void VKAPI_CALL __real_vkDestroyBuffer(
    VkDevice device, VkBuffer buffer, const VkAllocationCallbacks *allocator);
VKAPI_ATTR VkResult VKAPI_CALL __real_vkAllocateMemory(
    VkDevice device, const VkMemoryAllocateInfo *allocate_info,
    const VkAllocationCallbacks *allocator, VkDeviceMemory *memory);
VKAPI_ATTR void VKAPI_CALL
__real_vkFreeMemory(VkDevice device, VkDeviceMemory memory,
                    const VkAllocationCallbacks *allocator);
VKAPI_ATTR VkResult VKAPI_CALL
__real_vkBindBufferMemory(VkDevice device, VkBuffer buffer,
                          VkDeviceMemory memory, VkDeviceSize memory_offset);
VKAPI_ATTR VkResult VKAPI_CALL
__real_vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
                   VkDeviceSize size, VkMemoryMapFlags flags, void **data);
VKAPI_ATTR void VKAPI_CALL __real_vkUnmapMemory(VkDevice device,
                                                VkDeviceMemory memory);
VKAPI_ATTR VkResult VKAPI_CALL
__real_vkFlushMappedMemoryRanges(VkDevice device, uint32_t memory_range_count,
                                 const VkMappedMemoryRange *memory_ranges);
VKAPI_ATTR VkResult VKAPI_CALL __real_vkInvalidateMappedMemoryRanges(
    VkDevice device, uint32_t memory_range_count,
    const VkMappedMemoryRange *memory_ranges);
VKAPI_ATTR VkResult VKAPI_CALL __real_vkBeginCommandBuffer(
    VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo *begin_info);
VKAPI_ATTR VkResult VKAPI_CALL
__real_vkEndCommandBuffer(VkCommandBuffer command_buffer);
VKAPI_ATTR VkResult VKAPI_CALL __real_vkQueueSubmit(VkQueue queue,
                                                    uint32_t submit_count,
                                                    const VkSubmitInfo *submits,
                                                    VkFence fence);
VKAPI_ATTR VkResult VKAPI_CALL __real_vkWaitSemaphores(
    VkDevice device, const VkSemaphoreWaitInfo *wait_info, uint64_t timeout);

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateShaderModule(
    VkDevice device, const VkShaderModuleCreateInfo *create_info,
    const VkAllocationCallbacks *allocator, VkShaderModule *shader_module) {
  if (g_fail == FailPoint::kShaderModule)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  const VkResult result = __real_vkCreateShaderModule(device, create_info,
                                                      allocator, shader_module);
  if (result == VK_SUCCESS)
    ++g_counts.shader_create;
  return result;
}

VKAPI_ATTR void VKAPI_CALL
__wrap_vkDestroyShaderModule(VkDevice device, VkShaderModule shader_module,
                             const VkAllocationCallbacks *allocator) {
  if (shader_module)
    ++g_counts.shader_destroy;
  __real_vkDestroyShaderModule(device, shader_module, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateDescriptorSetLayout(
    VkDevice device, const VkDescriptorSetLayoutCreateInfo *create_info,
    const VkAllocationCallbacks *allocator, VkDescriptorSetLayout *set_layout) {
  if (g_fail == FailPoint::kDescriptorLayout)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  const VkResult result = __real_vkCreateDescriptorSetLayout(
      device, create_info, allocator, set_layout);
  if (result == VK_SUCCESS)
    ++g_counts.descriptor_layout_create;
  return result;
}

VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyDescriptorSetLayout(
    VkDevice device, VkDescriptorSetLayout set_layout,
    const VkAllocationCallbacks *allocator) {
  if (set_layout)
    ++g_counts.descriptor_layout_destroy;
  __real_vkDestroyDescriptorSetLayout(device, set_layout, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreatePipelineLayout(
    VkDevice device, const VkPipelineLayoutCreateInfo *create_info,
    const VkAllocationCallbacks *allocator, VkPipelineLayout *pipeline_layout) {
  if (g_fail == FailPoint::kPipelineLayout)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  const VkResult result = __real_vkCreatePipelineLayout(
      device, create_info, allocator, pipeline_layout);
  if (result == VK_SUCCESS)
    ++g_counts.pipeline_layout_create;
  return result;
}

VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyPipelineLayout(
    VkDevice device, VkPipelineLayout pipeline_layout,
    const VkAllocationCallbacks *allocator) {
  if (pipeline_layout)
    ++g_counts.pipeline_layout_destroy;
  __real_vkDestroyPipelineLayout(device, pipeline_layout, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateComputePipelines(
    VkDevice device, VkPipelineCache pipeline_cache, uint32_t create_info_count,
    const VkComputePipelineCreateInfo *create_infos,
    const VkAllocationCallbacks *allocator, VkPipeline *pipelines) {
  if (g_fail == FailPoint::kPipeline)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  const VkResult result =
      __real_vkCreateComputePipelines(device, pipeline_cache, create_info_count,
                                      create_infos, allocator, pipelines);
  if (result == VK_SUCCESS)
    g_counts.pipeline_create += static_cast<int>(create_info_count);
  return result;
}

VKAPI_ATTR void VKAPI_CALL
__wrap_vkDestroyPipeline(VkDevice device, VkPipeline pipeline,
                         const VkAllocationCallbacks *allocator) {
  if (pipeline)
    ++g_counts.pipeline_destroy;
  __real_vkDestroyPipeline(device, pipeline, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo *allocate_info,
    VkCommandBuffer *command_buffers) {
  if (g_fail == FailPoint::kNone) {
    const VkResult result =
        __real_vkAllocateCommandBuffers(device, allocate_info, command_buffers);
    if (result == VK_SUCCESS)
      g_counts.command_alloc +=
          static_cast<int>(allocate_info->commandBufferCount);
    return result;
  }
  // DescriptorSet failure happens after command allocation, so command
  // allocation must succeed.
  const VkResult result =
      __real_vkAllocateCommandBuffers(device, allocate_info, command_buffers);
  if (result == VK_SUCCESS)
    g_counts.command_alloc +=
        static_cast<int>(allocate_info->commandBufferCount);
  return result;
}

VKAPI_ATTR void VKAPI_CALL __wrap_vkFreeCommandBuffers(
    VkDevice device, VkCommandPool command_pool, uint32_t command_buffer_count,
    const VkCommandBuffer *command_buffers) {
  g_counts.command_free += static_cast<int>(command_buffer_count);
  __real_vkFreeCommandBuffers(device, command_pool, command_buffer_count,
                              command_buffers);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAllocateDescriptorSets(
    VkDevice device, const VkDescriptorSetAllocateInfo *allocate_info,
    VkDescriptorSet *descriptor_sets) {
  if (g_fail == FailPoint::kDescriptorSet)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  const VkResult result =
      __real_vkAllocateDescriptorSets(device, allocate_info, descriptor_sets);
  if (result == VK_SUCCESS)
    g_counts.descriptor_alloc +=
        static_cast<int>(allocate_info->descriptorSetCount);
  return result;
}

VKAPI_ATTR void VKAPI_CALL __wrap_vkFreeDescriptorSets(
    VkDevice device, VkDescriptorPool descriptor_pool,
    uint32_t descriptor_set_count, const VkDescriptorSet *descriptor_sets) {
  g_counts.descriptor_free += static_cast<int>(descriptor_set_count);
  __real_vkFreeDescriptorSets(device, descriptor_pool, descriptor_set_count,
                              descriptor_sets);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateBuffer(
    VkDevice device, const VkBufferCreateInfo *create_info,
    const VkAllocationCallbacks *allocator, VkBuffer *buffer) {
  if (g_fail == FailPoint::kBufferCreate)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  const VkResult result =
      __real_vkCreateBuffer(device, create_info, allocator, buffer);
  if (result == VK_SUCCESS)
    ++g_counts.buffer_create;
  return result;
}

VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyBuffer(
    VkDevice device, VkBuffer buffer, const VkAllocationCallbacks *allocator) {
  if (buffer)
    ++g_counts.buffer_destroy;
  __real_vkDestroyBuffer(device, buffer, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAllocateMemory(
    VkDevice device, const VkMemoryAllocateInfo *allocate_info,
    const VkAllocationCallbacks *allocator, VkDeviceMemory *memory) {
  if (g_fail == FailPoint::kMemoryAllocate)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  const VkResult result =
      __real_vkAllocateMemory(device, allocate_info, allocator, memory);
  if (result == VK_SUCCESS)
    ++g_counts.memory_alloc;
  return result;
}

VKAPI_ATTR void VKAPI_CALL
__wrap_vkFreeMemory(VkDevice device, VkDeviceMemory memory,
                    const VkAllocationCallbacks *allocator) {
  if (memory)
    ++g_counts.memory_free;
  __real_vkFreeMemory(device, memory, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL
__wrap_vkBindBufferMemory(VkDevice device, VkBuffer buffer,
                          VkDeviceMemory memory, VkDeviceSize memory_offset) {
  if (g_fail == FailPoint::kBindBuffer)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  return __real_vkBindBufferMemory(device, buffer, memory, memory_offset);
}

VKAPI_ATTR VkResult VKAPI_CALL
__wrap_vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
                   VkDeviceSize size, VkMemoryMapFlags flags, void **data) {
  const VkResult result =
      __real_vkMapMemory(device, memory, offset, size, flags, data);
  if (result == VK_SUCCESS)
    ++g_counts.map;
  return result;
}

VKAPI_ATTR void VKAPI_CALL __wrap_vkUnmapMemory(VkDevice device,
                                                VkDeviceMemory memory) {
  ++g_counts.unmap;
  __real_vkUnmapMemory(device, memory);
}

VKAPI_ATTR VkResult VKAPI_CALL
__wrap_vkFlushMappedMemoryRanges(VkDevice device, uint32_t memory_range_count,
                                 const VkMappedMemoryRange *memory_ranges) {
  ++g_counts.flush;
  if (g_fail == FailPoint::kFlush)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  return __real_vkFlushMappedMemoryRanges(device, memory_range_count,
                                          memory_ranges);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkInvalidateMappedMemoryRanges(
    VkDevice device, uint32_t memory_range_count,
    const VkMappedMemoryRange *memory_ranges) {
  ++g_counts.invalidate;
  if (g_fail == FailPoint::kInvalidate)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  return __real_vkInvalidateMappedMemoryRanges(device, memory_range_count,
                                               memory_ranges);
}

VKAPI_ATTR VkResult VKAPI_CALL
__wrap_vkBeginCommandBuffer(VkCommandBuffer command_buffer,
                            const VkCommandBufferBeginInfo *begin_info) {
  ++g_counts.begin;
  if (g_fail == FailPoint::kBeginCommand)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  return __real_vkBeginCommandBuffer(command_buffer, begin_info);
}

VKAPI_ATTR VkResult VKAPI_CALL
__wrap_vkEndCommandBuffer(VkCommandBuffer command_buffer) {
  ++g_counts.end;
  if (g_fail == FailPoint::kEndCommand)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  return __real_vkEndCommandBuffer(command_buffer);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueueSubmit(VkQueue queue,
                                                    uint32_t submit_count,
                                                    const VkSubmitInfo *submits,
                                                    VkFence fence) {
  ++g_counts.submit;
  if (g_fail == FailPoint::kSubmit)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  return __real_vkQueueSubmit(queue, submit_count, submits, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkWaitSemaphores(
    VkDevice device, const VkSemaphoreWaitInfo *wait_info, uint64_t timeout) {
  ++g_counts.wait;
  if (g_fail_wait)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  return __real_vkWaitSemaphores(device, wait_info, timeout);
}

} // extern "C"

namespace {

int TestProgramFailures(const std::shared_ptr<lmflow::vk::Context> &context) {
  constexpr size_t words = sizeof(kScaleSpv) / sizeof(kScaleSpv[0]);
  struct Case {
    FailPoint fail;
    int shader_destroy;
    int descriptor_layout_destroy;
    int pipeline_layout_destroy;
    int pipeline_destroy;
  };
  const Case cases[] = {
      {FailPoint::kShaderModule, 0, 0, 0, 0},
      {FailPoint::kDescriptorLayout, 1, 0, 0, 0},
      {FailPoint::kPipelineLayout, 1, 1, 0, 0},
      {FailPoint::kPipeline, 1, 1, 1, 0},
  };
  int index = 0;
  for (const Case &item : cases) {
    const std::string entry =
        UniqueEntry(("program" + std::to_string(index++)).c_str());
    ResetCounts();
    g_fail = item.fail;
    const bool threw = Throws([&] {
      context->ProgramFor(kScaleSpv, words, entry, sizeof(ScaleParams));
    });
    g_fail = FailPoint::kNone;
    CHECK(threw);
    CHECK(g_counts.shader_destroy == item.shader_destroy);
    CHECK(g_counts.descriptor_layout_destroy == item.descriptor_layout_destroy);
    CHECK(g_counts.pipeline_layout_destroy == item.pipeline_layout_destroy);
    CHECK(g_counts.pipeline_destroy == item.pipeline_destroy);
  }

  // Warm the bucket array so calibration and the failing insertion have the
  // same unordered_map allocation shape (no one-time rehash between them).
  context->ProgramFor(kScaleSpv, words, UniqueEntry("cache0"),
                      sizeof(ScaleParams));

  const std::string calibrated_entry = UniqueEntry("cacheA");
  g_allocation_count = 0;
  g_count_allocations = true;
  context->ProgramFor(kScaleSpv, words, calibrated_entry, sizeof(ScaleParams));
  g_count_allocations = false;
  const size_t allocations = g_allocation_count;
  CHECK(allocations >= 2);

  const std::string failing_entry = UniqueEntry("cacheB");
  ResetCounts();
  g_alloc_fail_countdown = static_cast<long long>(allocations - 1);
  const bool threw = Throws([&] {
    context->ProgramFor(kScaleSpv, words, failing_entry, sizeof(ScaleParams));
  });
  g_alloc_fail_countdown = -1;
  CHECK(threw);
  CHECK(g_counts.shader_create == 1);
  CHECK(g_counts.shader_destroy == 1);
  CHECK(g_counts.descriptor_layout_create == 1);
  CHECK(g_counts.descriptor_layout_destroy == 1);
  CHECK(g_counts.pipeline_layout_create == 1);
  CHECK(g_counts.pipeline_layout_destroy == 1);
  CHECK(g_counts.pipeline_create == 1);
  CHECK(g_counts.pipeline_destroy == 1);
  return EXIT_SUCCESS;
}

int TestAllocateLockedFailure(
    const std::shared_ptr<lmflow::vk::Context> &context) {
  constexpr size_t words = sizeof(kScaleSpv) / sizeof(kScaleSpv[0]);
  const std::string entry = UniqueEntry("allocate");
  const lmflow::vk::Context::Program &program =
      context->ProgramFor(kScaleSpv, words, entry, sizeof(ScaleParams));
  VkCommandBuffer command_buffer = VK_NULL_HANDLE;
  VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
  {
    std::lock_guard<std::mutex> lock(context->submit_mutex());
    ResetCounts();
    g_fail = FailPoint::kDescriptorSet;
    const bool threw = Throws([&] {
      context->AllocateLocked(program.set_layout, &command_buffer,
                              &descriptor_set);
    });
    g_fail = FailPoint::kNone;
    CHECK(threw);
  }
  CHECK(command_buffer == VK_NULL_HANDLE);
  CHECK(descriptor_set == VK_NULL_HANDLE);
  CHECK(g_counts.command_alloc == 1);
  CHECK(g_counts.command_free == 1);
  CHECK(g_counts.descriptor_alloc == 0);
  CHECK(g_counts.descriptor_free == 0);
  return EXIT_SUCCESS;
}

int TestImageAllocateFailures(
    const std::shared_ptr<lmflow::vk::Context> &context) {
  const int64_t shape[] = {64};
  ResetCounts();
  g_fail = FailPoint::kMemoryAllocate;
  const bool memory_threw = Throws(
      [&] { lmflow::vk::Image::Allocate(context, LMFLOW_DTYPE_U8, 1, shape); });
  g_fail = FailPoint::kNone;
  CHECK(memory_threw);
  CHECK(g_counts.buffer_create == 1);
  CHECK(g_counts.buffer_destroy == 1);
  CHECK(g_counts.memory_alloc == 0);
  CHECK(g_counts.memory_free == 0);
  CHECK(context->image_pool_stats().slots == 0);

  ResetCounts();
  g_fail = FailPoint::kBindBuffer;
  const bool bind_threw = Throws(
      [&] { lmflow::vk::Image::Allocate(context, LMFLOW_DTYPE_U8, 1, shape); });
  g_fail = FailPoint::kNone;
  CHECK(bind_threw);
  CHECK(g_counts.buffer_create == 1);
  CHECK(g_counts.buffer_destroy == 1);
  CHECK(g_counts.memory_alloc == 1);
  CHECK(g_counts.memory_free == 1);
  CHECK(context->image_pool_stats().slots == 0);

  ResetCounts();
  {
    lmflow::vk::Image image =
        lmflow::vk::Image::Allocate(context, LMFLOW_DTYPE_U8, 1, shape);
    CHECK(image.valid());
  }
  CHECK(g_counts.buffer_create == 1);
  CHECK(g_counts.buffer_destroy == 0);
  CHECK(context->image_pool_stats().slots == 1);
  return EXIT_SUCCESS;
}

int TestStagingFailures(const std::shared_ptr<lmflow::vk::Context> &context) {
  {
    std::lock_guard<std::mutex> lock(context->submit_mutex());
    ResetCounts();
    g_fail = FailPoint::kMemoryAllocate;
    const bool threw = Throws([&] { context->AcquireStagingLocked(1024); });
    g_fail = FailPoint::kNone;
    CHECK(threw);
  }
  CHECK(g_counts.buffer_create == 1);
  CHECK(g_counts.buffer_destroy == 1);
  CHECK(g_counts.memory_alloc == 0);
  CHECK(g_counts.memory_free == 0);
  CHECK(context->staging_pool_stats().slots == 0);

  {
    std::lock_guard<std::mutex> lock(context->submit_mutex());
    ResetCounts();
    g_fail = FailPoint::kBindBuffer;
    const bool threw = Throws([&] { context->AcquireStagingLocked(1024); });
    g_fail = FailPoint::kNone;
    CHECK(threw);
  }
  CHECK(g_counts.buffer_create == 1);
  CHECK(g_counts.buffer_destroy == 1);
  CHECK(g_counts.memory_alloc == 1);
  CHECK(g_counts.memory_free == 1);
  CHECK(context->staging_pool_stats().slots == 0);
  return EXIT_SUCCESS;
}

int TestMappedFailures(const std::shared_ptr<lmflow::vk::Context> &context) {
  lmflow::vk::Context::BufferSlot slot;
  {
    std::lock_guard<std::mutex> lock(context->submit_mutex());
    slot = context->AcquireStagingLocked(1024);
  }
  std::vector<unsigned char> host(1024, 0x5a);

  ResetCounts();
  g_fail = FailPoint::kFlush;
  const bool flush_threw = Throws([&] {
    lmflow::vk::detail::CopyMapped(context, slot.memory, host.data(),
                                   host.size(), true, false);
  });
  g_fail = FailPoint::kNone;
  CHECK(flush_threw);
  CHECK(g_counts.map == 1);
  CHECK(g_counts.flush == 1);
  CHECK(g_counts.unmap == 1);

  ResetCounts();
  lmflow::vk::detail::CopyMapped(context, slot.memory, host.data(), host.size(),
                                 true, false);
  CHECK(g_counts.map == 1);
  CHECK(g_counts.flush == 1);
  CHECK(g_counts.unmap == 1);

  ResetCounts();
  g_fail = FailPoint::kInvalidate;
  const bool invalidate_threw = Throws([&] {
    lmflow::vk::detail::CopyMapped(context, slot.memory, host.data(),
                                   host.size(), false, false);
  });
  g_fail = FailPoint::kNone;
  CHECK(invalidate_threw);
  CHECK(g_counts.map == 1);
  CHECK(g_counts.invalidate == 1);
  CHECK(g_counts.unmap == 1);

  {
    std::lock_guard<std::mutex> lock(context->submit_mutex());
    context->DestroySlot(slot);
  }
  return EXIT_SUCCESS;
}

int TestDownloadMappedAllocationFailure(
    const std::shared_ptr<lmflow::vk::Context> &context) {
  const int64_t shape[] = {4};
  lmflow::vk::Image image =
      lmflow::vk::Image::Allocate(context, LMFLOW_DTYPE_F32, 1, shape);
  if (!lmflow::vk::CanDownloadMapped(image)) {
    std::puts("skipping mapped handoff allocation failure: memory is not "
              "host-cached");
    return EXIT_SUCCESS;
  }
  lmflow::Packet packet =
      lmflow::Packet::Make<lmflow::vk::Image>(std::move(image));

  ResetCounts();
  g_alloc_fail_countdown = 0;
  const bool threw =
      Throws([&] { lmflow::vk::DownloadMapped(std::move(packet)); });
  g_alloc_fail_countdown = -1;
  CHECK(threw);
  CHECK(g_counts.map == 1);
  CHECK(g_counts.unmap == 1);
  return EXIT_SUCCESS;
}

int TestEnqueueFailures(const std::shared_ptr<lmflow::vk::Context> &context) {
  constexpr size_t words = sizeof(kScaleSpv) / sizeof(kScaleSpv[0]);
  context->ProgramFor(kScaleSpv, words, "main", sizeof(ScaleParams));
  const int64_t shape[] = {4};
  lmflow::vk::Image input =
      lmflow::vk::Image::Allocate(context, LMFLOW_DTYPE_F32, 1, shape);
  const ScaleParams params{2.0f, 4};
  const FailPoint failures[] = {FailPoint::kBeginCommand,
                                FailPoint::kEndCommand, FailPoint::kSubmit};
  for (FailPoint fail : failures) {
    ResetCounts();
    g_fail = fail;
    const bool threw = Throws([&] {
      lmflow::vk::EnqueueUnary(input, kScaleSpv, words, "main", &params,
                               sizeof(params));
    });
    g_fail = FailPoint::kNone;
    CHECK(threw);
    CHECK(g_counts.command_alloc == 1);
    CHECK(g_counts.command_free == 1);
    CHECK(g_counts.descriptor_alloc == 1);
    CHECK(g_counts.descriptor_free == 1);
  }
  return EXIT_SUCCESS;
}

int TestRetirementFailures(
    const std::shared_ptr<lmflow::vk::Context> &context) {
  lmflow::vk::Context::BufferSlot slot;
  std::unique_lock<std::mutex> lock(context->submit_mutex());

  // Force retired_ to capacity. The failed fallback wait keeps the blocker
  // entries queued without touching Vulkan resources, so the next real push is
  // guaranteed to exercise the allocation-failure path regardless of prior
  // tests.
  const auto exhaust_retired_vector = [&] {
    ResetCounts();
    g_fail_wait = true;
    g_alloc_fail_countdown = 0;
    size_t attempts = 0;
    while (g_counts.wait == 0 && attempts++ < 100000) {
      lmflow::vk::Context::Retired blocker;
      blocker.value = UINT64_MAX;
      context->RetireLocked(blocker);
    }
    g_fail_wait = false;
    g_alloc_fail_countdown = -1;
    return g_counts.wait == 1;
  };

  CHECK(exhaust_retired_vector());
  slot = context->AcquireStagingLocked(1024);
  lmflow::vk::Context::Retired retired;
  retired.slot = slot;
  retired.reclaim = lmflow::vk::Context::Reclaim::kStaging;
  ResetCounts();
  // Fail both the retired_ insertion and the subsequent pool insertion. The
  // completed slot must be destroyed directly rather than leaked or pooled.
  g_alloc_fail_burst = 2;
  const bool threw = Throws([&] { context->RetireLocked(retired); });
  g_alloc_fail_burst = 0;
  CHECK(!threw);
  CHECK(g_counts.buffer_destroy == 1);
  CHECK(g_counts.memory_free == 1);
  lock.unlock();
  CHECK(context->staging_pool_stats().slots == 0);
  lock.lock();

  slot = context->AcquireStagingLocked(1024);
  lmflow::vk::Context::Retired queued;
  queued.slot = slot;
  queued.reclaim = lmflow::vk::Context::Reclaim::kStaging;
  context->RetireLocked(queued);
  ResetCounts();
  g_alloc_fail_countdown = 0;
  const bool reclaim_threw = Throws([&] { context->ReclaimCompletedLocked(); });
  g_alloc_fail_countdown = -1;
  CHECK(!reclaim_threw);
  CHECK(g_counts.buffer_destroy == 1);
  CHECK(g_counts.memory_free == 1);
  context->ReclaimCompletedLocked();
  CHECK(g_counts.buffer_destroy == 1);
  CHECK(g_counts.memory_free == 1);

  CHECK(exhaust_retired_vector());
  slot = context->AcquireStagingLocked(1024);
  lmflow::vk::Context::Retired in_flight;
  in_flight.value = 1;
  in_flight.slot = slot;
  in_flight.reclaim = lmflow::vk::Context::Reclaim::kStaging;
  ResetCounts();
  g_fail_wait = true;
  g_alloc_fail_countdown = 0;
  const bool wait_threw = Throws([&] { context->RetireLocked(in_flight); });
  g_alloc_fail_countdown = -1;
  g_fail_wait = false;
  CHECK(!wait_threw);
  CHECK(g_counts.wait == 1);
  CHECK(g_counts.buffer_destroy == 0);
  CHECK(g_counts.memory_free == 0);
  return EXIT_SUCCESS;
}

} // namespace

int main() {
  std::shared_ptr<lmflow::vk::Context> context;
  try {
    context = lmflow::vk::Context::Shared();
  } catch (const std::exception &error) {
    std::printf("skipping: no usable Vulkan device (%s)\n", error.what());
    return 77;
  }

  CHECK(TestProgramFailures(context) == EXIT_SUCCESS);
  CHECK(TestAllocateLockedFailure(context) == EXIT_SUCCESS);
  CHECK(TestImageAllocateFailures(context) == EXIT_SUCCESS);
  CHECK(TestStagingFailures(context) == EXIT_SUCCESS);
  CHECK(TestMappedFailures(context) == EXIT_SUCCESS);
  CHECK(TestDownloadMappedAllocationFailure(context) == EXIT_SUCCESS);
  CHECK(TestEnqueueFailures(context) == EXIT_SUCCESS);
  CHECK(TestRetirementFailures(context) == EXIT_SUCCESS);
  std::puts("vulkan exception safety: ok");
  return EXIT_SUCCESS;
}

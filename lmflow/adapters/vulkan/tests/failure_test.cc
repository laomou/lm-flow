// Vulkan adapter failure-path regressions.
//
// The adapter is header-only, so GNU ld's --wrap lets this test inject failures
// at the exact Vulkan calls without adding test hooks to production code.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
#include <string>

#include "lmflow/vulkan.hpp"

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__,  \
                   #condition);                                                \
      return EXIT_FAILURE;                                                     \
    }                                                                          \
  } while (false)

namespace {

bool g_fake_instance = false;
bool g_fail_submit = false;
int g_destroy_instance_calls = 0;
constexpr uintptr_t kFakeInstance = 1;

} // namespace

extern "C" {

VKAPI_ATTR VkResult VKAPI_CALL __real_vkQueueSubmit(VkQueue queue,
                                                    uint32_t submit_count,
                                                    const VkSubmitInfo *submits,
                                                    VkFence fence);
VKAPI_ATTR VkResult VKAPI_CALL __real_vkCreateInstance(
    const VkInstanceCreateInfo *create_info,
    const VkAllocationCallbacks *allocator, VkInstance *instance);
VKAPI_ATTR VkResult VKAPI_CALL __real_vkEnumeratePhysicalDevices(
    VkInstance instance, uint32_t *physical_device_count,
    VkPhysicalDevice *physical_devices);
VKAPI_ATTR void VKAPI_CALL __real_vkDestroyInstance(
    VkInstance instance, const VkAllocationCallbacks *allocator);

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueueSubmit(VkQueue queue,
                                                    uint32_t submit_count,
                                                    const VkSubmitInfo *submits,
                                                    VkFence fence) {
  if (g_fail_submit)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  return __real_vkQueueSubmit(queue, submit_count, submits, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateInstance(
    const VkInstanceCreateInfo *create_info,
    const VkAllocationCallbacks *allocator, VkInstance *instance) {
  if (g_fake_instance) {
    *instance = reinterpret_cast<VkInstance>(kFakeInstance);
    return VK_SUCCESS;
  }
  return __real_vkCreateInstance(create_info, allocator, instance);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkEnumeratePhysicalDevices(
    VkInstance instance, uint32_t *physical_device_count,
    VkPhysicalDevice *physical_devices) {
  if (g_fake_instance) {
    *physical_device_count = 0;
    return VK_SUCCESS;
  }
  return __real_vkEnumeratePhysicalDevices(instance, physical_device_count,
                                           physical_devices);
}

VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyInstance(
    VkInstance instance, const VkAllocationCallbacks *allocator) {
  ++g_destroy_instance_calls;
  if (!g_fake_instance)
    __real_vkDestroyInstance(instance, allocator);
}

} // extern "C"

int main(int argc, char **argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s submit|init\n", argv[0]);
    return EXIT_FAILURE;
  }

  const std::string mode = argv[1];
  if (mode == "submit") {
    std::shared_ptr<lmflow::vk::Context> context;
    try {
      context = lmflow::vk::Context::Shared();
    } catch (const std::exception &error) {
      std::printf("skipping: no usable Vulkan device (%s)\n", error.what());
      return 77;
    }

    std::lock_guard<std::mutex> lock(context->submit_mutex());
    const uint64_t before = context->last_issued_locked();
    g_fail_submit = true;
    bool threw = false;
    try {
      context->SubmitLocked(VK_NULL_HANDLE, 0);
    } catch (const std::exception &) {
      threw = true;
    }
    g_fail_submit = false;
    const uint64_t after = context->last_issued_locked();
    std::printf("failed submit: timeline %llu -> %llu\n",
                static_cast<unsigned long long>(before),
                static_cast<unsigned long long>(after));
    CHECK(threw);
    CHECK(before == after);
    return EXIT_SUCCESS;
  }

  if (mode == "init") {
    g_fake_instance = true;
    for (int attempt = 0; attempt < 3; ++attempt) {
      bool threw = false;
      try {
        lmflow::vk::Context::Shared();
      } catch (const std::exception &) {
        threw = true;
      }
      CHECK(threw);
    }
    std::printf("failed constructions=%d, destroyed instances=%d\n", 3,
                g_destroy_instance_calls);
    CHECK(g_destroy_instance_calls == 3);
    return EXIT_SUCCESS;
  }

  std::fprintf(stderr, "unknown mode: %s\n", mode.c_str());
  return EXIT_FAILURE;
}

#include <CL/cl.h>

#include <lmflow/opencl.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      throw std::runtime_error(std::string("CHECK failed at line ") +          \
                               std::to_string(__LINE__) + ": " + #condition);  \
    }                                                                          \
  } while (false)

struct FakePlatform {};
struct FakeDevice {};
struct FakeContext {};
struct FakeQueue {};
struct FakeMem {
  cl_mem_flags flags;
  size_t bytes;
};
struct FakeProgram {};
struct FakeKernel {};
struct FakeEvent {};

FakePlatform g_platform;
FakeDevice g_device;
FakeContext g_context;
FakeQueue g_queue;
alignas(64) unsigned char g_mapped[256]{};

struct FakeState {
  int fail_queue_creation = 0;
  bool fail_unmap = false;
  bool arm_after_build = false;
  bool arm_after_kernel = false;
  bool arm_after_map = false;
  int fail_next_allocation = 0;
  int contexts_created = 0;
  int contexts_released = 0;
  int queues_created = 0;
  int queues_released = 0;
  int mems_created = 0;
  int mems_released = 0;
  int programs_created = 0;
  int programs_released = 0;
  int kernels_created = 0;
  int kernels_released = 0;
  int events_released = 0;
  int maps = 0;
  int unmaps = 0;
  int enqueues = 0;
};

FakeState g;

void ArmNextAllocation() { g.fail_next_allocation = 1; }

template <typename F> void ExpectThrow(F &&fn, const char *message) {
  try {
    fn();
  } catch (const std::exception &error) {
    CHECK(std::string(error.what()).find(message) != std::string::npos);
    return;
  }
  throw std::runtime_error(std::string("expected exception containing: ") +
                           message);
}

template <typename F> void ExpectBadAlloc(F &&fn) {
  bool threw = false;
  try {
    fn();
  } catch (const std::bad_alloc &) {
    threw = true;
  }
  CHECK(threw);
}

void TestConstructorFailureReleasesContext() {
  for (int i = 0; i < 3; ++i) {
    g.fail_queue_creation = 1;
    bool threw = false;
    try {
      static_cast<void>(lmflow::ocl::Context::Shared());
    } catch (const std::exception &) {
      threw = true;
    }
    CHECK(threw);
  }
  CHECK(g.contexts_created == 3);
  CHECK(g.contexts_released == 3);
  CHECK(g.queues_created == 0);
  CHECK(g.queues_released == 0);

  g.fail_queue_creation = 0;
  const auto &context = lmflow::ocl::Context::Shared();
  CHECK(context->context() != nullptr);
  CHECK(context->queue() != nullptr);
  CHECK(context->host_unified());
  CHECK(g.contexts_created == 4);
  CHECK(g.queues_created == 1);
}

void TestImagePoolAllocationFailureReleasesBuffer() {
  const auto &context = lmflow::ocl::Context::Shared();
  const int64_t shape[] = {4};
  const int released_before = g.mems_released;
  const size_t slots_before = context->image_pool_stats().slots;
  {
    auto image =
        lmflow::ocl::Image::Allocate(context, LMFLOW_DTYPE_U8, 1, shape);
    CHECK(image.valid());
    ArmNextAllocation();
  }
  CHECK(g.fail_next_allocation == 0);
  CHECK(g.mems_released == released_before + 1);
  CHECK(context->image_pool_stats().slots == slots_before);
}

void TestDispatchValidationHappensBeforeAllocation() {
  const auto &context = lmflow::ocl::Context::Shared();
  const int64_t shape[] = {4};
  auto input = lmflow::ocl::Image::Allocate(context, LMFLOW_DTYPE_U8, 1, shape);
  const int mems_before = g.mems_created;
  const int programs_before = g.programs_created;
  const int kernels_before = g.kernels_created;
  const int enqueues_before = g.enqueues;

  lmflow::ocl::DispatchSpec spec;
  spec.work_dim = -1;
  ExpectThrow(
      [&] {
        static_cast<void>(lmflow::ocl::Enqueue(input, spec, "source", "entry",
                                               [](cl_kernel) {}));
      },
      "work_dim must be within [0, 3]");
  spec.work_dim = 4;
  ExpectThrow(
      [&] {
        static_cast<void>(lmflow::ocl::Enqueue(input, spec, "source", "entry",
                                               [](cl_kernel) {}));
      },
      "work_dim must be within [0, 3]");
  for (int work_dim = 1; work_dim <= 3; ++work_dim) {
    spec = lmflow::ocl::DispatchSpec{};
    spec.work_dim = work_dim;
    ExpectThrow(
        [&] {
          static_cast<void>(lmflow::ocl::Enqueue(input, spec, "source", "entry",
                                                 [](cl_kernel) {}));
        },
        "global work sizes must be positive");
  }

  CHECK(g.mems_created == mems_before);
  CHECK(g.programs_created == programs_before);
  CHECK(g.kernels_created == kernels_before);
  CHECK(g.enqueues == enqueues_before);

  spec = lmflow::ocl::DispatchSpec{};
  spec.work_dim = 3;
  spec.global[0] = 2;
  spec.global[1] = 3;
  spec.global[2] = 4;
  auto output =
      lmflow::ocl::Enqueue(input, spec, "source", "entry", [](cl_kernel) {});
  CHECK(output.valid());
  CHECK(output.ready() != nullptr);
  CHECK(g.mems_created == mems_before + 1);
  CHECK(g.programs_created == programs_before + 1);
  CHECK(g.kernels_created == kernels_before + 1);
  CHECK(g.enqueues == enqueues_before + 1);
}

void TestMappedHandoffAllocationFailureUnmaps() {
  const auto &context = lmflow::ocl::Context::Shared();
  const int64_t shape[] = {4};
  auto image = lmflow::ocl::Image::Allocate(context, LMFLOW_DTYPE_U8, 1, shape,
                                            CL_MEM_READ_ONLY);
  CHECK(lmflow::ocl::CanDownloadMapped(image));
  auto packet = lmflow::Packet::Make<lmflow::ocl::Image>(std::move(image));
  const int unmaps_before = g.unmaps;
  g.arm_after_map = true;
  ExpectBadAlloc([&] {
    static_cast<void>(lmflow::ocl::DownloadMapped(std::move(packet)));
  });
  CHECK(!g.arm_after_map);
  CHECK(g.unmaps == unmaps_before + 1);
}

void TestMappedHandoffUnmapFailureBypassesPool() {
  const auto &context = lmflow::ocl::Context::Shared();
  // Use a capacity not present in the pool so slot counts measure recycling,
  // not reuse.
  const int64_t shape[] = {8};
  const size_t slots_before = context->image_pool_stats().slots;
  const int released_before = g.mems_released;
  const int unmaps_before = g.unmaps;
  {
    auto image = lmflow::ocl::Image::Allocate(context, LMFLOW_DTYPE_U8, 1,
                                              shape, CL_MEM_READ_ONLY);
    auto packet = lmflow::Packet::Make<lmflow::ocl::Image>(std::move(image));
    g.fail_unmap = true;
    auto output = lmflow::ocl::DownloadMapped(std::move(packet));
    CHECK(!output.IsEmpty());
  }
  g.fail_unmap = false;
  CHECK(g.unmaps == unmaps_before + 1);
  CHECK(g.mems_released == released_before + 1);
  CHECK(context->image_pool_stats().slots == slots_before);

  const size_t slots_after_failure = context->image_pool_stats().slots;
  {
    auto image = lmflow::ocl::Image::Allocate(context, LMFLOW_DTYPE_U8, 1,
                                              shape, CL_MEM_READ_ONLY);
    auto packet = lmflow::Packet::Make<lmflow::ocl::Image>(std::move(image));
    auto output = lmflow::ocl::DownloadMapped(std::move(packet));
    CHECK(!output.IsEmpty());
  }
  CHECK(g.unmaps == unmaps_before + 2);
  CHECK(g.mems_released == released_before + 1);
  CHECK(context->image_pool_stats().slots == slots_after_failure + 1);
}

void TestKernelCacheAllocationFailureReleasesHandles() {
  const auto &context = lmflow::ocl::Context::Shared();
  const std::string source = "__kernel void cache_failure_entry() {}";
  const std::string entry = "cache_failure_entry";

  const int programs_released_before = g.programs_released;
  g.arm_after_build = true;
  ExpectBadAlloc([&] { static_cast<void>(context->KernelFor(source, entry)); });
  CHECK(!g.arm_after_build);
  CHECK(g.programs_released == programs_released_before + 1);

  const int kernels_released_before = g.kernels_released;
  g.arm_after_kernel = true;
  ExpectBadAlloc([&] { static_cast<void>(context->KernelFor(source, entry)); });
  CHECK(!g.arm_after_kernel);
  CHECK(g.kernels_released == kernels_released_before + 1);

  const cl_kernel kernel = context->KernelFor(source, entry);
  CHECK(kernel != nullptr);
  const int programs_created = g.programs_created;
  const int kernels_created = g.kernels_created;
  CHECK(context->KernelFor(source, entry) == kernel);
  CHECK(g.programs_created == programs_created);
  CHECK(g.kernels_created == kernels_created);
}

} // namespace

void *operator new(std::size_t size) {
  if (g.fail_next_allocation > 0 && --g.fail_next_allocation == 0)
    throw std::bad_alloc();
  if (void *memory = std::malloc(size == 0 ? 1 : size))
    return memory;
  throw std::bad_alloc();
}

void *operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void *memory) noexcept { std::free(memory); }
void operator delete[](void *memory) noexcept { std::free(memory); }
void operator delete(void *memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void *memory, std::size_t) noexcept {
  std::free(memory);
}

extern "C" {

cl_int CL_API_CALL __wrap_clGetPlatformIDs(cl_uint num_entries,
                                           cl_platform_id *platforms,
                                           cl_uint *num_platforms) {
  if (num_platforms)
    *num_platforms = 1;
  if (num_entries > 0 && platforms)
    platforms[0] = reinterpret_cast<cl_platform_id>(&g_platform);
  return CL_SUCCESS;
}

cl_int CL_API_CALL __wrap_clGetDeviceIDs(cl_platform_id, cl_device_type,
                                         cl_uint num_entries,
                                         cl_device_id *devices,
                                         cl_uint *num_devices) {
  if (num_devices)
    *num_devices = 1;
  if (num_entries > 0 && devices)
    devices[0] = reinterpret_cast<cl_device_id>(&g_device);
  return CL_SUCCESS;
}

cl_int CL_API_CALL __wrap_clGetDeviceInfo(cl_device_id,
                                          cl_device_info param_name,
                                          size_t param_value_size,
                                          void *param_value,
                                          size_t *param_value_size_ret) {
  if (param_value_size_ret)
    *param_value_size_ret = sizeof(cl_bool);
  if (param_name == CL_DEVICE_HOST_UNIFIED_MEMORY && param_value &&
      param_value_size >= sizeof(cl_bool)) {
    *static_cast<cl_bool *>(param_value) = CL_TRUE;
  }
  return CL_SUCCESS;
}

cl_context CL_API_CALL __wrap_clCreateContext(
    const cl_context_properties *, cl_uint, const cl_device_id *,
    void(CL_CALLBACK *)(const char *, const void *, size_t, void *), void *,
    cl_int *errcode_ret) {
  ++g.contexts_created;
  if (errcode_ret)
    *errcode_ret = CL_SUCCESS;
  return reinterpret_cast<cl_context>(&g_context);
}

cl_int CL_API_CALL __wrap_clReleaseContext(cl_context) {
  ++g.contexts_released;
  return CL_SUCCESS;
}

cl_command_queue CL_API_CALL
__wrap_clCreateCommandQueue(cl_context, cl_device_id,
                            cl_command_queue_properties, cl_int *errcode_ret) {
  if (g.fail_queue_creation > 0) {
    --g.fail_queue_creation;
    if (errcode_ret)
      *errcode_ret = CL_OUT_OF_RESOURCES;
    return nullptr;
  }
  ++g.queues_created;
  if (errcode_ret)
    *errcode_ret = CL_SUCCESS;
  return reinterpret_cast<cl_command_queue>(&g_queue);
}

cl_int CL_API_CALL __wrap_clReleaseCommandQueue(cl_command_queue) {
  ++g.queues_released;
  return CL_SUCCESS;
}

cl_mem CL_API_CALL __wrap_clCreateBuffer(cl_context, cl_mem_flags flags,
                                         size_t size, void *,
                                         cl_int *errcode_ret) {
  ++g.mems_created;
  if (errcode_ret)
    *errcode_ret = CL_SUCCESS;
  return reinterpret_cast<cl_mem>(new FakeMem{flags, size});
}

cl_int CL_API_CALL __wrap_clReleaseMemObject(cl_mem memory) {
  if (memory) {
    ++g.mems_released;
    delete reinterpret_cast<FakeMem *>(memory);
  }
  return CL_SUCCESS;
}

cl_program CL_API_CALL __wrap_clCreateProgramWithSource(cl_context, cl_uint,
                                                        const char **,
                                                        const size_t *,
                                                        cl_int *errcode_ret) {
  ++g.programs_created;
  if (errcode_ret)
    *errcode_ret = CL_SUCCESS;
  return reinterpret_cast<cl_program>(new FakeProgram{});
}

cl_int CL_API_CALL
__wrap_clBuildProgram(cl_program, cl_uint, const cl_device_id *, const char *,
                      void(CL_CALLBACK *)(cl_program, void *), void *) {
  if (g.arm_after_build) {
    g.arm_after_build = false;
    ArmNextAllocation();
  }
  return CL_SUCCESS;
}

cl_int CL_API_CALL __wrap_clGetProgramInfo(cl_program,
                                           cl_program_info param_name,
                                           size_t param_value_size,
                                           void *param_value,
                                           size_t *param_value_size_ret) {
  if (param_value_size_ret)
    *param_value_size_ret = sizeof(cl_device_id);
  if (param_name == CL_PROGRAM_DEVICES && param_value &&
      param_value_size >= sizeof(cl_device_id)) {
    *static_cast<cl_device_id *>(param_value) =
        reinterpret_cast<cl_device_id>(&g_device);
  }
  return CL_SUCCESS;
}

cl_int CL_API_CALL __wrap_clGetProgramBuildInfo(
    cl_program, cl_device_id, cl_program_build_info param_name,
    size_t param_value_size, void *param_value, size_t *param_value_size_ret) {
  if (param_value_size_ret)
    *param_value_size_ret = 1;
  if (param_name == CL_PROGRAM_BUILD_LOG && param_value &&
      param_value_size > 0) {
    static_cast<char *>(param_value)[0] = '\0';
  }
  return CL_SUCCESS;
}

cl_int CL_API_CALL __wrap_clReleaseProgram(cl_program program) {
  if (program) {
    ++g.programs_released;
    delete reinterpret_cast<FakeProgram *>(program);
  }
  return CL_SUCCESS;
}

cl_kernel CL_API_CALL __wrap_clCreateKernel(cl_program, const char *,
                                            cl_int *errcode_ret) {
  ++g.kernels_created;
  auto *kernel = new FakeKernel{};
  if (g.arm_after_kernel) {
    g.arm_after_kernel = false;
    ArmNextAllocation();
  }
  if (errcode_ret)
    *errcode_ret = CL_SUCCESS;
  return reinterpret_cast<cl_kernel>(kernel);
}

cl_int CL_API_CALL __wrap_clReleaseKernel(cl_kernel kernel) {
  if (kernel) {
    ++g.kernels_released;
    delete reinterpret_cast<FakeKernel *>(kernel);
  }
  return CL_SUCCESS;
}

cl_int CL_API_CALL __wrap_clSetKernelArg(cl_kernel, cl_uint, size_t,
                                         const void *) {
  return CL_SUCCESS;
}

cl_int CL_API_CALL __wrap_clEnqueueNDRangeKernel(cl_command_queue, cl_kernel,
                                                 cl_uint, const size_t *,
                                                 const size_t *, const size_t *,
                                                 cl_uint, const cl_event *,
                                                 cl_event *event) {
  ++g.enqueues;
  if (event)
    *event = reinterpret_cast<cl_event>(new FakeEvent{});
  return CL_SUCCESS;
}

cl_int CL_API_CALL __wrap_clReleaseEvent(cl_event event) {
  if (event) {
    ++g.events_released;
    delete reinterpret_cast<FakeEvent *>(event);
  }
  return CL_SUCCESS;
}

void *CL_API_CALL __wrap_clEnqueueMapBuffer(cl_command_queue, cl_mem, cl_bool,
                                            cl_map_flags, size_t, size_t,
                                            cl_uint, const cl_event *,
                                            cl_event *, cl_int *errcode_ret) {
  ++g.maps;
  if (g.arm_after_map) {
    g.arm_after_map = false;
    ArmNextAllocation();
  }
  if (errcode_ret)
    *errcode_ret = CL_SUCCESS;
  return g_mapped;
}

cl_int CL_API_CALL __wrap_clEnqueueUnmapMemObject(cl_command_queue, cl_mem,
                                                  void *, cl_uint,
                                                  const cl_event *,
                                                  cl_event *) {
  ++g.unmaps;
  return g.fail_unmap ? CL_OUT_OF_RESOURCES : CL_SUCCESS;
}

} // extern "C"

int main() {
  try {
    TestConstructorFailureReleasesContext();
    TestImagePoolAllocationFailureReleasesBuffer();
    TestDispatchValidationHappensBeforeAllocation();
    TestMappedHandoffAllocationFailureUnmaps();
    TestMappedHandoffUnmapFailureBypassesPool();
    TestKernelCacheAllocationFailureReleasesHandles();
    std::cout << "all lmflow OpenCL failure-injection tests passed\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << "OpenCL failure-injection test failed: " << error.what()
              << '\n';
    return 1;
  }
}

#include <atomic>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

#include "lmflow/flow.hpp"

namespace {

std::atomic<int> g_allocation_attempts{0};

}  // namespace

// The test target compiles cast.cc/affine.cc/clamp.cc with
// -Dlmflow_packet_new_buffer=lmflow_test_new_buffer.  All real engine calls
// still link against lmflow::core; only output-buffer allocation is replaced by
// this deterministic failure injector.
extern "C" LMFlowPacket lmflow_test_new_buffer(int32_t, const int64_t*, int32_t,
                                               int64_t, LMFlowBuffer* out) {
  g_allocation_attempts.fetch_add(1, std::memory_order_relaxed);
  if (out != nullptr) *out = LMFlowBuffer{};
  return LMFlowPacket{};
}

namespace {

lmflow::Packet MakeFloatInput() {
  static const float values[] = {1.0f, -2.0f, 3.0f, 0.5f};
  LMFlowBuffer source{};
  source.data = const_cast<float*>(values);
  source.ndim = 1;
  source.shape[0] = 4;
  source.strides[0] = static_cast<int64_t>(sizeof(float));
  source.dtype = LMFLOW_DTYPE_F32;
  source.flags = LMFLOW_BUF_FLAG_READONLY;
  source.device = LMFLOW_DEVICE_CPU;

  LMFlowPacket raw = lmflow_packet_from_buffer(&source, 0);
  if (!raw.payload) {
    throw std::runtime_error(std::string("failed to create test input: ") +
                             lmflow_last_error());
  }
  return lmflow::Packet::Adopt(raw).At(0);
}

void ExpectAllocationFailure(const char* yaml, const char* kernel_name) {
  g_allocation_attempts.store(0, std::memory_order_relaxed);
  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml);
  lmflow::Poller poller = graph.add_poller("out");
  lmflow::Input input = graph.input("in");
  if (!graph.start().ok()) {
    throw std::runtime_error(std::string(kernel_name) +
                             ": start failed: " + graph.last_error());
  }
  if (!input.send(MakeFloatInput()).ok()) {
    throw std::runtime_error(std::string(kernel_name) +
                             ": send failed: " + graph.last_error());
  }

  const lmflow::Status status = graph.finish();
  if (g_allocation_attempts.load(std::memory_order_relaxed) != 1) {
    throw std::runtime_error(
        std::string(kernel_name) +
        ": output allocation failure was not injected exactly once");
  }
  if (status.code() != LMFLOW_ERR_KERNEL) {
    throw std::runtime_error(std::string(kernel_name) +
                             ": expected LMFLOW_ERR_KERNEL, got " +
                             std::to_string(status.code()));
  }
  const char* error = graph.last_error();
  if (error == nullptr ||
      std::strstr(error, "failed to allocate output buffer") == nullptr) {
    throw std::runtime_error(std::string(kernel_name) +
                             ": missing allocation diagnostic: " +
                             (error == nullptr ? "<null>" : error));
  }
}

}  // namespace

int main() {
  try {
    ExpectAllocationFailure(R"(
      nodes:
        - name: cast
          kernel: CastKernel
          input_ports: [in]
          output_ports: [out]
          options: {dtype: f64}
      input_ports: [in]
      output_ports: [out]
    )",
                            "CastKernel");

    ExpectAllocationFailure(R"(
      nodes:
        - name: affine
          kernel: AffineKernel
          input_ports: [in]
          output_ports: [out]
          options: {scale: 2.0, shift: 1.0}
      input_ports: [in]
      output_ports: [out]
    )",
                            "AffineKernel");

    ExpectAllocationFailure(R"(
      nodes:
        - name: clamp
          kernel: ClampKernel
          input_ports: [in]
          output_ports: [out]
          options: {min: -1.0, max: 1.0}
      input_ports: [in]
      output_ports: [out]
    )",
                            "ClampKernel");
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}

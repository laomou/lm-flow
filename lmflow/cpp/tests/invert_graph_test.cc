#include <array>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <vector>

#include "lmflow/flow.hpp"

namespace {

lmflow::Packet AdoptView(uint8_t* data, int32_t ndim,
                         std::initializer_list<int64_t> shape,
                         std::initializer_list<int64_t> strides) {
  LMFlowBuffer view{};
  view.data = data;
  view.ndim = ndim;
  view.dtype = LMFLOW_DTYPE_U8;
  view.flags = LMFLOW_BUF_FLAG_NONE;
  view.device = LMFLOW_DEVICE_CPU;
  int index = 0;
  for (int64_t dim : shape) view.shape[index++] = dim;
  index = 0;
  for (int64_t stride : strides) view.strides[index++] = stride;
  lmflow::Packet packet = lmflow::Packet::AdoptBuffer(view, [](void*) {}, nullptr);
  if (packet.IsEmpty()) throw std::runtime_error(lmflow_last_error());
  return packet;
}

void RunCase(lmflow::Packet packet, const std::vector<int64_t>& expected_shape,
             const std::vector<uint8_t>& expected) {
  lmflow::Graph graph = lmflow::Graph::from_yaml(R"(
    nodes:
      - name: invert
        kernel: InvertKernel
        input_ports: [in]
        output_ports: [out]
    input_ports: [in]
    output_ports: [out]
  )");
  lmflow::Poller poller = graph.add_poller("out");
  lmflow::Input input = graph.input("in");
  if (!graph.start().ok()) throw std::runtime_error(graph.last_error());
  if (packet.SetMetadata("frame_id", int64_t{42}) != LMFLOW_OK ||
      packet.SetMetadata("gain", 1.5) != LMFLOW_OK ||
      packet.SetMetadata("valid", true) != LMFLOW_OK ||
      packet.SetMetadata("label", "invert-frame") != LMFLOW_OK) {
    throw std::runtime_error(lmflow_last_error());
  }
  if (!input.send(std::move(packet).At(17)).ok())
    throw std::runtime_error(lmflow_last_error());

  auto output = poller.next_timeout(2000);
  if (!output) throw std::runtime_error("Invert produced no output");
  if (output->Timestamp() != 17) throw std::runtime_error("Invert changed timestamp");

  int64_t frame_id = 0;
  double gain = 0.0;
  bool valid = false;
  const char* label = nullptr;
  if (!output->Metadata("frame_id", &frame_id) || frame_id != 42 ||
      !output->Metadata("gain", &gain) || gain != 1.5 ||
      !output->Metadata("valid", &valid) || !valid ||
      !output->Metadata("label", &label) || !label || std::string(label) != "invert-frame") {
    throw std::runtime_error("Invert dropped or changed packet metadata");
  }

  LMFlowBuffer result{};
  if (!output->AsBuffer(&result)) throw std::runtime_error("Invert output is not a buffer");
  if (result.dtype != LMFLOW_DTYPE_U8 ||
      result.ndim != static_cast<int32_t>(expected_shape.size()) ||
      !lmflow::BufferIsContiguous(result)) {
    throw std::runtime_error("Invert output is not a contiguous U8 buffer");
  }
  for (size_t i = 0; i < expected_shape.size(); ++i) {
    if (result.shape[i] != expected_shape[i])
      throw std::runtime_error("Invert changed buffer shape");
  }

  const auto* actual = static_cast<const uint8_t*>(result.data);
  for (size_t i = 0; i < expected.size(); ++i) {
    if (actual[i] != expected[i]) {
      std::fprintf(stderr, "Invert mismatch at %zu: got %u, expected %u\n", i,
                   static_cast<unsigned>(actual[i]), static_cast<unsigned>(expected[i]));
      throw std::runtime_error("Invert produced wrong bytes");
    }
  }

  if (!graph.finish().ok()) throw std::runtime_error(graph.last_error());
}

void TestStridedColumns() {
  std::array<uint8_t, 16> backing{};
  backing.fill(0xAA);
  const std::array<size_t, 6> offsets{{1, 3, 5, 9, 11, 13}};
  for (size_t i = 0; i < offsets.size(); ++i) backing[offsets[i]] = static_cast<uint8_t>(i + 1);
  const auto original = backing;
  RunCase(AdoptView(backing.data() + 1, 2, {2, 3}, {8, 2}), {2, 3},
          {254, 253, 252, 251, 250, 249});
  if (backing != original) throw std::runtime_error("Invert mutated a non-contiguous input");
}

void TestTransposedView() {
  std::array<uint8_t, 6> backing{{1, 2, 3, 4, 5, 6}};
  const auto original = backing;
  RunCase(AdoptView(backing.data(), 2, {3, 2}, {1, 3}), {3, 2},
          {254, 251, 253, 250, 252, 249});
  if (backing != original) throw std::runtime_error("Invert mutated a transposed input");
}

void TestBroadcastView() {
  std::array<uint8_t, 1> backing{{0x0F}};
  RunCase(AdoptView(backing.data(), 2, {1, 16}, {0, 0}), {1, 16},
          std::vector<uint8_t>(16, 0xF0));
  if (backing[0] != 0x0F) throw std::runtime_error("Invert mutated a broadcast input");
}

void TestFourDimensionalView() {
  std::array<uint8_t, 16> backing{};
  for (size_t i = 0; i < backing.size(); ++i) backing[i] = static_cast<uint8_t>(i + 1);
  std::vector<uint8_t> expected;
  expected.reserve(backing.size());
  for (uint8_t value : backing) expected.push_back(static_cast<uint8_t>(255 - value));
  RunCase(AdoptView(backing.data(), 4, {2, 2, 2, 2}, {8, 4, 2, 1}), {2, 2, 2, 2}, expected);
}

void TestNegativeStrides() {
  std::array<uint8_t, 6> backing{{1, 2, 3, 4, 5, 6}};
  const auto original = backing;
  RunCase(AdoptView(backing.data() + 5, 2, {2, 3}, {-3, -1}), {2, 3},
          {249, 250, 251, 252, 253, 254});
  if (backing != original) throw std::runtime_error("Invert mutated a negative-stride input");
}

}  // namespace

int main() {
  try {
    TestStridedColumns();
    TestTransposedView();
    TestBroadcastView();
    TestFourDimensionalView();
    TestNegativeStrides();
    std::printf("invert_graph_test: all stride assertions passed\n");
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "invert_graph_test: %s\n", error.what());
    return 1;
  }
}

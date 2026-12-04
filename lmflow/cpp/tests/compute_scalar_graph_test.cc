#include <cmath>
#include <cstdio>
#include <vector>

#include "lmflow/flow.hpp"

int main() {
  try {
    lmflow::Graph graph = lmflow::Graph::from_yaml(R"(
      nodes:
        - name: scalar_block
          input_ports: [in]
          output_ports: [out]
          block:
            - name: add
              kernel: AddScalarKernel
              input_ports: [in]
              output_ports: [tmp]
              options: {scalar: 2.0}
            - name: multiply
              kernel: MultiplyScalarKernel
              input_ports: [tmp]
              output_ports: [out]
              options: {scalar: 3.0}
      input_ports: [in]
      output_ports: [out]
    )");
    lmflow::Poller poller = graph.add_poller("out");
    lmflow::Input input = graph.input("in");
    if (!graph.start().ok())
      return 2;

    const std::vector<int64_t> shape{4};
    LMFlowBuffer writable{};
    lmflow::Packet packet =
        lmflow::Packet::NewBuffer(1, shape.data(), LMFLOW_DTYPE_F32, &writable);
    auto *values = static_cast<float *>(writable.data);
    values[0] = 1.0f;
    values[1] = 2.0f;
    values[2] = -3.0f;
    values[3] = 0.5f;
    if (!input.send(std::move(packet).At(17)).ok())
      return 3;

    auto output = poller.next();
    LMFlowBuffer result{};
    if (!output || output->Timestamp() != 17 || !output->AsBuffer(&result))
      return 4;
    const auto *actual = static_cast<const float *>(result.data);
    const float expected[] = {9.0f, 12.0f, -3.0f, 7.5f};
    for (int i = 0; i < 4; ++i) {
      if (std::fabs(actual[i] - expected[i]) >= 1e-6f)
        return 5;
    }

    if (!graph.finish().ok())
      return 6;
    return 0;
  } catch (const std::exception &error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 7;
  }
}

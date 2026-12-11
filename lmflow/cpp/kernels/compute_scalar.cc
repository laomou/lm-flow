// Ordinary scalar buffer kernels. Block composition is implemented by the Rust
// core.
#include <cstdint>
#include <limits>
#include <utility>

#include "kernel_api.hpp"

namespace {
enum class ScalarOperation { Add, Multiply };

void BufferContract(lmflow::Contract &contract) {
  contract.InputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  contract.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
}

bool InspectContiguousF32(const LMFlowBuffer &buffer, int64_t *count) {
  if (buffer.device != LMFLOW_DEVICE_CPU || buffer.dtype != LMFLOW_DTYPE_F32 ||
      buffer.ndim <= 0 || buffer.ndim > LMFLOW_MAX_DIMS)
    return false;

  int64_t elements = 1;
  int64_t expected_stride = sizeof(float);
  for (int axis = buffer.ndim - 1; axis >= 0; --axis) {
    const int64_t dimension = buffer.shape[axis];
    if (dimension < 0 || buffer.strides[axis] != expected_stride)
      return false;
    if (dimension != 0 &&
        elements > std::numeric_limits<int64_t>::max() / dimension)
      return false;
    elements *= dimension;
    if (dimension != 0 &&
        expected_stride > std::numeric_limits<int64_t>::max() / dimension)
      return false;
    expected_stride *= dimension;
  }
  if (elements != 0 && buffer.data == nullptr)
    return false;
  *count = elements;
  return true;
}

class ScalarKernel : public lmflow::Kernel {
public:
  explicit ScalarKernel(ScalarOperation operation) : operation_(operation) {}

  lmflow::Status Open(lmflow::Context &context) override {
    LMFLOW_RET_CHECK_MSG(context,
                         context.RequireOption("scalar", &scalar_) == LMFLOW_OK,
                         "options.scalar is required and must be numeric");
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context &context) override {
    LMFlowBuffer input{};
    LMFLOW_RET_CHECK_MSG(context, context.Input(0).AsBuffer(&input),
                         "input must be an LMFlowBuffer");
    int64_t count = 0;
    LMFLOW_RET_CHECK_MSG(context, InspectContiguousF32(input, &count),
                         "input must be a contiguous CPU f32 buffer");

    LMFlowBuffer output{};
    lmflow::Packet packet = lmflow::Packet::NewBufferUninitialized(
        input.ndim, input.shape, input.dtype, &output);
    LMFLOW_RET_CHECK_MSG(context, !packet.IsEmpty(),
                         "failed to allocate scalar output");
    const auto *source = static_cast<const float *>(input.data);
    auto *destination = static_cast<float *>(output.data);
    for (int64_t index = 0; index < count; ++index) {
      destination[index] = static_cast<float>(operation_ == ScalarOperation::Add
                                                  ? source[index] + scalar_
                                                  : source[index] * scalar_);
    }
    context.Emit(0, std::move(packet));
    return lmflow::Status::Ok();
  }

private:
  ScalarOperation operation_;
  double scalar_ = 0.0;
};

class AddScalarKernel final : public ScalarKernel {
public:
  AddScalarKernel() : ScalarKernel(ScalarOperation::Add) {}
  static void GetContract(lmflow::Contract &contract) {
    BufferContract(contract);
  }
};

class MultiplyScalarKernel final : public ScalarKernel {
public:
  MultiplyScalarKernel() : ScalarKernel(ScalarOperation::Multiply) {}
  static void GetContract(lmflow::Contract &contract) {
    BufferContract(contract);
  }
};
} // namespace

namespace {
lmflow::KernelRegistration<AddScalarKernel> g_register_AddScalarKernel("AddScalarKernel");
}  // namespace
namespace {
lmflow::KernelRegistration<MultiplyScalarKernel> g_register_MultiplyScalarKernel("MultiplyScalarKernel");
}  // namespace

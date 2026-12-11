// invert.cc —— 原地改写:CoW 省拷贝路径示范。TakeInput 取走输入后 MakeMutableBuffer,
// 连续且独占时零拷贝就地取反;被共享或带非连续 strides 时才复制,保证不污染其它分支。
#include <cstdint>

#include "kernel_api.hpp"

namespace {
class InvertKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetAny(0);
    c.OutputSetAny(0);
  }
  lmflow::Status Process(lmflow::Context& cc) override {
    // 关键第一步:把包从输入槽**取走**。否则上下文仍持一份引用,CoW 必然复制。
    lmflow::Packet p = cc.TakeInput(0);
    LMFlowBuffer src{};
    if (!p.AsBuffer(&src)) return LMFLOW_ERR_INVALID_ARG;
    if (src.dtype != LMFLOW_DTYPE_U8 || src.ndim < 2) return LMFLOW_ERR_INVALID_ARG;

    // MakeMutableBuffer preserves external strides for an exclusive writable
    // adoption.  A contiguous-only loop would then read/write the wrong
    // addresses (and can overrun broadcast or padded views), so materialize a
    // contiguous engine buffer first.  Contiguous inputs keep the zero-copy
    // path; copies also give overlapping/broadcast elements distinct storage.
    LMFlowBuffer buf{};
    if (!lmflow::BufferIsContiguous(src)) {
      // Keep a second payload reference alive so MakeMutableBuffer takes its
      // copy-on-write materialization path.  Replacing the Packet with a new
      // one would preserve the bytes but silently drop its metadata.
      lmflow::Packet shared = p.Clone();
      if (LMFlowStatus st = p.MakeMutableBuffer(&buf)) return st;
    } else {
      if (LMFlowStatus st = p.MakeMutableBuffer(&buf)) return st;
    }
    if (!lmflow::BufferIsContiguous(buf)) return LMFLOW_ERR_INVALID_ARG;

    size_t count = 1;
    for (int i = 0; i < buf.ndim; ++i) count *= static_cast<size_t>(buf.shape[i]);
    auto* bytes = static_cast<uint8_t*>(buf.data);
    for (size_t i = 0; i < count; ++i) bytes[i] = static_cast<uint8_t>(255 - bytes[i]);
    cc.Emit(0, std::move(p));
    return lmflow::Status::Ok();
  }
};
}  // namespace

namespace {
lmflow::KernelRegistration<InvertKernel> g_register_InvertKernel("InvertKernel");
}  // namespace

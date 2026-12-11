#include "lmflow/plugin.hpp"

namespace {

class PluginOtherKernel final : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_I64);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_I64);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    delta_ = cc.OptionI64("delta", 1);
    return LMFLOW_OK;
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    int64_t value = 0;
    if (!cc.Input(0).AsI64(&value)) return lmflow::Status::Ok();
    const int64_t delta = cc.OptionI64("delta", delta_);
    cc.Emit(0, lmflow::Packet::FromI64(value + delta));
    cc.CounterAdd("plugin.other_values", 1);
    return lmflow::Status::Ok();
  }

 private:
  int64_t delta_ = 1;
};

}  // namespace

LMFLOW_REGISTER_KERNEL_AS(PluginOtherKernel, "PluginOther")
LMFLOW_DEFINE_KERNEL_PLUGIN()

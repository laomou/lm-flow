// Test-only out-of-tree plugin used by the CLI integration test.
#include "lmflow/plugin.hpp"

#include <cstdint>

namespace {

struct PluginValue {
  int64_t value;
};

class PluginScaleKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& contract) {
    contract.InputSetBuiltin(0, LMFLOW_TYPE_I64);
    contract.OutputSetBuiltin(0, LMFLOW_TYPE_I64);
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    int64_t value = 0;
    if (!cc.Input(0).AsI64(&value)) return lmflow::Status::Ok();
    const int64_t delta = cc.OptionI64("delta", 0);
    cc.Emit(0, lmflow::Packet::FromI64(value + delta));
    cc.CounterAdd("plugin.scaled", 1);
    return lmflow::Status::Ok();
  }
};

class PluginTypedSourceKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& contract) {
    contract.OutputSet<PluginValue>(0);
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    cc.Emit(0, lmflow::Packet::Make(PluginValue{42}).At(0));
    cc.SourceDone();
    return lmflow::Status::Ok();
  }
};

class PluginTypedSinkKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& contract) {
    contract.InputSet<PluginValue>(0);
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    const auto* value = cc.Input(0).TryGet<PluginValue>();
    if (!value) return cc.Fail("PluginTypedSink received the wrong payload type");
    cc.CounterAdd("plugin.typed_values", value->value);
    return lmflow::Status::Ok();
  }
};

}  // namespace

LMFLOW_REGISTER_KERNEL_AS(PluginScaleKernel, "PluginScale")
LMFLOW_REGISTER_KERNEL_AS(PluginTypedSourceKernel, "PluginTypedSource")
LMFLOW_REGISTER_KERNEL_AS(PluginTypedSinkKernel, "PluginTypedSink")

LMFLOW_DEFINE_KERNEL_PLUGIN()

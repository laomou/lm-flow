#include "lmflow/plugin.hpp"

namespace {

class PluginExtraSource final : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& cc) {
    cc.OutputSet<int64_t>(0);
    cc.OutputSetBuiltin(0, LMFLOW_TYPE_I64);
  }

  lmflow::Status Open(lmflow::Context&) override { return lmflow::Status::Ok(); }

  lmflow::Status Process(lmflow::Context& cc) override {
    cc.Emit(0, lmflow::Packet::FromI64(7).At(0));
    cc.SourceDone();
    return lmflow::Status::Ok();
  }
};

LMFLOW_REGISTER_KERNEL_AS(PluginExtraSource, "PluginExtraSource");

}  // namespace

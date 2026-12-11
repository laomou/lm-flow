// scale.cc —— 参数化数值变换:读 options.factor,输出 输入×factor(示范读参数 + 类型声明)。
#include "kernel_api.hpp"

#include "integer_util.hpp"

namespace {
class ScaleKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_I64);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_I64);
  }
  lmflow::Status Open(lmflow::Context& cc) override {
    factor_ = cc.OptionI64("factor", 1);
    return lmflow::Status::Ok();
  }
  lmflow::Status Process(lmflow::Context& cc) override {
    int64_t v = 0;
    LMFLOW_RET_CHECK_MSG(cc, cc.Input(0).AsI64(&v), "input is not an integer packet");
    int64_t result = 0;
    LMFLOW_RET_CHECK_MSG(cc, lmflow_numeric::checked_mul_i64(v, factor_, result),
                         "integer multiplication overflow");
    cc.Emit(0, lmflow::Packet::FromI64(result));
    return lmflow::Status::Ok();
  }

 private:
  int64_t factor_ = 1;
};
}  // namespace

namespace {
lmflow::KernelRegistration<ScaleKernel> g_register_ScaleKernel("ScaleKernel");
}  // namespace

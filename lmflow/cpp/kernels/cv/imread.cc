#include <cstdint>
#include <cstring>
#include <string>

#include "image_io.hpp"
#include "../kernel_api.hpp"

namespace {
class ImreadKernel : public lmflow::Kernel {
public:
  static void GetContract(lmflow::Contract &c) {
    if (c.NumInputs() != 0)
      c.InputSetBuiltin(0, LMFLOW_TYPE_STR);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context &cc) override {
    const char *value = cc.OptionStr("color_order", "rgb");
    std::string error;
    if (!lmflow::detail::ParseColorOrder(value, &color_order_, &error)) {
      return cc.Fail(error.c_str());
    }

    source_mode_ = cc.NumInputs() == 0;
    if (cc.NumInputs() > 1)
      return cc.Fail("ImreadKernel accepts at most one input port");
    if (source_mode_) {
      if (!cc.HasOption("path"))
        return cc.Fail("ImreadKernel source mode requires options.path");
      const char *path = nullptr;
      if (cc.RequireOption("path", &path) != LMFLOW_OK)
        return cc.Fail("ImreadKernel options.path must be a string");
      if (!path || !*path)
        return cc.Fail("ImreadKernel source path must not be empty");
      source_path_ = path;
    } else if (cc.HasOption("path")) {
      return cc.Fail("ImreadKernel options.path is only valid in source mode "
                     "(zero input ports)");
    }
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context &cc) override {
    const char *path = source_path_.c_str();
    if (!source_mode_) {
      LMFLOW_RET_CHECK_MSG(cc, cc.Input(0).AsStr(&path),
                           "ImreadKernel input must be a string path");
      if (!path || !*path)
        return cc.Fail("ImreadKernel input path must not be empty");
    }

    lmflow::detail::DecodedImage image;
    std::string error;
    if (!lmflow::detail::ReadImage(path, color_order_, &image, &error)) {
      return cc.Fail(("ImreadKernel: " + error).c_str());
    }

    int64_t shape[3]{image.height, image.width, image.channels};
    const int32_t ndim = image.channels == 1 ? 2 : 3;
    LMFlowBuffer output{};
    lmflow::Packet packet =
        lmflow::Packet::NewBuffer(ndim, shape, LMFLOW_DTYPE_U8, &output);
    if (packet.IsEmpty())
      return cc.Fail(lmflow_last_error());
    std::memcpy(output.data, image.pixels.data(), image.pixels.size());
    cc.CounterAdd("images_read");
    cc.Emit(0, std::move(packet));
    if (source_mode_)
      cc.SourceDone();
    return lmflow::Status::Ok();
  }

private:
  lmflow::detail::ColorOrder color_order_ = lmflow::detail::ColorOrder::kRgb;
  bool source_mode_ = false;
  std::string source_path_;
};
} // namespace

namespace {
lmflow::KernelRegistration<ImreadKernel> g_register_ImreadKernel("ImreadKernel");
}  // namespace

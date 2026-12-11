#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "image_buffer.hpp"
#include "image_io.hpp"
#include "../kernel_api.hpp"

namespace {
class ImwriteKernel : public lmflow::Kernel {
public:
  static void GetContract(lmflow::Contract &c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context &cc) override {
    const char *path = nullptr;
    LMFLOW_RET_CHECK_MSG(
        cc, cc.RequireOption("path", &path) == LMFLOW_OK,
        "options.path missing or type mismatch (required option)");
    if (!path || !*path)
      return cc.Fail("options.path must not be empty");
    path_ = path;
    if (!lmflow::detail::HasSupportedImageExtension(path_)) {
      return cc.Fail("options.path must end in .png, .jpg, or .jpeg");
    }

    std::string error;
    if (!lmflow::detail::ParseColorOrder(cc.OptionStr("color_order", "rgb"),
                                         &color_order_, &error)) {
      return cc.Fail(error.c_str());
    }
    quality_ = cc.OptionI64("quality", 90);
    if (quality_ < 1 || quality_ > 100)
      return cc.Fail("options.quality must be in [1, 100]");
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context &cc) override {
    lmflow::Packet packet = cc.TakeInput(0);
    LMFlowBuffer buffer{};
    LMFLOW_RET_CHECK_MSG(cc, packet.AsBuffer(&buffer),
                         "ImwriteKernel input must be a BUFFER packet");
    lmflow::detail::ImageShape shape;
    std::vector<uint8_t> pixels;
    std::string error;
    if (!lmflow::detail::ReadImageBuffer(buffer, &shape, &pixels, &error)) {
      return cc.Fail(("ImwriteKernel: " + error).c_str());
    }
    if (!lmflow::detail::WriteImage(path_, pixels.data(), shape.width,
                                    shape.height, shape.channels, color_order_,
                                    static_cast<int>(quality_), &error)) {
      return cc.Fail(("ImwriteKernel: " + error).c_str());
    }

    cc.CounterAdd("images_written");
    cc.Emit(0, std::move(packet));
    return lmflow::Status::Ok();
  }

private:
  std::string path_;
  lmflow::detail::ColorOrder color_order_ = lmflow::detail::ColorOrder::kRgb;
  int64_t quality_ = 90;
};
} // namespace

namespace {
lmflow::KernelRegistration<ImwriteKernel> g_register_ImwriteKernel("ImwriteKernel");
}  // namespace

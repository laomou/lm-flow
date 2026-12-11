#include <cstdint>
#include <string>
#include <vector>

#include "image_buffer.hpp"
#include "image_io.hpp"
#include "../kernel_api.hpp"

namespace {
class ImencodeKernel : public lmflow::Kernel {
public:
  static void GetContract(lmflow::Contract &c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BYTES);
  }

  lmflow::Status Open(lmflow::Context &cc) override {
    const char *format = nullptr;
    LMFLOW_RET_CHECK_MSG(
        cc, cc.RequireOption("format", &format) == LMFLOW_OK,
        "options.format missing or type mismatch (required option)");
    if (!format || !*format)
      return cc.Fail("options.format must not be empty");
    format_ = format;

    std::string error;
    if (!lmflow::detail::IsSupportedImageFormat(format_, &error)) {
      return cc.Fail(error.c_str());
    }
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
    const auto &packet = cc.Input(0);
    LMFlowBuffer buffer{};
    LMFLOW_RET_CHECK_MSG(cc, packet.AsBuffer(&buffer),
                         "ImencodeKernel input must be a BUFFER packet");
    lmflow::detail::ImageShape shape;
    std::vector<uint8_t> pixels;
    std::string error;
    if (!lmflow::detail::ReadImageBuffer(buffer, &shape, &pixels, &error)) {
      return cc.Fail(("ImencodeKernel: " + error).c_str());
    }
    std::vector<uint8_t> encoded;
    if (!lmflow::detail::EncodeImage(pixels.data(), shape.width, shape.height,
                                     shape.channels, color_order_,
                                     static_cast<int>(quality_), format_,
                                     &encoded, &error)) {
      return cc.Fail(("ImencodeKernel: " + error).c_str());
    }

    cc.CounterAdd("images_encoded");
    cc.Emit(0, lmflow::Packet::FromBytes(encoded.data(), encoded.size())
                   .At(cc.InputTimestamp()));
    return lmflow::Status::Ok();
  }

private:
  std::string format_;
  lmflow::detail::ColorOrder color_order_ = lmflow::detail::ColorOrder::kRgb;
  int64_t quality_ = 90;
};
} // namespace

namespace {
lmflow::KernelRegistration<ImencodeKernel> g_register_ImencodeKernel("ImencodeKernel");
}  // namespace

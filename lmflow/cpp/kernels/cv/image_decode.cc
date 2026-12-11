#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "image_buffer.hpp"
#include "image_io.hpp"
#include "../kernel_api.hpp"

namespace {
class ImageDecodeKernel : public lmflow::Kernel {
public:
  static void GetContract(lmflow::Contract &c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BYTES);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context &cc) override {
    std::string error;
    if (!lmflow::detail::ParseColorOrder(cc.OptionStr("color_order", "rgb"),
                                         &color_order_, &error)) {
      return cc.Fail(error.c_str());
    }
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context &cc) override {
    const auto &packet = cc.Input(0);
    const void *raw_bytes = nullptr;
    size_t size = 0;
    LMFLOW_RET_CHECK_MSG(cc, packet.AsBytes(&raw_bytes, &size),
                         "ImageDecode input must be a BYTES packet");
    const auto *bytes = static_cast<const uint8_t *>(raw_bytes);
    lmflow::detail::DecodedImage image;
    std::string error;
    if (!lmflow::detail::DecodeImage(bytes, size, color_order_, &image,
                                     &error)) {
      return cc.Fail(("ImageDecode: " + error).c_str());
    }
    lmflow::detail::ImageShape shape{image.width, image.height, image.channels};
    LMFlowBuffer output{};
    lmflow::Packet decoded = lmflow::detail::NewImagePacket(shape, &output);
    if (decoded.IsEmpty())
      return cc.Fail(lmflow_last_error());
    std::memcpy(output.data, image.pixels.data(), image.pixels.size());

    cc.CounterAdd("images_decoded");
    cc.Emit(0, std::move(decoded).At(cc.InputTimestamp()));
    return lmflow::Status::Ok();
  }

private:
  lmflow::detail::ColorOrder color_order_ = lmflow::detail::ColorOrder::kRgb;
};
} // namespace

namespace {
lmflow::KernelRegistration<ImageDecodeKernel> g_register_ImageDecodeKernel("ImageDecode");
}  // namespace

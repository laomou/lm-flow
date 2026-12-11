#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "image_buffer.hpp"
#include "../kernel_api.hpp"

namespace {
class ImageToAsciiKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract &c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_STR);
  }

  lmflow::Status Open(lmflow::Context &cc) override {
    width_ = cc.OptionI64("width", 80);
    if (width_ <= 0 || width_ > 512)
      return cc.Fail("ImageToAscii options.width must be in [1, 512]");
    invert_ = cc.OptionBool("invert", false);
    const char *charset = cc.OptionStr("charset", " .:-=+*#%@");
    if (!charset || !*charset)
      return cc.Fail("ImageToAscii options.charset must not be empty");
    charset_.assign(charset);
    for (unsigned char c : charset_) {
      if (c < 32 || c > 126)
        return cc.Fail("ImageToAscii options.charset must contain printable ASCII only");
    }
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context &cc) override {
    lmflow::Packet packet = cc.TakeInput(0);
    LMFlowBuffer buffer{};
    LMFLOW_RET_CHECK_MSG(cc, packet.AsBuffer(&buffer),
                         "ImageToAscii input must be a BUFFER packet");
    lmflow::detail::ImageShape shape;
    std::vector<uint8_t> pixels;
    std::string error;
    if (!lmflow::detail::ReadImageBuffer(buffer, &shape, &pixels, &error))
      return cc.Fail(("ImageToAscii: " + error).c_str());

    const int output_width =
        static_cast<int>(std::min<int64_t>(width_, shape.width));
    const double scaled_height =
        (static_cast<double>(shape.height) * output_width / shape.width) * 0.5;
    int output_height = static_cast<int>(scaled_height + 0.5);
    output_height = std::max(1, std::min(output_height, shape.height));

    std::string art;
    art.reserve(static_cast<size_t>(output_width + 1) * output_height);
    for (int y = 0; y < output_height; ++y) {
      const int source_y = std::min(
          shape.height - 1,
          static_cast<int>((static_cast<int64_t>(y) * shape.height) /
                           output_height));
      for (int x = 0; x < output_width; ++x) {
        const int source_x = std::min(
            shape.width - 1,
            static_cast<int>((static_cast<int64_t>(x) * shape.width) /
                             output_width));
        const size_t offset =
            (static_cast<size_t>(source_y) * shape.width + source_x) *
            shape.channels;
        uint8_t luminance = pixels[offset];
        if (shape.channels >= 3) {
          const uint32_t r = pixels[offset];
          const uint32_t g = pixels[offset + 1];
          const uint32_t b = pixels[offset + 2];
          luminance = static_cast<uint8_t>((77 * r + 150 * g + 29 * b + 128) >> 8);
        }
        if (invert_) luminance = static_cast<uint8_t>(255 - luminance);
        const size_t charset_index =
            (static_cast<size_t>(luminance) * (charset_.size() - 1)) / 255;
        art.push_back(charset_[charset_index]);
      }
      art.push_back('\n');
    }

    lmflow::Packet output = lmflow::Packet::FromStr(art.c_str());
    if (output.IsEmpty()) return cc.Fail("ImageToAscii: failed to allocate output packet");
    cc.CounterAdd("frames_converted");
    cc.Emit(0, std::move(output).At(cc.InputTimestamp()));
    return lmflow::Status::Ok();
  }

 private:
  int64_t width_ = 80;
  bool invert_ = false;
  std::string charset_ = " .:-=+*#%@";
};
} // namespace

namespace {
lmflow::KernelRegistration<ImageToAsciiKernel> g_register_ImageToAsciiKernel("ImageToAscii");
} // namespace

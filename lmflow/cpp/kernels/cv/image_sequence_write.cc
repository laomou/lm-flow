#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "image_buffer.hpp"
#include "image_io.hpp"
#include "image_sequence.hpp"
#include "../kernel_api.hpp"

namespace {
class ImageSequenceWriteKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract &c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context &cc) override {
    const char *pattern = nullptr;
    if (cc.RequireOption("pattern", &pattern) != LMFLOW_OK || !pattern ||
        !*pattern) {
      return cc.Fail("ImageSequenceWrite requires options.pattern");
    }
    std::string error;
    if (!lmflow::detail::ParseSequencePattern(pattern, &pattern_, &error))
      return cc.Fail(("ImageSequenceWrite: " + error).c_str());

    next_index_ = cc.OptionI64("start", 0);
    step_ = cc.OptionI64("step", 1);
    if (next_index_ < 0)
      return cc.Fail("ImageSequenceWrite options.start must be non-negative");
    if (step_ <= 0)
      return cc.Fail("ImageSequenceWrite options.step must be positive");
    if (!lmflow::detail::ParseColorOrder(cc.OptionStr("color_order", "rgb"),
                                         &color_order_, &error)) {
      return cc.Fail(error.c_str());
    }
    quality_ = cc.OptionI64("quality", 90);
    if (quality_ < 1 || quality_ > 100)
      return cc.Fail("ImageSequenceWrite options.quality must be in [1, 100]");
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context &cc) override {
    lmflow::Packet packet = cc.TakeInput(0);
    LMFlowBuffer buffer{};
    LMFLOW_RET_CHECK_MSG(cc, packet.AsBuffer(&buffer),
                         "ImageSequenceWrite input must be a BUFFER packet");
    lmflow::detail::ImageShape shape;
    std::vector<uint8_t> pixels;
    std::string error;
    if (!lmflow::detail::ReadImageBuffer(buffer, &shape, &pixels, &error))
      return cc.Fail(("ImageSequenceWrite: " + error).c_str());

    const std::string path =
        lmflow::detail::FormatSequencePath(pattern_, next_index_);
    const std::filesystem::path output_path(path);
    const std::filesystem::path parent = output_path.parent_path();
    if (!parent.empty()) {
      std::error_code ec;
      std::filesystem::create_directories(parent, ec);
      if (ec)
        return cc.Fail(("ImageSequenceWrite: cannot create directory " +
                        parent.string() + ": " + ec.message()).c_str());
    }
    if (!lmflow::detail::WriteImage(path, pixels.data(), shape.width,
                                    shape.height, shape.channels, color_order_,
                                    static_cast<int>(quality_), &error)) {
      return cc.Fail(("ImageSequenceWrite: " + path + ": " + error).c_str());
    }

    cc.CounterAdd("images_written");
    if (next_index_ > std::numeric_limits<int64_t>::max() - step_)
      return cc.Fail("ImageSequenceWrite sequence index overflow");
    next_index_ += step_;
    return lmflow::Status::Ok();
  }

 private:
  lmflow::detail::SequencePattern pattern_;
  lmflow::detail::ColorOrder color_order_ = lmflow::detail::ColorOrder::kRgb;
  int64_t next_index_ = 0;
  int64_t step_ = 1;
  int64_t quality_ = 90;
};
} // namespace

namespace {
lmflow::KernelRegistration<ImageSequenceWriteKernel>
    g_register_ImageSequenceWriteKernel("ImageSequenceWrite");
} // namespace

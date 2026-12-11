#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "image_buffer.hpp"
#include "image_geometry.hpp"
#include "../kernel_api.hpp"

namespace {
class ResizeKernel : public lmflow::Kernel {
public:
  static void GetContract(lmflow::Contract &c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context &cc) override {
    LMFLOW_RET_CHECK_MSG(
        cc, cc.RequireOption("width", &width_) == LMFLOW_OK,
        "options.width missing or type mismatch (required option)");
    LMFLOW_RET_CHECK_MSG(
        cc, cc.RequireOption("height", &height_) == LMFLOW_OK,
        "options.height missing or type mismatch (required option)");
    if (width_ <= 0 || height_ <= 0)
      return cc.Fail("resize width and height must be positive");
    if (width_ > std::numeric_limits<int>::max() ||
        height_ > std::numeric_limits<int>::max()) {
      return cc.Fail(
          "resize width and height exceed the supported integer range");
    }
    const char *interpolation = nullptr;
    if (cc.HasOption("interpolation")) {
      LMFLOW_RET_CHECK_MSG(
          cc, cc.RequireOption("interpolation", &interpolation) == LMFLOW_OK,
          "options.interpolation must be a string");
      if (std::string(interpolation) != "nearest") {
        return cc.Fail("options.interpolation must be 'nearest'");
      }
    }
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context &cc) override {
    const auto &packet = cc.Input(0);
    LMFlowBuffer buffer{};
    LMFLOW_RET_CHECK_MSG(cc, packet.AsBuffer(&buffer),
                         "ResizeKernel input must be a BUFFER packet");
    lmflow::detail::ImageShape shape;
    std::vector<uint8_t> pixels;
    std::string error;
    if (!lmflow::detail::ReadImageBuffer(buffer, &shape, &pixels, &error)) {
      return cc.Fail(("ResizeKernel: " + error).c_str());
    }
    std::vector<uint8_t> resized;
    if (!lmflow::detail::ResizeImage(pixels.data(), shape.width, shape.height,
                                     shape.channels, static_cast<int>(width_),
                                     static_cast<int>(height_), &resized,
                                     &error)) {
      return cc.Fail(("ResizeKernel: " + error).c_str());
    }
    lmflow::detail::ImageShape output_shape{
        static_cast<int>(width_), static_cast<int>(height_), shape.channels};
    LMFlowBuffer output{};
    lmflow::Packet result =
        lmflow::detail::NewImagePacket(output_shape, &output);
    if (result.IsEmpty())
      return cc.Fail(lmflow_last_error());
    std::memcpy(output.data, resized.data(), resized.size());
    cc.CounterAdd("images_resized");
    cc.Emit(0, std::move(result).At(cc.InputTimestamp()));
    return lmflow::Status::Ok();
  }

private:
  int64_t width_ = 0;
  int64_t height_ = 0;
};
} // namespace

namespace {
lmflow::KernelRegistration<ResizeKernel> g_register_ResizeKernel("ResizeKernel");
}  // namespace

#include <limits>
#include <exception>
#include <string>

#include <opencv2/imgcodecs.hpp>

#include "lmflow/opencv.hpp"
#include "image_io_common.hpp"

namespace {

class ImDecodeKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BYTES);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    flags_ = lmflow::image_io::ReadFlags(cc);
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    lmflow::Packet packet = cc.TakeInput(0);
    if (packet.IsEmpty()) return cc.Fail("imdecode failed: input is empty");
    const void* bytes = nullptr;
    size_t size = 0;
    if (!packet.AsBytes(&bytes, &size) || bytes == nullptr || size == 0) {
      return cc.Fail("imdecode failed: input is not non-empty encoded BYTES");
    }
    if (size > static_cast<size_t>(std::numeric_limits<int>::max())) {
      return cc.Fail("imdecode failed: encoded input is too large");
    }
    try {
      cv::Mat encoded(1, static_cast<int>(size), CV_8U, const_cast<void*>(bytes));
      cv::Mat image = cv::imdecode(encoded, flags_);
      if (image.empty()) return cc.Fail("imdecode failed: cannot decode image bytes");
      lmflow::Packet output = lmflow::AdoptMat(std::move(image));
      lmflow::image_io::CopyMetadata(packet, output);
      cc.Emit(0, std::move(output));
      cc.CounterAdd("images_decoded");
      return lmflow::Status::Ok();
    } catch (const std::exception& error) {
      return cc.Fail(("imdecode failed: " + std::string(error.what())).c_str());
    }
  }

 private:
  int flags_ = cv::IMREAD_COLOR;
};

}  // namespace

LMFLOW_REGISTER_KERNEL(ImDecodeKernel)

#include <exception>
#include <string>

#include <opencv2/imgcodecs.hpp>

#include "lmflow/opencv.hpp"
#include "image_io_common.hpp"

namespace {

class ImWriteKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    path_ = lmflow::image_io::RequiredString(cc, "path");
    params_ = lmflow::image_io::ReadParams(cc);
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    lmflow::Packet packet = cc.TakeInput(0);
    if (packet.IsEmpty()) return cc.Fail("imwrite failed: input is empty");
    try {
      const cv::Mat image = lmflow::CvView(packet);
      if (image.empty()) return cc.Fail("imwrite failed: input image is empty");
      if (!cv::imwrite(path_, image, params_)) {
        return cc.Fail(("imwrite failed: cannot write image '" + path_ + "'").c_str());
      }
      cc.CounterAdd("images_written");
      return lmflow::Status::Ok();
    } catch (const std::exception& error) {
      return cc.Fail(("imwrite failed: " + std::string(error.what())).c_str());
    }
  }

 private:
  std::string path_;
  std::vector<int> params_;
};

}  // namespace

LMFLOW_REGISTER_KERNEL(ImWriteKernel)

#include <exception>
#include <string>

#include <opencv2/imgcodecs.hpp>

#include "lmflow/opencv.hpp"
#include "image_io_common.hpp"

namespace {

class ImReadKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    path_ = lmflow::image_io::RequiredString(cc, "path");
    flags_ = lmflow::image_io::ReadFlags(cc);
    emitted_ = false;
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    if (emitted_) {
      cc.SourceDone();
      return lmflow::Status::Ok();
    }
    try {
      cv::Mat image = cv::imread(path_, flags_);
      if (image.empty()) {
        return cc.Fail(("imread failed: cannot read image '" + path_ + "'").c_str());
      }
      cc.Emit(0, lmflow::AdoptMat(std::move(image)));
      emitted_ = true;
      cc.CounterAdd("images_read");
      return lmflow::Status::Ok();
    } catch (const std::exception& error) {
      return cc.Fail(("imread failed: " + std::string(error.what())).c_str());
    }
  }

 private:
  std::string path_;
  int flags_ = cv::IMREAD_COLOR;
  bool emitted_ = false;
};

}  // namespace

LMFLOW_REGISTER_KERNEL(ImReadKernel)

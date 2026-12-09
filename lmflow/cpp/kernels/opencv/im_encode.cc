#include <exception>
#include <string>

#include <opencv2/imgcodecs.hpp>

#include "lmflow/opencv.hpp"
#include "image_io_common.hpp"

namespace {

class ImEncodeKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BYTES);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    extension_ = lmflow::image_io::RequiredString(cc, "ext");
    if (extension_.front() != '.') extension_.insert(extension_.begin(), '.');
    params_ = lmflow::image_io::ReadParams(cc);
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    lmflow::Packet packet = cc.TakeInput(0);
    if (packet.IsEmpty()) return cc.Fail("imencode failed: input is empty");
    try {
      const cv::Mat image = lmflow::CvView(packet);
      if (image.empty()) return cc.Fail("imencode failed: input image is empty");
      std::vector<uchar> encoded;
      if (!cv::imencode(extension_, image, encoded, params_)) {
        return cc.Fail(("imencode failed: extension '" + extension_ + "' is unsupported").c_str());
      }
      lmflow::Packet output = lmflow::Packet::FromBytes(encoded.data(), encoded.size());
      lmflow::image_io::CopyMetadata(packet, output);
      cc.Emit(0, std::move(output));
      cc.CounterAdd("images_encoded");
      return lmflow::Status::Ok();
    } catch (const std::exception& error) {
      return cc.Fail(("imencode failed: " + std::string(error.what())).c_str());
    }
  }

 private:
  std::string extension_;
  std::vector<int> params_;
};

}  // namespace

LMFLOW_REGISTER_KERNEL(ImEncodeKernel)

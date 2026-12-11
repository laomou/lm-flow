#include <memory>
#include <string>
#include <vector>

#include "ffmpeg/video_ffmpeg.hpp"

namespace {
class VideoEncodeKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BYTES);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    const char* format = nullptr;
    if (cc.RequireOption("format", &format) != LMFLOW_OK || !format || !*format)
      return cc.Fail("VideoEncode requires option format");
    const std::string selected(format);
    if (selected == "h264") {
      encoder_ = std::make_unique<lmflow::ffmpeg::VideoEncoder>(AV_CODEC_ID_H264, "mp4");
    } else if (selected == "h265") {
      encoder_ = std::make_unique<lmflow::ffmpeg::VideoEncoder>(AV_CODEC_ID_H265, "mp4");
    } else {
      return cc.Fail(
          ("VideoEncode option format must be h264 or h265, got " + selected)
              .c_str());
    }
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    lmflow::Packet input = cc.TakeInput(0);
    lmflow::ffmpeg::VideoFrame frame;
    std::string error;
    if (!lmflow::ffmpeg::ExtractVideoPacket(input, &frame, &error))
      return cc.Fail(("VideoEncode: " + error).c_str());
    if (!encoder_->AddFrame(frame, &error))
      return cc.Fail(("VideoEncode: " + error).c_str());
    cc.CounterAdd("video.frames_encoded", 1);
    return lmflow::Status::Ok();
  }

  lmflow::Status Close(lmflow::Context& cc) override {
    if (cc.CloseReason() != LMFLOW_CLOSE_NORMAL || !encoder_)
      return lmflow::Status::Ok();
    std::vector<uint8_t> bytes;
    std::string error;
    if (!encoder_->Finish(&bytes, &error))
      return cc.Fail(("VideoEncode: " + error).c_str());
    lmflow::Packet packet =
        lmflow::ffmpeg::MakeBytesPacket(bytes).At(LMFLOW_TS_POST_STREAM);
    if (packet.IsEmpty()) return cc.Fail("VideoEncode: failed to allocate output packet");
    cc.Emit(0, std::move(packet));
    cc.CounterAdd("video.bytes_encoded", static_cast<int64_t>(bytes.size()));
    return lmflow::Status::Ok();
  }

 private:
  std::unique_ptr<lmflow::ffmpeg::VideoEncoder> encoder_;
};
}  // namespace

namespace {
lmflow::KernelRegistration<VideoEncodeKernel> g_register_VideoEncodeKernel("VideoEncode");
}  // namespace

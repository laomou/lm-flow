#include <memory>
#include <string>
#include <vector>

#include "ffmpeg/video_ffmpeg.hpp"
#include "lmflow/flow.hpp"

namespace {
class VideoEncodeH265Kernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BYTES);
  }

  lmflow::Status Open(lmflow::Context&) override {
    encoder_ = std::make_unique<lmflow::ffmpeg::VideoEncoder>(AV_CODEC_ID_H265, "mp4");
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    lmflow::Packet input = cc.TakeInput(0);
    lmflow::ffmpeg::VideoFrame frame;
    std::string error;
    if (!lmflow::ffmpeg::ExtractVideoPacket(input, &frame, &error))
      return cc.Fail(("VideoEncodeH265: " + error).c_str());
    if (!encoder_->AddFrame(frame, &error))
      return cc.Fail(("VideoEncodeH265: " + error).c_str());
    cc.CounterAdd("video.frames_encoded", 1);
    return lmflow::Status::Ok();
  }

  lmflow::Status Close(lmflow::Context& cc) override {
    if (cc.CloseReason() != LMFLOW_CLOSE_NORMAL || !encoder_)
      return lmflow::Status::Ok();
    std::vector<uint8_t> bytes;
    std::string error;
    if (!encoder_->Finish(&bytes, &error))
      return cc.Fail(("VideoEncodeH265: " + error).c_str());
    lmflow::Packet packet =
        lmflow::ffmpeg::MakeBytesPacket(bytes).At(LMFLOW_TS_POST_STREAM);
    if (packet.IsEmpty()) return cc.Fail("VideoEncodeH265: failed to allocate output packet");
    cc.Emit(0, std::move(packet));
    cc.CounterAdd("video.bytes_encoded", static_cast<int64_t>(bytes.size()));
    return lmflow::Status::Ok();
  }

 private:
  std::unique_ptr<lmflow::ffmpeg::VideoEncoder> encoder_;
};
}  // namespace

LMFLOW_REGISTER_KERNEL_AS(VideoEncodeH265Kernel, "VideoEncodeH265")

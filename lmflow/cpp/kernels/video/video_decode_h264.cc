#include <string>
#include <vector>

#include "ffmpeg/video_ffmpeg.hpp"
#include "lmflow/flow.hpp"

namespace {
class VideoDecodeH264Kernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BYTES);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    lmflow::Packet input = cc.TakeInput(0);
    std::vector<uint8_t> bytes;
    if (!lmflow::ffmpeg::ReadBytesPacket(input, &bytes))
      return cc.Fail("VideoDecodeH264 input must be a BYTES packet");
    lmflow::ffmpeg::VideoDecoder decoder;
    std::string error;
    if (!decoder.OpenMemory(bytes, &error, AV_CODEC_ID_H264))
      return cc.Fail(("VideoDecodeH264: " + error).c_str());
    for (;;) {
      lmflow::ffmpeg::VideoFrame frame;
      bool eof = false;
      if (!decoder.NextFrame(&frame, &eof, &error))
        return cc.Fail(("VideoDecodeH264: " + error).c_str());
      if (eof) break;
      lmflow::Packet packet = lmflow::ffmpeg::MakeVideoPacket(frame);
      if (packet.IsEmpty())
        return cc.Fail("VideoDecodeH264: failed to allocate output buffer");
      cc.Emit(0, std::move(packet));
      cc.CounterAdd("video.frames_decoded", 1);
    }
    return lmflow::Status::Ok();
  }
};
}  // namespace

LMFLOW_REGISTER_KERNEL_AS(VideoDecodeH264Kernel, "VideoDecodeH264")

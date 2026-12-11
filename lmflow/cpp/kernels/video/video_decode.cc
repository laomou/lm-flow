#include <string>
#include <vector>

#include "ffmpeg/video_ffmpeg.hpp"

namespace {
class VideoDecodeKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BYTES);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    const char* format = nullptr;
    if (cc.RequireOption("format", &format) != LMFLOW_OK || !format || !*format)
      return cc.Fail("VideoDecode requires option format");
    const std::string selected(format);
    if (selected == "h264") {
      codec_id_ = AV_CODEC_ID_H264;
    } else if (selected == "h265") {
      codec_id_ = AV_CODEC_ID_H265;
    } else {
      return cc.Fail(
          ("VideoDecode option format must be h264 or h265, got " + selected)
              .c_str());
    }
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    lmflow::Packet input = cc.TakeInput(0);
    std::vector<uint8_t> bytes;
    if (!lmflow::ffmpeg::ReadBytesPacket(input, &bytes))
      return cc.Fail("VideoDecode input must be a BYTES packet");
    lmflow::ffmpeg::VideoDecoder decoder;
    std::string error;
    if (!decoder.OpenMemory(bytes, &error, codec_id_))
      return cc.Fail(("VideoDecode: " + error).c_str());
    for (;;) {
      lmflow::ffmpeg::VideoFrame frame;
      bool eof = false;
      if (!decoder.NextFrame(&frame, &eof, &error))
        return cc.Fail(("VideoDecode: " + error).c_str());
      if (eof) break;
      lmflow::Packet packet = lmflow::ffmpeg::MakeVideoPacket(frame);
      if (packet.IsEmpty())
        return cc.Fail("VideoDecode: failed to allocate output buffer");
      cc.Emit(0, std::move(packet));
      cc.CounterAdd("video.frames_decoded", 1);
    }
    return lmflow::Status::Ok();
  }

 private:
  AVCodecID codec_id_ = AV_CODEC_ID_NONE;
};
}  // namespace

namespace {
lmflow::KernelRegistration<VideoDecodeKernel> g_register_VideoDecodeKernel("VideoDecode");
}  // namespace

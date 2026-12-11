#include <string>
#include <vector>

#include "ffmpeg/audio_ffmpeg.hpp"

namespace {
class AudioDecodeKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BYTES);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    const char* format = nullptr;
    if (cc.RequireOption("format", &format) != LMFLOW_OK || !format || !*format)
      return cc.Fail("AudioDecode requires option format");
    std::string option_error;
    if (!lmflow::ffmpeg::ReadOptionalIntOption(cc, "sample_rate", &sample_rate_,
                                               &option_error) ||
        !lmflow::ffmpeg::ReadOptionalIntOption(cc, "channels", &channels_,
                                               &option_error)) {
      return cc.Fail(option_error.c_str());
    }
    if (sample_rate_ < 0 || channels_ < 0)
      return cc.Fail("AudioDecode options must be non-negative");
    const std::string selected(format);
    if (selected == "mp3") {
      codec_id_ = AV_CODEC_ID_MP3;
      format_name_ = nullptr;
    } else if (selected == "wav") {
      codec_id_ = AV_CODEC_ID_NONE;
      format_name_ = "wav";
    } else {
      return cc.Fail(
          ("AudioDecode option format must be mp3 or wav, got " + selected)
              .c_str());
    }
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    lmflow::Packet input = cc.TakeInput(0);
    std::vector<uint8_t> bytes;
    if (!lmflow::ffmpeg::ReadBytesPacket(input, &bytes))
      return cc.Fail("AudioDecode input must be a BYTES packet");
    lmflow::ffmpeg::AudioDecoder decoder;
    std::string error;
    if (!decoder.OpenMemory(bytes, sample_rate_, channels_, &error, codec_id_,
                            format_name_))
      return cc.Fail(("AudioDecode: " + error).c_str());
    for (;;) {
      lmflow::ffmpeg::AudioFrame frame;
      bool eof = false;
      if (!decoder.NextFrame(&frame, &eof, &error))
        return cc.Fail(("AudioDecode: " + error).c_str());
      if (eof) break;
      if (frame.samples.empty()) continue;
      lmflow::Packet packet = lmflow::ffmpeg::MakeAudioPacket(frame);
      if (packet.IsEmpty())
        return cc.Fail("AudioDecode: failed to allocate output buffer");
      cc.Emit(0, std::move(packet));
      cc.CounterAdd("audio.frames_decoded",
                    static_cast<int64_t>(frame.samples.size() / frame.channels));
    }
    return lmflow::Status::Ok();
  }

 private:
  AVCodecID codec_id_ = AV_CODEC_ID_NONE;
  const char* format_name_ = nullptr;
  int sample_rate_ = 0;
  int channels_ = 0;
};
}  // namespace

namespace {
lmflow::KernelRegistration<AudioDecodeKernel> g_register_AudioDecodeKernel("AudioDecode");
}  // namespace

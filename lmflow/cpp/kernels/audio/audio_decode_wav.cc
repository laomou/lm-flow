#include <string>
#include <vector>

#include "ffmpeg/audio_ffmpeg.hpp"
#include "lmflow/flow.hpp"

namespace {
class AudioDecodeWavKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BYTES);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    std::string option_error;
    if (!lmflow::ffmpeg::ReadOptionalIntOption(cc, "sample_rate", &sample_rate_,
                                               &option_error) ||
        !lmflow::ffmpeg::ReadOptionalIntOption(cc, "channels", &channels_,
                                               &option_error)) {
      return cc.Fail(option_error.c_str());
    }
    if (sample_rate_ < 0 || channels_ < 0)
      return cc.Fail("AudioDecodeWav options must be non-negative");
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    lmflow::Packet input = cc.TakeInput(0);
    std::vector<uint8_t> bytes;
    if (!lmflow::ffmpeg::ReadBytesPacket(input, &bytes))
      return cc.Fail("AudioDecodeWav input must be a BYTES packet");
    lmflow::ffmpeg::AudioDecoder decoder;
    std::string error;
    if (!decoder.OpenMemory(bytes, sample_rate_, channels_, &error,
                            AV_CODEC_ID_NONE, "wav"))
      return cc.Fail(("AudioDecodeWav: " + error).c_str());
    for (;;) {
      lmflow::ffmpeg::AudioFrame frame;
      bool eof = false;
      if (!decoder.NextFrame(&frame, &eof, &error))
        return cc.Fail(("AudioDecodeWav: " + error).c_str());
      if (eof) break;
      if (frame.samples.empty()) continue;
      lmflow::Packet packet = lmflow::ffmpeg::MakeAudioPacket(frame);
      if (packet.IsEmpty())
        return cc.Fail("AudioDecodeWav: failed to allocate output buffer");
      cc.Emit(0, std::move(packet));
      cc.CounterAdd("audio.frames_decoded",
                    static_cast<int64_t>(frame.samples.size() / frame.channels));
    }
    return lmflow::Status::Ok();
  }

 private:
  int sample_rate_ = 0;
  int channels_ = 0;
};
}  // namespace

LMFLOW_REGISTER_KERNEL_AS(AudioDecodeWavKernel, "AudioDecodeWav")

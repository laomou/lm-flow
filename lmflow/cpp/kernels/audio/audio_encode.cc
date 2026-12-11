#include <memory>
#include <string>
#include <vector>

#include "ffmpeg/audio_ffmpeg.hpp"

namespace {
class AudioEncodeKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BYTES);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    const char* format = nullptr;
    if (cc.RequireOption("format", &format) != LMFLOW_OK || !format || !*format)
      return cc.Fail("AudioEncode requires option format");
    const std::string selected(format);
    if (selected == "mp3") {
      encoder_ = std::make_unique<lmflow::ffmpeg::AudioEncoder>(AV_CODEC_ID_MP3, "mp3");
    } else if (selected == "wav") {
      encoder_ = std::make_unique<lmflow::ffmpeg::AudioEncoder>(
          AV_CODEC_ID_PCM_S16LE, "wav");
    } else {
      return cc.Fail(
          ("AudioEncode option format must be mp3 or wav, got " + selected)
              .c_str());
    }
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    lmflow::Packet input = cc.TakeInput(0);
    lmflow::ffmpeg::AudioFrame frame;
    std::string error;
    if (!lmflow::ffmpeg::ExtractAudioPacket(input, &frame, &error))
      return cc.Fail(("AudioEncode: " + error).c_str());
    if (!encoder_->AddFrame(frame, &error))
      return cc.Fail(("AudioEncode: " + error).c_str());
    has_frames_ = true;
    cc.CounterAdd("audio.frames_encoded",
                  static_cast<int64_t>(frame.samples.size() / frame.channels));
    return lmflow::Status::Ok();
  }

  lmflow::Status Close(lmflow::Context& cc) override {
    if (cc.CloseReason() != LMFLOW_CLOSE_NORMAL || !has_frames_ || !encoder_)
      return lmflow::Status::Ok();
    std::vector<uint8_t> bytes;
    std::string error;
    if (!encoder_->Finish(&bytes, &error))
      return cc.Fail(("AudioEncode: " + error).c_str());
    lmflow::Packet packet =
        lmflow::ffmpeg::MakeBytesPacket(bytes).At(LMFLOW_TS_POST_STREAM);
    if (packet.IsEmpty()) return cc.Fail("AudioEncode: failed to allocate output packet");
    cc.Emit(0, std::move(packet));
    cc.CounterAdd("audio.bytes_encoded", static_cast<int64_t>(bytes.size()));
    return lmflow::Status::Ok();
  }

 private:
  std::unique_ptr<lmflow::ffmpeg::AudioEncoder> encoder_;
  bool has_frames_ = false;
};
}  // namespace

namespace {
lmflow::KernelRegistration<AudioEncodeKernel> g_register_AudioEncodeKernel("AudioEncode");
}  // namespace

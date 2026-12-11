#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>

#include "ffmpeg/audio_ffmpeg.hpp"

namespace {
class AudioCaptureKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    input_format_ = cc.OptionStr("input_format", lmflow::ffmpeg::DefaultAudioInputFormat());
    const char* path = nullptr;
    if (cc.RequireOption("path", &path) != LMFLOW_OK || !path || !*path)
      return cc.Fail("options.path is required for AudioCapture");
    path_ = path;
    std::string option_error;
    if (!lmflow::ffmpeg::ReadOptionalIntOption(cc, "sample_rate", &sample_rate_,
                                               &option_error) ||
        !lmflow::ffmpeg::ReadOptionalIntOption(cc, "channels", &channels_,
                                               &option_error)) {
      return cc.Fail(option_error.c_str());
    }
    duration_ms_ = cc.OptionI64("duration_ms", 0);
    max_frames_ = cc.OptionI64("max_frames", 0);
    if (sample_rate_ < 0 || channels_ < 0 || duration_ms_ < 0 || max_frames_ < 0)
      return cc.Fail("AudioCapture options must be non-negative");
    std::string error;
    if (!decoder_.OpenDevice(input_format_.c_str(), path_.c_str(), sample_rate_,
                             channels_, &error)) {
      return cc.Fail(("AudioCapture: " + error).c_str());
    }
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    if (done_) {
      cc.SourceDone();
      return lmflow::Status::Ok();
    }
    lmflow::ffmpeg::AudioFrame frame;
    bool eof = false;
    std::string error;
    if (!decoder_.NextFrame(&frame, &eof, &error))
      return cc.Fail(("AudioCapture: " + error).c_str());
    if (eof) {
      done_ = true;
      cc.SourceDone();
      return lmflow::Status::Ok();
    }

    int64_t frames = static_cast<int64_t>(frame.samples.size() / frame.channels);
    if (max_frames_ > 0)
      frames = std::min(frames, max_frames_ - captured_frames_);
    if (duration_ms_ > 0) {
      const int64_t limit = DurationLimitFrames(frame.sample_rate);
      frames = std::min(frames, limit - captured_frames_);
    }
    if (frames <= 0) {
      done_ = true;
      cc.SourceDone();
      return lmflow::Status::Ok();
    }
    if (frames < static_cast<int64_t>(frame.samples.size() / frame.channels))
      frame.samples.resize(static_cast<size_t>(frames * frame.channels));
    lmflow::Packet packet = lmflow::ffmpeg::MakeAudioPacket(frame);
    if (packet.IsEmpty()) return cc.Fail("AudioCapture: failed to allocate output buffer");
    cc.Emit(0, std::move(packet));
    cc.CounterAdd("audio.frames", frames);
    captured_frames_ += frames;
    if ((max_frames_ > 0 && captured_frames_ >= max_frames_) ||
        (duration_ms_ > 0 &&
         captured_frames_ >= DurationLimitFrames(frame.sample_rate))) {
      done_ = true;
    }
    return lmflow::Status::Ok();
  }

 private:
  int64_t DurationLimitFrames(int sample_rate) const {
    if (duration_ms_ <= 0 || sample_rate <= 0) return 0;
    const int64_t limit = av_rescale_q_rnd(
        duration_ms_, AVRational{1, 1000}, AVRational{1, sample_rate}, AV_ROUND_UP);
    return limit < 0 ? std::numeric_limits<int64_t>::max() : limit;
  }

  lmflow::ffmpeg::AudioDecoder decoder_;
  std::string input_format_;
  std::string path_;
  int sample_rate_ = 0;
  int channels_ = 0;
  int64_t duration_ms_ = 0;
  int64_t max_frames_ = 0;
  int64_t captured_frames_ = 0;
  bool done_ = false;
};
}  // namespace

namespace {
lmflow::KernelRegistration<AudioCaptureKernel> g_register_AudioCaptureKernel("AudioCapture");
}  // namespace

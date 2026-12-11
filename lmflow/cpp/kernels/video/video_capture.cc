#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>

#include "ffmpeg/video_ffmpeg.hpp"

namespace {
class VideoCaptureKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    input_format_ = cc.OptionStr("input_format", lmflow::ffmpeg::DefaultVideoInputFormat());
    const char* path = nullptr;
    if (cc.RequireOption("path", &path) != LMFLOW_OK || !path || !*path)
      return cc.Fail("options.path is required for VideoCapture");
    path_ = path;
    duration_ms_ = cc.OptionI64("duration_ms", 0);
    max_frames_ = cc.OptionI64("max_frames", 0);
    if (duration_ms_ < 0 || max_frames_ < 0)
      return cc.Fail("VideoCapture options must be non-negative");
    std::string error;
    if (!decoder_.OpenDevice(input_format_.c_str(), path_.c_str(), &error))
      return cc.Fail(("VideoCapture: " + error).c_str());
    started_at_ = std::chrono::steady_clock::now();
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    if (done_) {
      cc.SourceDone();
      return lmflow::Status::Ok();
    }
    if ((max_frames_ > 0 && captured_frames_ >= max_frames_) ||
        DurationReached()) {
      done_ = true;
      cc.SourceDone();
      return lmflow::Status::Ok();
    }
    lmflow::ffmpeg::VideoFrame frame;
    bool eof = false;
    std::string error;
    if (!decoder_.NextFrame(&frame, &eof, &error))
      return cc.Fail(("VideoCapture: " + error).c_str());
    if (eof) {
      done_ = true;
      cc.SourceDone();
      return lmflow::Status::Ok();
    }
    lmflow::Packet packet = lmflow::ffmpeg::MakeVideoPacket(frame);
    if (packet.IsEmpty()) return cc.Fail("VideoCapture: failed to allocate output buffer");
    cc.Emit(0, std::move(packet));
    cc.CounterAdd("video.frames", 1);
    ++captured_frames_;
    if ((max_frames_ > 0 && captured_frames_ >= max_frames_) ||
        DurationReached()) {
      done_ = true;
    }
    return lmflow::Status::Ok();
  }

 private:
  bool DurationReached() const {
    if (duration_ms_ <= 0) return false;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started_at_);
    return elapsed.count() >= duration_ms_;
  }

  lmflow::ffmpeg::VideoDecoder decoder_;
  std::string input_format_;
  std::string path_;
  int64_t duration_ms_ = 0;
  int64_t max_frames_ = 0;
  int64_t captured_frames_ = 0;
  std::chrono::steady_clock::time_point started_at_{};
  bool done_ = false;
};
}  // namespace

namespace {
lmflow::KernelRegistration<VideoCaptureKernel> g_register_VideoCaptureKernel("VideoCapture");
}  // namespace

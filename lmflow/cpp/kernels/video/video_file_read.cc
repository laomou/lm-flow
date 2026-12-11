#include <string>
#include <vector>

#include "ffmpeg/ffmpeg_common.hpp"

namespace {
class VideoFileReadKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BYTES);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    const char* path = nullptr;
    if (cc.RequireOption("path", &path) != LMFLOW_OK || !path || !*path)
      return cc.Fail("options.path is required for VideoFileRead");
    path_ = path;
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    if (emitted_) {
      cc.SourceDone();
      return lmflow::Status::Ok();
    }
    std::vector<uint8_t> bytes;
    std::string error;
    if (!lmflow::ffmpeg::ReadFile(path_, &bytes, &error))
      return cc.Fail(("VideoFileRead: " + error).c_str());
    lmflow::Packet packet = lmflow::ffmpeg::MakeBytesPacket(bytes);
    if (packet.IsEmpty()) return cc.Fail("VideoFileRead: failed to allocate output packet");
    cc.Emit(0, std::move(packet));
    cc.CounterAdd("video.bytes_read", static_cast<int64_t>(bytes.size()));
    emitted_ = true;
    return lmflow::Status::Ok();
  }

 private:
  std::string path_;
  bool emitted_ = false;
};
}  // namespace

namespace {
lmflow::KernelRegistration<VideoFileReadKernel> g_register_VideoFileReadKernel("VideoFileRead");
}  // namespace

#include <cstdint>
#include <fstream>
#include <string>


#ifdef LMFLOW_KERNEL_PLUGIN
#include "lmflow/plugin.hpp"
#else
#include "lmflow/flow.hpp"
#endif

namespace {
class AudioFileWriteKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BYTES);
  }

  lmflow::Status Open(lmflow::Context& cc) override {
    const char* path = nullptr;
    if (cc.RequireOption("path", &path) != LMFLOW_OK || !path || !*path)
      return cc.Fail("options.path is required for AudioFileWrite");
    path_ = path;
    const bool append = cc.OptionBool("append", false);
    output_.open(path_, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
    if (!output_)
      return cc.Fail(("AudioFileWrite: cannot open file for writing: " + path_).c_str());
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    lmflow::Packet packet = cc.TakeInput(0);
    const void* data = nullptr;
    size_t size = 0;
    if (!packet.AsBytes(&data, &size))
      return cc.Fail("AudioFileWrite input must be a BYTES packet");
    if (size != 0)
      output_.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    if (!output_) return cc.Fail("AudioFileWrite: failed to write output file");
    cc.CounterAdd("audio.bytes_written", static_cast<int64_t>(size));
    return lmflow::Status::Ok();
  }

  lmflow::Status Close(lmflow::Context& cc) override {
    if (output_.is_open()) {
      output_.flush();
      if (!output_) return cc.Fail("AudioFileWrite: failed to flush output file");
      output_.close();
    }
    return lmflow::Status::Ok();
  }

 private:
  std::string path_;
  std::ofstream output_;
};
}  // namespace

namespace {
lmflow::KernelRegistration<AudioFileWriteKernel> g_register_AudioFileWriteKernel("AudioFileWrite");
}  // namespace

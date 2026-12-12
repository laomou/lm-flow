// ffmpeg_common.hpp — shared FFmpeg utilities for optional audio/video kernels.
//
// This header is internal to cpp/kernels and is only compiled when
// LMFLOW_BUILD_FFMPEG_PLUGINS=ON.
// The default LMFlow SDK stays FFmpeg-free.
#ifndef LMFLOW_CPP_KERNELS_FFMPEG_FFMPEG_COMMON_HPP_
#define LMFLOW_CPP_KERNELS_FFMPEG_FFMPEG_COMMON_HPP_

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef LMFLOW_KERNEL_PLUGIN
#include "lmflow/plugin.hpp"
#else
#include "lmflow/flow.hpp"
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavdevice/avdevice.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#ifdef LMFLOW_FFMPEG_RUNTIME_LOADER
#include "ffmpeg_runtime.hpp"
#endif

namespace lmflow::ffmpeg {

inline std::string AvError(int code) {
  char buffer[AV_ERROR_MAX_STRING_SIZE]{};
  av_strerror(code, buffer, sizeof(buffer));
  return buffer;
}

// Convert an AVIO seek base + signed offset without signed or size_t overflow.
// FFmpeg invokes these callbacks while parsing and muxing media; offsets may be
// derived from untrusted timestamps/container indexes.
inline int CheckedAvioSeekPosition(uint64_t base, int64_t offset,
                                   size_t* position) {
  if (!position || base > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return AVERROR(EOVERFLOW);
  }
  const int64_t signed_base = static_cast<int64_t>(base);
  if (offset < -signed_base) return AVERROR(EINVAL);
  if (offset > std::numeric_limits<int64_t>::max() - signed_base) {
    return AVERROR(EOVERFLOW);
  }
  const uint64_t next = static_cast<uint64_t>(signed_base + offset);
  if (next > std::numeric_limits<size_t>::max()) return AVERROR(EOVERFLOW);
  *position = static_cast<size_t>(next);
  return 0;
}

inline int CheckedAvioWriteEnd(size_t position, size_t write_size,
                                  size_t* end) {
  if (!end) return AVERROR(EINVAL);
  if (write_size > std::numeric_limits<size_t>::max() - position) {
    return AVERROR(EOVERFLOW);
  }
  *end = position + write_size;
  return 0;
}

inline bool CheckedMultiplyAdd(uint64_t a, uint64_t b, uint64_t c,
                               uint64_t* output) {
  if (a != 0 && b > std::numeric_limits<uint64_t>::max() / a) return false;
  const uint64_t product = a * b;
  if (product > std::numeric_limits<uint64_t>::max() - c) return false;
  *output = product + c;
  return true;
}

inline bool ReadOptionalIntOption(lmflow::Context& cc, const char* name,
                                  int* output, std::string* error) {
  const int64_t value = cc.OptionI64(name, 0);
  if (value < 0 || value > std::numeric_limits<int>::max()) {
    if (error) {
      *error = std::string("options.") + name +
               " must be between 0 and " +
               std::to_string(std::numeric_limits<int>::max());
    }
    return false;
  }
  *output = static_cast<int>(value);
  return true;
}

struct FormatContextDeleter {
  void operator()(AVFormatContext* context) const {
    if (context) avformat_close_input(&context);
  }
};
using FormatContextPtr = std::unique_ptr<AVFormatContext, FormatContextDeleter>;

struct CodecContextDeleter {
  void operator()(AVCodecContext* context) const {
    if (context) avcodec_free_context(&context);
  }
};
using CodecContextPtr = std::unique_ptr<AVCodecContext, CodecContextDeleter>;

struct FrameDeleter {
  void operator()(AVFrame* frame) const {
    if (frame) av_frame_free(&frame);
  }
};
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;

struct PacketDeleter {
  void operator()(AVPacket* packet) const {
    if (packet) av_packet_free(&packet);
  }
};
using PacketPtr = std::unique_ptr<AVPacket, PacketDeleter>;

struct SwsContextDeleter {
  void operator()(SwsContext* context) const { sws_freeContext(context); }
};
using SwsContextPtr = std::unique_ptr<SwsContext, SwsContextDeleter>;

struct SwrContextDeleter {
  void operator()(SwrContext* context) const { swr_free(&context); }
};
using SwrContextPtr = std::unique_ptr<SwrContext, SwrContextDeleter>;

inline void FreeIoContext(AVIOContext** context) {
  if (!context || !*context) return;
  av_freep(&(*context)->buffer);
  avio_context_free(context);
}

struct IoContextDeleter {
  void operator()(AVIOContext* context) const { FreeIoContext(&context); }
};
using IoContextPtr = std::unique_ptr<AVIOContext, IoContextDeleter>;

inline bool ReadFile(const std::string& path, std::vector<uint8_t>* bytes,
                     std::string* error) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) {
    if (error) *error = "cannot open file for reading: " + path;
    return false;
  }
  const std::streamoff size = input.tellg();
  if (size < 0) {
    if (error) *error = "cannot determine file size: " + path;
    return false;
  }
  bytes->resize(static_cast<size_t>(size));
  input.seekg(0, std::ios::beg);
  if (size != 0 && !input.read(reinterpret_cast<char*>(bytes->data()), size)) {
    if (error) *error = "failed to read file: " + path;
    return false;
  }
  return true;
}

inline bool WriteFile(const std::string& path, const uint8_t* data, size_t size,
                      bool append, std::string* error) {
  std::ofstream output(path, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
  if (!output) {
    if (error) *error = "cannot open file for writing: " + path;
    return false;
  }
  if (size != 0) output.write(reinterpret_cast<const char*>(data),
                              static_cast<std::streamsize>(size));
  output.flush();
  if (!output) {
    if (error) *error = "failed to write file: " + path;
    return false;
  }
  return true;
}

inline lmflow::Packet MakeBytesPacket(const uint8_t* data, size_t size) {
  static const uint8_t empty = 0;
  return lmflow::Packet::FromBytes(size == 0 ? &empty : data, size);
}

inline lmflow::Packet MakeBytesPacket(const std::vector<uint8_t>& bytes) {
  return MakeBytesPacket(bytes.data(), bytes.size());
}

inline bool ReadBytesPacket(const lmflow::Packet& packet, std::vector<uint8_t>* bytes) {
  const void* data = nullptr;
  size_t size = 0;
  if (!packet.AsBytes(&data, &size)) return false;
  if (size == 0) {
    bytes->clear();
    return true;
  }
  const auto* begin = static_cast<const uint8_t*>(data);
  bytes->assign(begin, begin + size);
  return true;
}

inline bool SetI64Metadata(lmflow::Packet& packet, const char* key, int64_t value) {
  return packet.SetMetadata(key, value) == LMFLOW_OK;
}

inline bool SetStrMetadata(lmflow::Packet& packet, const char* key, const char* value) {
  return packet.SetMetadata(key, value) == LMFLOW_OK;
}

inline void SetAudioMetadata(lmflow::Packet& packet, int sample_rate, int channels) {
  SetI64Metadata(packet, "audio.sample_rate", sample_rate);
  SetI64Metadata(packet, "audio.channels", channels);
  SetStrMetadata(packet, "audio.sample_format", "f32");
}

inline bool ReadAudioMetadata(const lmflow::Packet& packet, int* sample_rate,
                              int* channels) {
  int64_t rate = 0;
  int64_t count = 0;
  if (!packet.Metadata("audio.sample_rate", &rate) ||
      !packet.Metadata("audio.channels", &count)) {
    return false;
  }
  if (rate <= 0 || rate > std::numeric_limits<int>::max() || count <= 0 ||
      count > std::numeric_limits<int>::max()) {
    return false;
  }
  *sample_rate = static_cast<int>(rate);
  *channels = static_cast<int>(count);
  return true;
}

inline void SetVideoMetadata(lmflow::Packet& packet, int width, int height,
                             int fps_num, int fps_den) {
  SetI64Metadata(packet, "video.width", width);
  SetI64Metadata(packet, "video.height", height);
  SetI64Metadata(packet, "video.fps_num", fps_num);
  SetI64Metadata(packet, "video.fps_den", fps_den);
  SetStrMetadata(packet, "video.pixel_format", "rgb24");
}

inline bool ReadVideoMetadata(const lmflow::Packet& packet, int* width, int* height,
                              int* fps_num, int* fps_den) {
  int64_t w = 0;
  int64_t h = 0;
  int64_t num = 0;
  int64_t den = 0;
  if (!packet.Metadata("video.width", &w) || !packet.Metadata("video.height", &h) ||
      !packet.Metadata("video.fps_num", &num) ||
      !packet.Metadata("video.fps_den", &den)) {
    return false;
  }
  if (w <= 0 || h <= 0 || w > std::numeric_limits<int>::max() ||
      h > std::numeric_limits<int>::max() || num <= 0 || den <= 0 ||
      num > std::numeric_limits<int>::max() || den > std::numeric_limits<int>::max()) {
    return false;
  }
  *width = static_cast<int>(w);
  *height = static_cast<int>(h);
  *fps_num = static_cast<int>(num);
  *fps_den = static_cast<int>(den);
  return true;
}

inline int64_t TimestampUs(int64_t timestamp, const AVRational& time_base,
                            int64_t fallback_us) {
  if (timestamp == AV_NOPTS_VALUE) return fallback_us;
  return av_rescale_q(timestamp, time_base, AVRational{1, 1000000});
}

inline int64_t NextFallbackTimestampUs(int64_t previous_us, int64_t duration_us) {
  if (previous_us == std::numeric_limits<int64_t>::min()) return 0;
  if (duration_us <= 0 || previous_us > std::numeric_limits<int64_t>::max() - duration_us)
    return previous_us;
  return previous_us + duration_us;
}

// Read-only AVIOContext backed by an in-memory byte vector.
class MemoryInput {
 public:
  explicit MemoryInput(const std::vector<uint8_t>& bytes) : bytes_(bytes) {}
  ~MemoryInput() {
    if (context_) avformat_close_input(&context_);
    FreeIoContext(&io_);
  }

  MemoryInput(const MemoryInput&) = delete;
  MemoryInput& operator=(const MemoryInput&) = delete;

  bool Open(AVFormatContext** output, std::string* error) {
    context_ = avformat_alloc_context();
    if (!context_) {
      if (error) *error = "avformat_alloc_context failed";
      return false;
    }
    auto* buffer = static_cast<unsigned char*>(av_malloc(4096));
    if (!buffer) {
      if (error) *error = "av_malloc failed for input AVIO buffer";
      return false;
    }
    io_ = avio_alloc_context(buffer, 4096, 0, this, &MemoryInput::Read, nullptr,
                             &MemoryInput::Seek);
    if (!io_) {
      av_free(buffer);
      if (error) *error = "avio_alloc_context failed for input";
      return false;
    }
    context_->pb = io_;
    context_->flags |= AVFMT_FLAG_CUSTOM_IO;
    int code = avformat_open_input(&context_, nullptr, nullptr, nullptr);
    if (code < 0) {
      if (error) *error = "avformat_open_input failed: " + AvError(code);
      context_ = nullptr;
      return false;
    }
    code = avformat_find_stream_info(context_, nullptr);
    if (code < 0) {
      if (error) *error = "avformat_find_stream_info failed: " + AvError(code);
      return false;
    }
    *output = context_;
    context_ = nullptr;
    return true;
  }

 private:
  static int Read(void* opaque, uint8_t* buffer, int size) {
    auto* self = static_cast<MemoryInput*>(opaque);
    if (!buffer || size < 0) return AVERROR(EINVAL);
    const size_t position = std::min(self->position_, self->bytes_.size());
    const size_t remaining = self->bytes_.size() - position;
    const size_t count = std::min(remaining, static_cast<size_t>(size));
    if (count != 0) std::memcpy(buffer, self->bytes_.data() + position, count);
    self->position_ += count;
    return count == 0 && size != 0 ? AVERROR_EOF : static_cast<int>(count);
  }

  static int64_t Seek(void* opaque, int64_t offset, int whence) {
    auto* self = static_cast<MemoryInput*>(opaque);
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) {
      if (static_cast<uint64_t>(self->bytes_.size()) >
          static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return AVERROR(EOVERFLOW);
      }
      return static_cast<int64_t>(self->bytes_.size());
    }
    uint64_t base = 0;
    switch (whence) {
      case SEEK_SET: base = 0; break;
      case SEEK_CUR: base = self->position_; break;
      case SEEK_END: base = self->bytes_.size(); break;
      default: return AVERROR(EINVAL);
    }
    size_t next = 0;
    const int result = CheckedAvioSeekPosition(base, offset, &next);
    if (result < 0) return result;
    self->position_ = next;
    return static_cast<int64_t>(self->position_);
  }

  const std::vector<uint8_t>& bytes_;
  size_t position_ = 0;
  AVFormatContext* context_ = nullptr;
  AVIOContext* io_ = nullptr;
};

// Writable, seekable AVIOContext backed by a growable byte vector.
class MemoryOutput {
 public:
  MemoryOutput() = default;
  ~MemoryOutput() {
    if (context_) avformat_free_context(context_);
    FreeIoContext(&io_);
  }

  MemoryOutput(const MemoryOutput&) = delete;
  MemoryOutput& operator=(const MemoryOutput&) = delete;

  bool Open(const char* format_name, std::string* error) {
    if (avformat_alloc_output_context2(&context_, nullptr, format_name, nullptr) < 0 ||
        !context_) {
      if (error) *error = std::string("avformat_alloc_output_context2 failed for ") + format_name;
      return false;
    }
    auto* buffer = static_cast<unsigned char*>(av_malloc(4096));
    if (!buffer) {
      if (error) *error = "av_malloc failed for output AVIO buffer";
      return false;
    }
    io_ = avio_alloc_context(buffer, 4096, 1, this, nullptr, &MemoryOutput::Write,
                             &MemoryOutput::Seek);
    if (!io_) {
      av_free(buffer);
      if (error) *error = "avio_alloc_context failed for output";
      return false;
    }
    context_->pb = io_;
    context_->flags |= AVFMT_FLAG_CUSTOM_IO;
    return true;
  }

  AVFormatContext* context() const { return context_; }

  void SetWriteFailureAfterForTest(size_t bytes) {
    write_failure_after_ = bytes;
  }

  bool Finish(std::vector<uint8_t>* bytes, std::string* error) {
    if (!bytes || !io_) {
      if (error) *error = "output AVIO is not open";
      return false;
    }
    avio_flush(io_);
    if (io_->error < 0) {
      if (error) *error = "avio_flush failed: " + AvError(io_->error);
      return false;
    }
    bytes->swap(bytes_);
    return true;
  }

 private:
  // FFmpeg 6 exposes the deprecated non-const callback when
  // FF_API_AVIO_WRITE_NONCONST is enabled; newer FFmpeg requires const.
#if FF_API_AVIO_WRITE_NONCONST
  static int Write(void* opaque, uint8_t* buffer, int size) {
#else
  static int Write(void* opaque, const uint8_t* buffer, int size) {
#endif
    auto* self = static_cast<MemoryOutput*>(opaque);
    if (!buffer || size < 0) return AVERROR(EINVAL);
    if (self->position_ >= self->write_failure_after_) return AVERROR(EIO);
    try {
      const size_t write_size = static_cast<size_t>(size);
      size_t end = 0;
      const int end_result =
          CheckedAvioWriteEnd(self->position_, write_size, &end);
      if (end_result < 0) return end_result;
      if (self->position_ > self->bytes_.size()) self->bytes_.resize(self->position_);
      if (end > self->bytes_.size()) self->bytes_.resize(end);
      std::memcpy(self->bytes_.data() + self->position_, buffer, static_cast<size_t>(size));
      self->position_ = end;
      return size;
    } catch (const std::length_error&) {
      return AVERROR(EOVERFLOW);
    } catch (const std::bad_alloc&) {
      return AVERROR(ENOMEM);
    }
  }

  static int64_t Seek(void* opaque, int64_t offset, int whence) {
    auto* self = static_cast<MemoryOutput*>(opaque);
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) {
      if (static_cast<uint64_t>(self->bytes_.size()) >
          static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return AVERROR(EOVERFLOW);
      }
      return static_cast<int64_t>(self->bytes_.size());
    }
    uint64_t base = 0;
    switch (whence) {
      case SEEK_SET: base = 0; break;
      case SEEK_CUR: base = self->position_; break;
      case SEEK_END: base = self->bytes_.size(); break;
      default: return AVERROR(EINVAL);
    }
    size_t next = 0;
    const int result = CheckedAvioSeekPosition(base, offset, &next);
    if (result < 0) return result;
    self->position_ = next;
    return static_cast<int64_t>(self->position_);
  }

  std::vector<uint8_t> bytes_;
  size_t position_ = 0;
  size_t write_failure_after_ = std::numeric_limits<size_t>::max();
  AVFormatContext* context_ = nullptr;
  AVIOContext* io_ = nullptr;
};

inline bool OpenInputDevice(const char* format, const char* path,
                            AVFormatContext** output, std::string* error) {
  static const bool devices_registered = [] {
    avdevice_register_all();
    return true;
  }();
  (void)devices_registered;
  AVFormatContext* context = nullptr;
  AVDictionary* options = nullptr;
  const AVInputFormat* input_format = av_find_input_format(format);
  if (!input_format) {
    if (error) *error = std::string("unknown FFmpeg input format: ") + format;
    return false;
  }
  int code = avformat_open_input(&context, path, input_format, &options);
  av_dict_free(&options);
  if (code < 0) {
    if (error) *error = "avformat_open_input failed: " + AvError(code);
    if (context) avformat_close_input(&context);
    return false;
  }
  code = avformat_find_stream_info(context, nullptr);
  if (code < 0) {
    if (error) *error = "avformat_find_stream_info failed: " + AvError(code);
    avformat_close_input(&context);
    return false;
  }
  *output = context;
  return true;
}

inline const char* DefaultAudioInputFormat() {
#if defined(__APPLE__)
  return "avfoundation";
#elif defined(_WIN32)
  return "dshow";
#else
  return "alsa";
#endif
}

inline const char* DefaultVideoInputFormat() {
#if defined(__APPLE__)
  return "avfoundation";
#elif defined(_WIN32)
  return "dshow";
#else
  return "v4l2";
#endif
}

}  // namespace lmflow::ffmpeg

#endif  // LMFLOW_CPP_KERNELS_FFMPEG_FFMPEG_COMMON_HPP_

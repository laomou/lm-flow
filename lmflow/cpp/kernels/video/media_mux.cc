#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "ffmpeg/ffmpeg_common.hpp"

namespace {

struct MuxInput {
  AVFormatContext *context = nullptr;
  AVStream *input_stream = nullptr;
  AVStream *output_stream = nullptr;
  lmflow::ffmpeg::PacketPtr packet;
};

int64_t PacketTimeUs(const AVPacket &packet, const AVStream *stream) {
  const int64_t timestamp =
      packet.dts != AV_NOPTS_VALUE
          ? packet.dts
          : (packet.pts != AV_NOPTS_VALUE ? packet.pts : AV_NOPTS_VALUE);
  if (timestamp == AV_NOPTS_VALUE)
    return std::numeric_limits<int64_t>::max();
  return av_rescale_q(timestamp, stream->time_base,
                      AVRational{1, AV_TIME_BASE});
}

enum class ReadResult { kPacket, kEof, kError };

ReadResult ReadNextPacket(MuxInput *input, std::string *error) {
  if (!input->packet)
    input->packet.reset(av_packet_alloc());
  if (!input->packet) {
    if (error) *error = "av_packet_alloc failed";
    return ReadResult::kError;
  }
  for (;;) {
    av_packet_unref(input->packet.get());
    const int code = av_read_frame(input->context, input->packet.get());
    if (code == AVERROR_EOF) return ReadResult::kEof;
    if (code < 0) {
      if (error) *error = "av_read_frame failed: " + lmflow::ffmpeg::AvError(code);
      return ReadResult::kError;
    }
    if (input->packet->stream_index != input->input_stream->index) continue;

    AVPacket *packet = input->packet.get();
    av_packet_rescale_ts(packet, input->input_stream->time_base,
                         input->output_stream->time_base);
    packet->stream_index = input->output_stream->index;
    packet->pos = -1;
    return ReadResult::kPacket;
  }
}

bool WritePacket(AVFormatContext *context, MuxInput *input,
                 std::string *error) {
  AVPacket *packet = input->packet.release();
  const int code = av_interleaved_write_frame(context, packet);
  // av_interleaved_write_frame blanks the packet and consumes its data
  // reference even on error; the caller still owns the AVPacket allocation.
  av_packet_free(&packet);
  if (code < 0) {
    if (error)
      *error = "av_interleaved_write_frame failed: " +
               lmflow::ffmpeg::AvError(code);
    return false;
  }
  return true;
}

bool Mux(const std::vector<uint8_t> &video_bytes,
         const std::vector<uint8_t> &audio_bytes,
         std::vector<uint8_t> *output_bytes, int64_t *packet_count,
         std::string *error) {
  lmflow::ffmpeg::MemoryInput video_input(video_bytes);
  lmflow::ffmpeg::MemoryInput audio_input(audio_bytes);
  AVFormatContext *video_context_raw = nullptr;
  AVFormatContext *audio_context_raw = nullptr;
  if (!video_input.Open(&video_context_raw, error)) {
    *error = "video input: " + *error;
    return false;
  }
  lmflow::ffmpeg::FormatContextPtr video_context(video_context_raw);
  if (!audio_input.Open(&audio_context_raw, error)) {
    *error = "audio input: " + *error;
    return false;
  }
  lmflow::ffmpeg::FormatContextPtr audio_context(audio_context_raw);

  const int video_index = av_find_best_stream(
      video_context.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (video_index < 0) {
    if (error) *error = "video input has no usable video stream";
    return false;
  }
  const int audio_index = av_find_best_stream(
      audio_context.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
  if (audio_index < 0) {
    if (error) *error = "audio input has no usable audio stream";
    return false;
  }

  lmflow::ffmpeg::MemoryOutput output;
  if (!output.Open("mp4", error)) return false;
  AVFormatContext *output_context = output.context();
  AVStream *video_stream =
      avformat_new_stream(output_context, nullptr);
  AVStream *audio_stream =
      avformat_new_stream(output_context, nullptr);
  if (!video_stream || !audio_stream) {
    if (error) *error = "avformat_new_stream failed";
    return false;
  }

  MuxInput video;
  video.context = video_context.get();
  video.input_stream = video_context->streams[video_index];
  video.output_stream = video_stream;
  MuxInput audio;
  audio.context = audio_context.get();
  audio.input_stream = audio_context->streams[audio_index];
  audio.output_stream = audio_stream;

  for (MuxInput *input : {&video, &audio}) {
    int code = avcodec_parameters_copy(input->output_stream->codecpar,
                                       input->input_stream->codecpar);
    if (code < 0) {
      if (error)
        *error = "avcodec_parameters_copy failed: " +
                 lmflow::ffmpeg::AvError(code);
      return false;
    }
    input->output_stream->codecpar->codec_tag = 0;
    input->output_stream->time_base = input->input_stream->time_base;
    input->output_stream->avg_frame_rate =
        input->input_stream->avg_frame_rate;
    input->output_stream->r_frame_rate = input->input_stream->r_frame_rate;
  }

  int code = avformat_write_header(output_context, nullptr);
  if (code < 0) {
    if (error)
      *error = "avformat_write_header failed: " + lmflow::ffmpeg::AvError(code);
    return false;
  }

  int64_t packets = 0;
  bool video_eof = false;
  bool audio_eof = false;
  while (!video_eof || !audio_eof) {
    if (!video_eof && !video.packet) {
      const ReadResult result = ReadNextPacket(&video, error);
      if (result == ReadResult::kError) return false;
      if (result == ReadResult::kEof) {
        video_eof = true;
        video.packet.reset();
      }
    }
    if (!audio_eof && !audio.packet) {
      const ReadResult result = ReadNextPacket(&audio, error);
      if (result == ReadResult::kError) return false;
      if (result == ReadResult::kEof) {
        audio_eof = true;
        audio.packet.reset();
      }
    }
    if (video_eof && audio_eof) break;

    MuxInput *selected = nullptr;
    if (!video_eof && !audio_eof) {
      const int64_t video_time = PacketTimeUs(*video.packet, video.output_stream);
      const int64_t audio_time = PacketTimeUs(*audio.packet, audio.output_stream);
      selected = video_time <= audio_time ? &video : &audio;
    } else {
      selected = video_eof ? &audio : &video;
    }
    if (!WritePacket(output_context, selected, error)) return false;
    ++packets;
  }

  code = av_write_trailer(output_context);
  if (code < 0) {
    if (error)
      *error = "av_write_trailer failed: " + lmflow::ffmpeg::AvError(code);
    return false;
  }
  if (!output.Finish(output_bytes, error)) return false;
  *packet_count = packets;
  return true;
}

class MediaMuxKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract &c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BYTES);
    c.InputSetBuiltin(1, LMFLOW_TYPE_BYTES);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BYTES);
  }

  lmflow::Status Open(lmflow::Context &cc) override {
    const std::string format(cc.OptionStr("format", "mp4"));
    if (format != "mp4")
      return cc.Fail(("MediaMux option format must be mp4, got " + format).c_str());
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context &cc) override {
    for (int port = 0; port < 2; ++port) {
      lmflow::Packet packet = cc.TakeInput(port);
      std::vector<uint8_t> bytes;
      if (!lmflow::ffmpeg::ReadBytesPacket(packet, &bytes))
        return cc.Fail("MediaMux inputs must be BYTES packets");
      std::vector<uint8_t> &destination = port == 0 ? video_bytes_ : audio_bytes_;
      if (destination.empty()) {
        destination = std::move(bytes);
      } else if (!bytes.empty()) {
        if (bytes.size() > destination.max_size() - destination.size())
          return cc.Fail("MediaMux input is too large");
        destination.insert(destination.end(), bytes.begin(), bytes.end());
      }
    }
    return lmflow::Status::Ok();
  }

  lmflow::Status Close(lmflow::Context &cc) override {
    if (cc.CloseReason() != LMFLOW_CLOSE_NORMAL)
      return lmflow::Status::Ok();
    if (video_bytes_.empty())
      return cc.Fail("MediaMux requires a non-empty video input on port 0");
    if (audio_bytes_.empty())
      return cc.Fail("MediaMux requires a non-empty audio input on port 1");

    std::vector<uint8_t> output_bytes;
    std::string error;
    int64_t packet_count = 0;
    if (!Mux(video_bytes_, audio_bytes_, &output_bytes, &packet_count, &error))
      return cc.Fail(("MediaMux: " + error).c_str());
    lmflow::Packet packet =
        lmflow::ffmpeg::MakeBytesPacket(output_bytes).At(LMFLOW_TS_POST_STREAM);
    if (packet.IsEmpty())
      return cc.Fail("MediaMux: failed to allocate output packet");
    cc.Emit(0, std::move(packet));
    cc.CounterAdd("media.packets_muxed", packet_count);
    cc.CounterAdd("media.bytes_out", static_cast<int64_t>(output_bytes.size()));
    return lmflow::Status::Ok();
  }

 private:
  std::vector<uint8_t> video_bytes_;
  std::vector<uint8_t> audio_bytes_;
};

} // namespace

namespace {
lmflow::KernelRegistration<MediaMuxKernel> g_register_MediaMuxKernel("MediaMux");
} // namespace

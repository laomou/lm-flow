// audio_ffmpeg.hpp — shared PCM decode/encode helpers for optional audio kernels.
#ifndef LMFLOW_CPP_KERNELS_FFMPEG_AUDIO_FFMPEG_HPP_
#define LMFLOW_CPP_KERNELS_FFMPEG_AUDIO_FFMPEG_HPP_

#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "ffmpeg_common.hpp"

namespace lmflow::ffmpeg {

struct AudioDecoderTestAccess;

struct AudioFrame {
  std::vector<float> samples;  // interleaved F32
  int sample_rate = 0;
  int channels = 0;
  int64_t timestamp_us = 0;
};

inline bool ExtractAudioPacket(const lmflow::Packet& packet, AudioFrame* frame,
                               std::string* error) {
  LMFlowBuffer buffer{};
  if (!packet.AsBuffer(&buffer)) {
    if (error) *error = "audio input must be a BUFFER packet";
    return false;
  }
  if (buffer.ndim != 2 || buffer.dtype != LMFLOW_DTYPE_F32 || !buffer.data ||
      buffer.shape[0] < 0 || buffer.shape[1] <= 0 ||
      buffer.strides[0] < 0 || buffer.strides[1] <= 0) {
    if (error) *error = "audio BUFFER must be F32 with shape [frames, channels]";
    return false;
  }
  int sample_rate = 0;
  int channels = 0;
  if (!ReadAudioMetadata(packet, &sample_rate, &channels) ||
      channels != buffer.shape[1]) {
    if (error) *error = "audio BUFFER metadata is missing or inconsistent";
    return false;
  }
  const int64_t frames = buffer.shape[0];
  if (frames > std::numeric_limits<int64_t>::max() / channels) {
    if (error) *error = "audio BUFFER is too large";
    return false;
  }
  uint64_t row_bytes = 0;
  uint64_t extent = 0;
  if (!CheckedMultiplyAdd(static_cast<uint64_t>(channels - 1),
                          static_cast<uint64_t>(buffer.strides[1]),
                          sizeof(float), &row_bytes) ||
      !CheckedMultiplyAdd(frames == 0 ? 0 : static_cast<uint64_t>(frames - 1),
                          static_cast<uint64_t>(buffer.strides[0]), row_bytes,
                          &extent) ||
      extent > std::numeric_limits<size_t>::max()) {
    if (error) *error = "audio BUFFER is too large";
    return false;
  }
  const size_t sample_count = static_cast<size_t>(frames) * channels;
  frame->samples.resize(sample_count);
  auto* output = frame->samples.data();
  const auto* base = static_cast<const uint8_t*>(buffer.data);
  for (int64_t i = 0; i < frames; ++i) {
    const auto* row = base + static_cast<size_t>(i) *
                               static_cast<size_t>(buffer.strides[0]);
    if (buffer.strides[1] == static_cast<int64_t>(sizeof(float))) {
      std::memcpy(output + static_cast<size_t>(i) * channels, row,
                  static_cast<size_t>(channels) * sizeof(float));
    } else {
      for (int channel = 0; channel < channels; ++channel) {
        std::memcpy(output + static_cast<size_t>(i) * channels + channel,
                    row + static_cast<size_t>(channel) *
                              static_cast<size_t>(buffer.strides[1]),
                    sizeof(float));
      }
    }
  }
  frame->sample_rate = sample_rate;
  frame->channels = channels;
  const int64_t timestamp = packet.Timestamp();
  frame->timestamp_us = timestamp >= 0 ? timestamp : 0;
  return true;
}

inline lmflow::Packet MakeAudioPacket(const AudioFrame& frame) {
  if (frame.channels <= 0 || frame.samples.size() % frame.channels != 0) return {};
  const int64_t frames = static_cast<int64_t>(frame.samples.size() / frame.channels);
  const int64_t shape[2] = {frames, frame.channels};
  LMFlowBuffer buffer{};
  lmflow::Packet packet =
      lmflow::Packet::NewBuffer(2, shape, LMFLOW_DTYPE_F32, &buffer);
  if (packet.IsEmpty()) return {};
  if (frames != 0 && buffer.data) {
    std::memcpy(buffer.data, frame.samples.data(),
                frame.samples.size() * sizeof(float));
  }
  SetAudioMetadata(packet, frame.sample_rate, frame.channels);
  packet.At(frame.timestamp_us);
  return packet;
}

inline long double ClipAndRoundAudioSample(long double value, long double minimum,
                                           long double maximum) {
  if (std::isnan(value)) return 0;
  if (value <= minimum) return minimum;
  if (value >= maximum) return maximum;
  return std::round(value);
}

inline bool WriteAudioSample(uint8_t* destination, AVSampleFormat format,
                             float sample) {
  switch (format) {
    case AV_SAMPLE_FMT_U8:
    case AV_SAMPLE_FMT_U8P: {
      const long double value = std::isnan(sample)
                                    ? 0.0L
                                    : static_cast<long double>(sample) * 127.5L +
                                          127.5L;
      *destination = static_cast<uint8_t>(ClipAndRoundAudioSample(value, 0, 255));
      return true;
    }
    case AV_SAMPLE_FMT_S16:
    case AV_SAMPLE_FMT_S16P: {
      const long double value = static_cast<long double>(sample) * 32768.0L;
      *reinterpret_cast<int16_t*>(destination) = static_cast<int16_t>(
          ClipAndRoundAudioSample(value, -32768.0L, 32767.0L));
      return true;
    }
    case AV_SAMPLE_FMT_S32:
    case AV_SAMPLE_FMT_S32P: {
      const long double value =
          static_cast<long double>(sample) * 2147483648.0L;
      *reinterpret_cast<int32_t*>(destination) = static_cast<int32_t>(
          ClipAndRoundAudioSample(value, -2147483648.0L, 2147483647.0L));
      return true;
    }
    case AV_SAMPLE_FMT_S64:
    case AV_SAMPLE_FMT_S64P: {
      const long double scale = std::ldexp(1.0L, 63);
      const long double value = static_cast<long double>(sample) * scale;
      *reinterpret_cast<int64_t*>(destination) = static_cast<int64_t>(
          ClipAndRoundAudioSample(value, -scale, scale - 1.0L));
      return true;
    }
    case AV_SAMPLE_FMT_FLT:
    case AV_SAMPLE_FMT_FLTP:
      *reinterpret_cast<float*>(destination) = sample;
      return true;
    case AV_SAMPLE_FMT_DBL:
    case AV_SAMPLE_FMT_DBLP:
      *reinterpret_cast<double*>(destination) = static_cast<double>(sample);
      return true;
    default:
      return false;
  }
}

inline bool FillAudioFrame(AVFrame* frame, const float* samples, int frames,
                           int channels, std::string* error) {
  if (!frame || frames < 0 || channels <= 0 || (frames != 0 && !samples)) {
    if (error) *error = "invalid arguments while converting PCM samples";
    return false;
  }
  const auto format = static_cast<AVSampleFormat>(frame->format);
  const int bytes = av_get_bytes_per_sample(format);
  if (bytes <= 0) {
    if (error) *error = "unsupported audio encoder sample format";
    return false;
  }
  const bool planar = av_sample_fmt_is_planar(format) != 0;
  if (!frame->extended_data ||
      (!planar && !frame->extended_data[0])) {
    if (error) *error = "audio encoder frame has no sample buffer";
    return false;
  }
  if (planar) {
    for (int channel = 0; channel < channels; ++channel) {
      if (!frame->extended_data[channel]) {
        if (error) *error = "audio encoder frame has a missing channel plane";
        return false;
      }
    }
  }
  for (int i = 0; i < frames; ++i) {
    for (int channel = 0; channel < channels; ++channel) {
      uint8_t* destination =
          planar
              ? frame->extended_data[channel] + static_cast<size_t>(i) * bytes
              : frame->extended_data[0] +
                    (static_cast<size_t>(i) * channels +
                     static_cast<size_t>(channel)) *
                        bytes;
      if (!WriteAudioSample(destination, format,
                            samples[static_cast<size_t>(i) * channels + channel])) {
        if (error) *error = "unsupported audio encoder sample format";
        return false;
      }
    }
  }
  return true;
}

class AudioDecoder {
 public:
  ~AudioDecoder() { av_channel_layout_uninit(&input_layout_); }

  bool OpenMemory(const std::vector<uint8_t>& bytes, int target_sample_rate,
                  int target_channels, std::string* error,
                  AVCodecID expected_codec = AV_CODEC_ID_NONE,
                  const char* expected_format = nullptr) {
    memory_ = std::make_unique<MemoryInput>(bytes);
    AVFormatContext* format = nullptr;
    if (!memory_->Open(&format, error)) return false;
    format_.reset(format);
    return OpenCodec(target_sample_rate, target_channels, error, expected_codec,
                     expected_format);
  }

  bool OpenDevice(const char* input_format, const char* path,
                  int target_sample_rate, int target_channels, std::string* error) {
    AVFormatContext* format = nullptr;
    if (!OpenInputDevice(input_format, path, &format, error)) return false;
    format_.reset(format);
    return OpenCodec(target_sample_rate, target_channels, error);
  }

  bool NextFrame(AudioFrame* output, bool* eof, std::string* error) {
    if (eof_) {
      *eof = true;
      return true;
    }
    for (;;) {
      if (!pending_frames_.empty()) {
        *eof = false;
        return PopPendingFrame(output);
      }
      FramePtr frame(av_frame_alloc());
      if (!frame) {
        if (error) *error = "av_frame_alloc failed";
        return false;
      }
      int result = avcodec_receive_frame(codec_.get(), frame.get());
      if (result == 0) return ConvertFrame(frame.get(), output, error);
      if (result == AVERROR_EOF) {
        if (!resampler_flushed_) {
          if (DrainResampler(output, error)) return true;
          if (error && !error->empty()) return false;
        }
        eof_ = true;
        *eof = true;
        return true;
      }
      if (result != AVERROR(EAGAIN)) {
        if (error) *error = "avcodec_receive_frame failed: " + AvError(result);
        return false;
      }

      PacketPtr packet(av_packet_alloc());
      if (!packet) {
        if (error) *error = "av_packet_alloc failed";
        return false;
      }
      result = av_read_frame(format_.get(), packet.get());
      if (result < 0) {
        if (result != AVERROR_EOF) {
          if (error) *error = "av_read_frame failed: " + AvError(result);
          return false;
        }
        result = avcodec_send_packet(codec_.get(), nullptr);
        if (result < 0) {
          if (error) *error = "avcodec_send_packet(flush) failed: " + AvError(result);
          return false;
        }
        continue;
      }
      if (packet->stream_index != stream_index_) continue;
      result = avcodec_send_packet(codec_.get(), packet.get());
      if (result < 0) {
        if (error) *error = "avcodec_send_packet failed: " + AvError(result);
        return false;
      }
    }
  }

 private:
  friend struct AudioDecoderTestAccess;

  bool OpenCodec(int target_sample_rate, int target_channels, std::string* error,
                 AVCodecID expected_codec = AV_CODEC_ID_NONE,
                 const char* expected_format = nullptr) {
    pending_frames_.clear();
    resampler_.reset();
    av_channel_layout_uninit(&input_layout_);
    input_layout_ = AVChannelLayout{};
    input_samples_since_origin_ = 0;
    output_samples_since_origin_ = 0;
    has_input_timeline_ = false;
    has_output_timeline_ = false;
    resampler_flushed_ = false;
    eof_ = false;
    if (expected_format &&
        (!format_->iformat || !format_->iformat->name ||
         std::strcmp(format_->iformat->name, expected_format) != 0)) {
      if (error) {
        *error = std::string("expected a ") + expected_format + " stream";
      }
      return false;
    }
    stream_index_ = av_find_best_stream(format_.get(), AVMEDIA_TYPE_AUDIO, -1, -1,
                                        nullptr, 0);
    if (stream_index_ < 0) {
      if (error) *error = "no audio stream found";
      return false;
    }
    AVStream* stream = format_->streams[stream_index_];
    if (expected_codec != AV_CODEC_ID_NONE &&
        stream->codecpar->codec_id != expected_codec) {
      if (error) *error = "input audio codec does not match decoder";
      return false;
    }
    const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) {
      if (error) *error = "audio decoder not found";
      return false;
    }
    codec_ = CodecContextPtr(avcodec_alloc_context3(codec));
    if (!codec_ ||
        avcodec_parameters_to_context(codec_.get(), stream->codecpar) < 0 ||
        avcodec_open2(codec_.get(), codec, nullptr) < 0) {
      if (error) *error = "failed to open audio decoder";
      return false;
    }
    input_sample_rate_ = codec_->sample_rate;
    input_channels_ = codec_->ch_layout.nb_channels;
    output_sample_rate_ = target_sample_rate > 0 ? target_sample_rate : input_sample_rate_;
    output_channels_ = target_channels > 0 ? target_channels : input_channels_;
    if (input_sample_rate_ <= 0 || input_channels_ <= 0 ||
        output_sample_rate_ <= 0 || output_channels_ <= 0) {
      if (error) *error = "invalid audio stream format";
      return false;
    }
    stream_time_base_ = stream->time_base;
    return true;
  }

  bool PopPendingFrame(AudioFrame* output) {
    if (pending_frames_.empty()) return false;
    *output = std::move(pending_frames_.front());
    pending_frames_.pop_front();
    return true;
  }

  static bool TimestampsClose(int64_t left, int64_t right) {
    if (left == right) return true;
    // The mathematical distance between two ordered int64_t values fits in
    // uint64_t, while the signed subtraction can overflow at the extremes.
    if (left > right) {
      return static_cast<uint64_t>(left) - static_cast<uint64_t>(right) <= 1;
    }
    return static_cast<uint64_t>(right) - static_cast<uint64_t>(left) <= 1;
  }

  static int64_t SaturatingAdd(int64_t left, int64_t right) {
    if (right > 0 && left > std::numeric_limits<int64_t>::max() - right)
      return std::numeric_limits<int64_t>::max();
    if (right < 0 && left < std::numeric_limits<int64_t>::min() - right)
      return std::numeric_limits<int64_t>::min();
    return left + right;
  }

  int64_t ExpectedInputTimestampUs() const {
    return SaturatingAdd(
        av_rescale_q(input_samples_since_origin_, AVRational{1, input_sample_rate_},
                     AVRational{1, 1000000}),
        input_timestamp_origin_us_);
  }

  int64_t NextOutputTimestampUs() const {
    return SaturatingAdd(
        av_rescale_q(output_samples_since_origin_,
                     AVRational{1, output_sample_rate_}, AVRational{1, 1000000}),
        output_timestamp_origin_us_);
  }

  void ResetInputTimeline(int64_t timestamp_us) {
    input_timestamp_origin_us_ = timestamp_us;
    input_samples_since_origin_ = 0;
    has_input_timeline_ = true;
  }

  void ResetTimelines(int64_t timestamp_us) {
    ResetInputTimeline(timestamp_us);
    output_timestamp_origin_us_ = timestamp_us;
    output_samples_since_origin_ = 0;
    has_output_timeline_ = true;
  }

  void AdvanceInputTimeline(int samples) {
    input_samples_since_origin_ += samples;
  }

  void AdvanceOutputTimeline(int samples) {
    output_samples_since_origin_ += samples;
  }

  bool ConvertResampler(const uint8_t** input_planes, int input_samples,
                        bool flush, AudioFrame* output, std::string* error) {
    const int64_t delay = swr_get_delay(resampler_.get(), input_sample_rate_);
    const int64_t input_count = flush ? delay : delay + input_samples;
    if (delay < 0 || input_count < 0) {
      if (error) *error = "invalid resampler delay";
      return false;
    }
    int64_t capacity = av_rescale_rnd(input_count, output_sample_rate_,
                                      input_sample_rate_, AV_ROUND_UP);
    if (capacity <= 0) {
      if (!flush) {
        if (error) *error = "invalid resampled audio frame size";
        return false;
      }
      output->samples.clear();
      output->sample_rate = output_sample_rate_;
      output->channels = output_channels_;
      output->timestamp_us = NextOutputTimestampUs();
      return true;
    }
    if (capacity > std::numeric_limits<int>::max()) {
      capacity = std::numeric_limits<int>::max();
    }
    std::vector<float> samples(static_cast<size_t>(capacity) *
                               output_channels_);
    uint8_t* output_planes[1] = {reinterpret_cast<uint8_t*>(samples.data())};
    const int converted =
        swr_convert(resampler_.get(), output_planes, static_cast<int>(capacity),
                    input_planes, input_samples);
    if (converted < 0) {
      if (error) {
        *error = flush ? "swr_convert(flush) failed: " + AvError(converted)
                       : "swr_convert failed: " + AvError(converted);
      }
      return false;
    }
    samples.resize(static_cast<size_t>(converted) * output_channels_);
    output->samples = std::move(samples);
    output->sample_rate = output_sample_rate_;
    output->channels = output_channels_;
    output->timestamp_us = NextOutputTimestampUs();
    AdvanceOutputTimeline(converted);
    return true;
  }

  bool DrainResamplerFrames(std::string* error) {
    if (!resampler_) return true;
    for (;;) {
      AudioFrame frame;
      if (!ConvertResampler(nullptr, 0, true, &frame, error)) return false;
      if (frame.samples.empty()) return true;
      pending_frames_.push_back(std::move(frame));
    }
  }

  bool EnsureResampler(AVFrame* frame, bool force_reconfigure,
                       bool* reconfigured, std::string* error) {
    *reconfigured = false;
    if (!force_reconfigure && resampler_ &&
        frame->format == resampler_input_format_ &&
        frame->sample_rate == input_sample_rate_ &&
        frame->ch_layout.nb_channels == input_channels_ &&
        av_channel_layout_compare(&frame->ch_layout, &input_layout_) == 0) {
      return true;
    }
    if (frame->sample_rate <= 0 || frame->ch_layout.nb_channels <= 0 ||
        frame->format < 0) {
      if (error) *error = "invalid decoded audio frame format";
      return false;
    }

    AVChannelLayout output_layout{};
    av_channel_layout_default(&output_layout, output_channels_);
    if (output_layout.nb_channels != output_channels_) {
      av_channel_layout_uninit(&output_layout);
      if (error) *error = "av_channel_layout_default failed";
      return false;
    }
    AVChannelLayout new_input_layout{};
    int result = av_channel_layout_copy(&new_input_layout, &frame->ch_layout);
    if (result < 0) {
      av_channel_layout_uninit(&output_layout);
      if (error) *error = "av_channel_layout_copy failed: " + AvError(result);
      return false;
    }
    SwrContext* raw = nullptr;
    result = swr_alloc_set_opts2(&raw, &output_layout, AV_SAMPLE_FMT_FLT,
                                 output_sample_rate_, &new_input_layout,
                                 static_cast<AVSampleFormat>(frame->format),
                                 frame->sample_rate, 0, nullptr);
    av_channel_layout_uninit(&output_layout);
    if (result < 0 || !raw) {
      swr_free(&raw);
      av_channel_layout_uninit(&new_input_layout);
      if (error) *error = "swr_alloc_set_opts2 failed: " + AvError(result);
      return false;
    }
    SwrContextPtr replacement(raw);
    result = swr_init(replacement.get());
    if (result < 0) {
      av_channel_layout_uninit(&new_input_layout);
      if (error) *error = "swr_init failed: " + AvError(result);
      return false;
    }
    if (resampler_ && !DrainResamplerFrames(error)) {
      av_channel_layout_uninit(&new_input_layout);
      return false;
    }

    resampler_ = std::move(replacement);
    av_channel_layout_uninit(&input_layout_);
    input_layout_ = new_input_layout;
    new_input_layout = AVChannelLayout{};
    input_sample_rate_ = frame->sample_rate;
    input_channels_ = frame->ch_layout.nb_channels;
    resampler_input_format_ = frame->format;
    resampler_flushed_ = false;
    *reconfigured = true;
    return true;
  }

  bool ConvertFrame(AVFrame* frame, AudioFrame* output, std::string* error) {
    if (!frame) {
      if (error) *error = "decoded audio frame is null";
      return false;
    }
    const bool has_input_timestamp =
        frame->best_effort_timestamp != AV_NOPTS_VALUE;
    int64_t input_timestamp_us = 0;
    if (has_input_timestamp) {
      input_timestamp_us =
          TimestampUs(frame->best_effort_timestamp, stream_time_base_, 0);
    } else if (has_input_timeline_) {
      input_timestamp_us = ExpectedInputTimestampUs();
    }
    const bool discontinuity =
        has_input_timeline_ && has_input_timestamp &&
        !TimestampsClose(input_timestamp_us, ExpectedInputTimestampUs());

    bool reconfigured = false;
    if (!EnsureResampler(frame, discontinuity, &reconfigured, error))
      return false;
    if (!has_output_timeline_ || discontinuity) {
      ResetTimelines(input_timestamp_us);
    } else if (reconfigured) {
      ResetInputTimeline(input_timestamp_us);
    }

    const auto** input_planes =
        const_cast<const uint8_t**>(frame->extended_data);
    AudioFrame converted;
    if (!ConvertResampler(input_planes, frame->nb_samples, false, &converted,
                          error)) {
      return false;
    }
    AdvanceInputTimeline(frame->nb_samples);
    pending_frames_.push_back(std::move(converted));
    return PopPendingFrame(output);
  }

  bool DrainResampler(AudioFrame* output, std::string* error) {
    if (!resampler_ || resampler_flushed_) {
      resampler_flushed_ = true;
      return false;
    }
    AudioFrame frame;
    if (!ConvertResampler(nullptr, 0, true, &frame, error)) return false;
    if (frame.samples.empty()) {
      resampler_flushed_ = true;
      return false;
    }
    *output = std::move(frame);
    return true;
  }

  std::unique_ptr<MemoryInput> memory_;
  FormatContextPtr format_;
  CodecContextPtr codec_;
  SwrContextPtr resampler_;
  AVChannelLayout input_layout_{};
  std::deque<AudioFrame> pending_frames_;
  int stream_index_ = -1;
  int input_sample_rate_ = 0;
  int input_channels_ = 0;
  int output_sample_rate_ = 0;
  int output_channels_ = 0;
  int resampler_input_format_ = -1;
  int64_t input_timestamp_origin_us_ = 0;
  int64_t output_timestamp_origin_us_ = 0;
  int64_t input_samples_since_origin_ = 0;
  int64_t output_samples_since_origin_ = 0;
  AVRational stream_time_base_{1, 1000000};
  bool has_input_timeline_ = false;
  bool has_output_timeline_ = false;
  bool resampler_flushed_ = false;
  bool eof_ = false;
};

struct AudioDecoderTestAccess {
  static bool TimestampsClose(int64_t left, int64_t right) {
    return AudioDecoder::TimestampsClose(left, right);
  }

  static int64_t SaturatingAdd(int64_t left, int64_t right) {
    return AudioDecoder::SaturatingAdd(left, right);
  }

  static void Configure(AudioDecoder* decoder, int input_rate,
                        int input_channels, int output_rate,
                        int output_channels) {
    decoder->input_sample_rate_ = input_rate;
    decoder->input_channels_ = input_channels;
    decoder->output_sample_rate_ = output_rate;
    decoder->output_channels_ = output_channels;
    decoder->stream_time_base_ = AVRational{1, 1000000};
  }

  static bool Convert(AudioDecoder* decoder, AVFrame* frame, AudioFrame* output,
                      std::string* error) {
    return decoder->ConvertFrame(frame, output, error);
  }

  static bool PopPending(AudioDecoder* decoder, AudioFrame* output) {
    return decoder->PopPendingFrame(output);
  }

  static bool Drain(AudioDecoder* decoder, AudioFrame* output,
                    std::string* error) {
    return decoder->DrainResampler(output, error);
  }

  static SwrContext* Resampler(const AudioDecoder* decoder) {
    return decoder->resampler_.get();
  }
};

class AudioEncoder {
 public:
  AudioEncoder(AVCodecID codec_id, const char* format_name)
      : codec_id_(codec_id), format_name_(format_name) {}
  ~AudioEncoder() = default;

  bool AddFrame(const AudioFrame& frame, std::string* error) {
    if (frame.sample_rate <= 0 || frame.channels <= 0) {
      if (error) *error = "invalid PCM frame metadata";
      return false;
    }
    if (sample_rate_ == 0) {
      sample_rate_ = frame.sample_rate;
      channels_ = frame.channels;
    } else if (sample_rate_ != frame.sample_rate || channels_ != frame.channels) {
      if (error) *error = "PCM sample rate/channels changed within one audio stream";
      return false;
    }
    samples_.insert(samples_.end(), frame.samples.begin(), frame.samples.end());
    return true;
  }

  bool Finish(std::vector<uint8_t>* output, std::string* error) {
    if (sample_rate_ == 0) {
      if (error) *error = "cannot encode an empty audio stream without format options";
      return false;
    }
    MemoryOutput memory;
    if (!memory.Open(format_name_, error)) return false;
    AVFormatContext* format = memory.context();
    const AVCodec* codec = avcodec_find_encoder(codec_id_);
    if (!codec) {
      if (error) *error = "audio encoder not found";
      return false;
    }
    AVStream* stream = avformat_new_stream(format, nullptr);
    if (!stream) {
      if (error) *error = "avformat_new_stream failed";
      return false;
    }
    CodecContextPtr context(avcodec_alloc_context3(codec));
    if (!context) {
      if (error) *error = "avcodec_alloc_context3 failed";
      return false;
    }
    context->sample_rate = sample_rate_;
    av_channel_layout_default(&context->ch_layout, channels_);
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    // FFmpeg 7.1 deprecated AVCodec::sample_fmts and FFmpeg 9 removed it.
    const void* supported_sample_formats = nullptr;
    const int config_result = avcodec_get_supported_config(
        nullptr, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0,
        &supported_sample_formats, nullptr);
    const auto* sample_formats =
        static_cast<const AVSampleFormat*>(supported_sample_formats);
    context->sample_fmt = config_result >= 0 && sample_formats
                              ? sample_formats[0]
                              : AV_SAMPLE_FMT_NONE;
#else
    context->sample_fmt = codec->sample_fmts ? codec->sample_fmts[0] : AV_SAMPLE_FMT_NONE;
#endif
    context->time_base = AVRational{1, sample_rate_};
    context->bit_rate = codec_id_ == AV_CODEC_ID_MP3 ? 192000 : 0;
    if (format->oformat->flags & AVFMT_GLOBALHEADER)
      context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    int result = avcodec_open2(context.get(), codec, nullptr);
    if (result < 0) {
      if (error) *error = "avcodec_open2(audio encoder) failed: " + AvError(result);
      return false;
    }
    result = avcodec_parameters_from_context(stream->codecpar, context.get());
    if (result < 0) {
      if (error) *error = "avcodec_parameters_from_context failed: " + AvError(result);
      return false;
    }
    stream->time_base = context->time_base;
    result = avformat_write_header(format, nullptr);
    if (result < 0) {
      if (error) *error = "avformat_write_header failed: " + AvError(result);
      return false;
    }

    // The input and output use the same sample rate and default channel layout,
    // so only sample-format conversion is needed. Converting directly avoids
    // libswresample's int16 SIMD path, which writes two bytes past the output
    // plane on affected FFmpeg 6.1 builds.

    const int frame_size = context->frame_size > 0 ? context->frame_size : 1024;
    FramePtr frame(av_frame_alloc());
    if (!frame) {
      if (error) *error = "av_frame_alloc failed";
      return false;
    }
    frame->format = context->sample_fmt;
    frame->sample_rate = sample_rate_;
    frame->nb_samples = frame_size;
    av_channel_layout_copy(&frame->ch_layout, &context->ch_layout);
    result = av_frame_get_buffer(frame.get(), 0);
    if (result < 0) {
      if (error) *error = "av_frame_get_buffer failed: " + AvError(result);
      return false;
    }

    int64_t next_pts = 0;
    size_t offset = 0;
    while (offset < samples_.size()) {
      const size_t remaining_samples = samples_.size() - offset;
      const int input_frames = static_cast<int>(std::min<size_t>(
          remaining_samples / channels_, static_cast<size_t>(frame_size)));
      if (input_frames == 0) break;
      result = av_frame_make_writable(frame.get());
      if (result < 0) {
        if (error) *error = "av_frame_make_writable failed: " + AvError(result);
        return false;
      }
      frame->nb_samples = context->frame_size > 0 ? frame_size : input_frames;
      result = av_samples_set_silence(frame->extended_data, 0, frame->nb_samples,
                                      channels_, context->sample_fmt);
      if (result < 0) {
        if (error) *error = "av_samples_set_silence failed: " + AvError(result);
        return false;
      }
      if (!FillAudioFrame(frame.get(), samples_.data() + offset, input_frames,
                           channels_, error)) {
        return false;
      }
      frame->pts = next_pts;
      next_pts += frame->nb_samples;
      if (!SendFrame(frame.get(), context.get(), format, stream, error)) return false;
      offset += static_cast<size_t>(input_frames) * channels_;
    }
    if (!SendFrame(nullptr, context.get(), format, stream, error)) return false;
    result = av_write_trailer(format);
    if (result < 0) {
      if (error) *error = "av_write_trailer failed: " + AvError(result);
      return false;
    }
    return memory.Finish(output, error);
  }

 private:
  bool SendFrame(AVFrame* frame, AVCodecContext* codec, AVFormatContext* format,
                 AVStream* stream, std::string* error) {
    int result = avcodec_send_frame(codec, frame);
    if (result < 0) {
      if (error) *error = "avcodec_send_frame failed: " + AvError(result);
      return false;
    }
    for (;;) {
      PacketPtr packet(av_packet_alloc());
      if (!packet) {
        if (error) *error = "av_packet_alloc failed";
        return false;
      }
      result = avcodec_receive_packet(codec, packet.get());
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return true;
      if (result < 0) {
        if (error) *error = "avcodec_receive_packet failed: " + AvError(result);
        return false;
      }
      av_packet_rescale_ts(packet.get(), codec->time_base, stream->time_base);
      packet->stream_index = stream->index;
      result = av_interleaved_write_frame(format, packet.get());
      if (result < 0) {
        if (error) *error = "av_interleaved_write_frame failed: " + AvError(result);
        return false;
      }
    }
  }

  AVCodecID codec_id_;
  const char* format_name_;
  int sample_rate_ = 0;
  int channels_ = 0;
  std::vector<float> samples_;
};

}  // namespace lmflow::ffmpeg

#endif  // LMFLOW_CPP_KERNELS_FFMPEG_AUDIO_FFMPEG_HPP_

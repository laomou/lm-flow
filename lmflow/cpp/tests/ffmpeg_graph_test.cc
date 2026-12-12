#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "ffmpeg/audio_ffmpeg.hpp"
#include "ffmpeg/video_ffmpeg.hpp"
#include "lmflow/flow.hpp"

namespace {
namespace fs = std::filesystem;

void Require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

class TempDir {
 public:
  TempDir() {
    std::random_device random;
    path_ = fs::temp_directory_path() /
            ("lmflow-ffmpeg-test-" + std::to_string(random()) + "-" +
             std::to_string(
                 std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(path_);
  }

  ~TempDir() {
    std::error_code error;
    fs::remove_all(path_, error);
  }

  const fs::path& path() const { return path_; }

 private:
  fs::path path_;
};

std::string YamlQuote(const std::string& value) {
  std::string output = "\"";
  for (char c : value) {
    if (c == '\\' || c == '"') output.push_back('\\');
    output.push_back(c);
  }
  output.push_back('"');
  return output;
}

void WriteFile(const fs::path& path, const std::vector<uint8_t>& bytes) {
  std::ofstream stream(path, std::ios::binary);
  Require(stream.good(), "failed to open test file for writing");
  if (!bytes.empty()) {
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
  Require(stream.good(), "failed to write test file");
}

std::vector<uint8_t> ReadFile(const fs::path& path) {
  std::ifstream stream(path, std::ios::binary);
  Require(stream.good(), "failed to open test file for reading");
  stream.seekg(0, std::ios::end);
  const std::streamoff size = stream.tellg();
  Require(size >= 0, "failed to determine test file size");
  stream.seekg(0, std::ios::beg);
  std::vector<uint8_t> bytes(static_cast<size_t>(size));
  if (!bytes.empty()) {
    stream.read(reinterpret_cast<char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
  }
  Require(stream.good(), "failed to read test file");
  return bytes;
}

void AppendLe16(std::vector<uint8_t>* bytes, uint16_t value) {
  bytes->push_back(static_cast<uint8_t>(value));
  bytes->push_back(static_cast<uint8_t>(value >> 8));
}

void AppendLe32(std::vector<uint8_t>* bytes, uint32_t value) {
  bytes->push_back(static_cast<uint8_t>(value));
  bytes->push_back(static_cast<uint8_t>(value >> 8));
  bytes->push_back(static_cast<uint8_t>(value >> 16));
  bytes->push_back(static_cast<uint8_t>(value >> 24));
}

void AppendTag(std::vector<uint8_t>* bytes, const char* tag) {
  bytes->insert(bytes->end(), tag, tag + 4);
}

uint16_t ReadLe16(const std::vector<uint8_t>& bytes, size_t offset) {
  Require(offset + 2 <= bytes.size(), "truncated WAV field");
  return static_cast<uint16_t>(bytes[offset]) |
         static_cast<uint16_t>(bytes[offset + 1]) << 8;
}

uint32_t ReadLe32(const std::vector<uint8_t>& bytes, size_t offset) {
  Require(offset + 4 <= bytes.size(), "truncated WAV field");
  return static_cast<uint32_t>(bytes[offset]) |
         static_cast<uint32_t>(bytes[offset + 1]) << 8 |
         static_cast<uint32_t>(bytes[offset + 2]) << 16 |
         static_cast<uint32_t>(bytes[offset + 3]) << 24;
}

void WriteWav(const fs::path& path, int sample_rate, int channels,
              const std::vector<int16_t>& samples) {
  Require(sample_rate > 0 && channels > 0, "invalid WAV format");
  Require(samples.size() % static_cast<size_t>(channels) == 0,
          "WAV samples are not channel-aligned");
  const uint32_t data_size = static_cast<uint32_t>(samples.size() * sizeof(int16_t));
  const uint16_t block_align = static_cast<uint16_t>(channels * sizeof(int16_t));
  std::vector<uint8_t> bytes;
  AppendTag(&bytes, "RIFF");
  AppendLe32(&bytes, 36 + data_size);
  AppendTag(&bytes, "WAVE");
  AppendTag(&bytes, "fmt ");
  AppendLe32(&bytes, 16);
  AppendLe16(&bytes, 1);  // PCM
  AppendLe16(&bytes, static_cast<uint16_t>(channels));
  AppendLe32(&bytes, static_cast<uint32_t>(sample_rate));
  AppendLe32(&bytes, static_cast<uint32_t>(sample_rate) * block_align);
  AppendLe16(&bytes, block_align);
  AppendLe16(&bytes, 16);
  AppendTag(&bytes, "data");
  AppendLe32(&bytes, data_size);
  for (int16_t sample : samples) AppendLe16(&bytes, static_cast<uint16_t>(sample));
  WriteFile(path, bytes);
}

struct WavInfo {
  int sample_rate = 0;
  int channels = 0;
  int bits_per_sample = 0;
  size_t data_size = 0;
};

WavInfo ReadWavInfo(const fs::path& path) {
  const std::vector<uint8_t> bytes = ReadFile(path);
  Require(bytes.size() >= 12 && std::memcmp(bytes.data(), "RIFF", 4) == 0 &&
              std::memcmp(bytes.data() + 8, "WAVE", 4) == 0,
          "output is not a RIFF/WAVE file");
  WavInfo info;
  bool found_format = false;
  bool found_data = false;
  size_t offset = 12;
  while (offset + 8 <= bytes.size()) {
    const char* tag = reinterpret_cast<const char*>(bytes.data() + offset);
    const uint32_t chunk_size = ReadLe32(bytes, offset + 4);
    const size_t data_offset = offset + 8;
    Require(data_offset + chunk_size <= bytes.size(), "truncated WAV chunk");
    if (std::memcmp(tag, "fmt ", 4) == 0 && chunk_size >= 16) {
      Require(ReadLe16(bytes, data_offset) == 1, "expected PCM WAV output");
      info.channels = ReadLe16(bytes, data_offset + 2);
      info.sample_rate = static_cast<int>(ReadLe32(bytes, data_offset + 4));
      info.bits_per_sample = ReadLe16(bytes, data_offset + 14);
      found_format = true;
    } else if (std::memcmp(tag, "data", 4) == 0) {
      info.data_size = chunk_size;
      found_data = true;
    }
    offset = data_offset + chunk_size + (chunk_size & 1U);
  }
  Require(found_format && found_data, "WAV output is missing fmt or data chunk");
  return info;
}

void RunGraph(const std::string& yaml, const std::string& name) {
  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
  const lmflow::Status start = graph.start();
  Require(start.ok(), name + " start failed: " + graph.last_error());
  const lmflow::Status finish = graph.finish();
  Require(finish.ok(), name + " failed: " + graph.last_error());
}

void ExpectGraphFailure(const std::string& yaml, const std::string& expected,
                        const std::string& name) {
  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
  lmflow::Status status = graph.start();
  if (status.ok()) status = graph.finish();
  Require(!status.ok(), name + " unexpectedly succeeded");
  Require(std::string(graph.last_error()).find(expected) != std::string::npos,
          name + " returned an unexpected error: " + graph.last_error());
}

std::string AudioGraph(const fs::path& input, const std::string& decoder_format,
                       const std::string& encoder_format, const fs::path& output) {
  return std::string(R"(
    nodes:
      - name: read
        kernel: AudioFileRead
        output_ports: [data]
        options: { path: )") + YamlQuote(input.string()) + R"( }
      - name: decode
        kernel: AudioDecode
        input_ports: [data]
        output_ports: [pcm]
        options: { format: )" + YamlQuote(decoder_format) + R"( }
      - name: encode
        kernel: AudioEncode
        input_ports: [pcm]
        output_ports: [encoded]
        options: { format: )" + YamlQuote(encoder_format) + R"( }
      - name: write
        kernel: AudioFileWrite
        input_ports: [encoded]
        options: { path: )" + YamlQuote(output.string()) + R"( }
  )";
}

std::string VideoGraph(const fs::path& input, const std::string& decoder_format,
                       const std::string& encoder_format, const fs::path& output) {
  return std::string(R"(
    nodes:
      - name: read
        kernel: VideoFileRead
        output_ports: [data]
        options: { path: )") + YamlQuote(input.string()) + R"( }
      - name: decode
        kernel: VideoDecode
        input_ports: [data]
        output_ports: [rgb]
        options: { format: )" + YamlQuote(decoder_format) + R"( }
      - name: encode
        kernel: VideoEncode
        input_ports: [rgb]
        output_ports: [encoded]
        options: { format: )" + YamlQuote(encoder_format) + R"( }
      - name: write
        kernel: VideoFileWrite
        input_ports: [encoded]
        options: { path: )" + YamlQuote(output.string()) + R"( }
  )";
}

bool LooksLikeMp3(const std::vector<uint8_t>& bytes) {
  if (bytes.size() >= 3 && std::memcmp(bytes.data(), "ID3", 3) == 0) return true;
  return bytes.size() >= 2 && bytes[0] == 0xFF &&
         (bytes[1] & 0xE0) == 0xE0;
}

void TestAvioSeekBounds() {
  size_t position = 123;
  Require(lmflow::ffmpeg::CheckedAvioSeekPosition(10, 5, &position) == 0 &&
              position == 15,
          "AVIO seek should accept a positive offset");
  Require(lmflow::ffmpeg::CheckedAvioSeekPosition(10, -10, &position) == 0 &&
              position == 0,
          "AVIO seek should accept an exact seek to zero");
  Require(lmflow::ffmpeg::CheckedAvioSeekPosition(10, -11, &position) ==
              AVERROR(EINVAL),
          "AVIO seek should reject a negative resulting position");
  Require(lmflow::ffmpeg::CheckedAvioSeekPosition(
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max()), 1,
              &position) == AVERROR(EOVERFLOW),
          "AVIO seek should reject signed addition overflow");
  if (static_cast<uint64_t>(std::numeric_limits<size_t>::max()) >=
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    Require(lmflow::ffmpeg::CheckedAvioSeekPosition(
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max()), 0,
                &position) == 0 &&
                position == static_cast<size_t>(std::numeric_limits<int64_t>::max()),
            "AVIO seek should accept the largest signed position when representable");
  } else {
    Require(lmflow::ffmpeg::CheckedAvioSeekPosition(
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max()), 0,
                &position) == AVERROR(EOVERFLOW),
            "AVIO seek should reject a position outside size_t range");
  }
  if (static_cast<uint64_t>(std::numeric_limits<size_t>::max()) >
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    Require(lmflow::ffmpeg::CheckedAvioSeekPosition(
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1,
                0, &position) == AVERROR(EOVERFLOW),
            "AVIO seek should reject a base outside int64 range");
  }
  size_t write_end = 0;
  Require(lmflow::ffmpeg::CheckedAvioWriteEnd(5, 7, &write_end) == 0 &&
              write_end == 12,
          "AVIO write should accept a representable end offset");
  Require(lmflow::ffmpeg::CheckedAvioWriteEnd(
              std::numeric_limits<size_t>::max(), 1, &write_end) ==
              AVERROR(EOVERFLOW),
          "AVIO write should reject size_t addition overflow");
  Require(lmflow::ffmpeg::CheckedAvioWriteEnd(
              std::numeric_limits<size_t>::max(), 0, &write_end) == 0 &&
              write_end == std::numeric_limits<size_t>::max(),
          "AVIO write should accept a zero-length write at the maximum offset");
  std::printf("ffmpeg_graph_test: AVIO seek overflow boundaries passed\\n");
}

void TestAudioRoundTrip(const TempDir& dir) {
  constexpr int kSampleRate = 8000;
  constexpr int kFrames = 2400;
  std::vector<int16_t> pcm(static_cast<size_t>(kFrames));
  for (int i = 0; i < kFrames; ++i) {
    const double phase = 2.0 * 3.14159265358979323846 * 440.0 * i / kSampleRate;
    pcm[static_cast<size_t>(i)] = static_cast<int16_t>(12000.0 * std::sin(phase));
  }
  const fs::path wav_input = dir.path() / "input.wav";
  const fs::path mp3_output = dir.path() / "output.mp3";
  const fs::path wav_output = dir.path() / "roundtrip.wav";
  WriteWav(wav_input, kSampleRate, 1, pcm);

  RunGraph(AudioGraph(wav_input, "wav", "mp3", mp3_output),
           "WAV to MP3 graph");
  const std::vector<uint8_t> mp3 = ReadFile(mp3_output);
  Require(LooksLikeMp3(mp3), "AudioEncode(format=mp3) did not produce MP3 bytes");

  RunGraph(AudioGraph(mp3_output, "mp3", "wav", wav_output),
           "MP3 to WAV graph");
  const WavInfo wav = ReadWavInfo(wav_output);
  Require(wav.sample_rate == kSampleRate && wav.channels == 1 &&
              wav.bits_per_sample == 16 && wav.data_size > 0,
          "AudioEncode(format=wav) produced an unexpected WAV format");

  const std::vector<uint8_t> wav_bytes = ReadFile(wav_input);
  std::string error;
  lmflow::ffmpeg::AudioDecoder wrong_codec;
  Require(!wrong_codec.OpenMemory(wav_bytes, 0, 0, &error, AV_CODEC_ID_MP3),
          "AudioDecode(format=mp3) accepted WAV input");
  Require(error.find("does not match") != std::string::npos,
          "audio codec mismatch error was not descriptive");

  lmflow::ffmpeg::AudioDecoder wrong_container;
  Require(!wrong_container.OpenMemory(mp3, 0, 0, &error, AV_CODEC_ID_NONE, "wav"),
          "AudioDecode(format=wav) accepted MP3 input");
  Require(error.find("expected a wav stream") != std::string::npos,
          "audio container mismatch error was not descriptive");

  const std::string invalid_format =
      std::string(R"(
        nodes:
          - name: read
            kernel: AudioFileRead
            output_ports: [data]
            options: { path: )") + YamlQuote(wav_input.string()) + R"( }
          - name: decode
            kernel: AudioDecode
            input_ports: [data]
            output_ports: [pcm]
            options: { format: ogg }
      )";
  ExpectGraphFailure(invalid_format, "format must be mp3 or wav",
                     "invalid AudioDecode format");

  std::printf("ffmpeg_graph_test: WAV <-> MP3 graph round-trip passed\n");
}

lmflow::ffmpeg::FramePtr MakeSyntheticFrame(
    AVSampleFormat format, int sample_rate, uint64_t channel_mask,
    int nb_samples, int64_t timestamp_us, float sample_value) {
  auto frame = lmflow::ffmpeg::FramePtr(av_frame_alloc());
  Require(frame != nullptr, "av_frame_alloc failed for synthetic audio frame");
  frame->format = format;
  frame->sample_rate = sample_rate;
  frame->nb_samples = nb_samples;
  frame->pts = timestamp_us;
  frame->best_effort_timestamp = timestamp_us;
  Require(av_channel_layout_from_mask(&frame->ch_layout, channel_mask) >= 0,
          "av_channel_layout_from_mask failed for synthetic audio frame");
  Require(av_frame_get_buffer(frame.get(), 0) >= 0,
          "av_frame_get_buffer failed for synthetic audio frame");
  const int bytes = av_get_bytes_per_sample(format);
  Require(bytes > 0, "unsupported synthetic audio sample format");
  const bool planar = av_sample_fmt_is_planar(format) != 0;
  for (int i = 0; i < nb_samples; ++i) {
    for (int channel = 0; channel < frame->ch_layout.nb_channels; ++channel) {
      uint8_t* destination =
          planar
              ? frame->extended_data[channel] + static_cast<size_t>(i) * bytes
              : frame->extended_data[0] +
                    (static_cast<size_t>(i) * frame->ch_layout.nb_channels +
                     static_cast<size_t>(channel)) *
                        bytes;
      Require(
          lmflow::ffmpeg::WriteAudioSample(destination, format, sample_value),
          "failed to fill synthetic audio frame");
    }
  }
  return frame;
}

void RequireContiguousTimestamps(
    const std::vector<lmflow::ffmpeg::AudioFrame>& frames, int sample_rate) {
  Require(!frames.empty(), "cannot check timestamps for empty audio output");
  int64_t samples = 0;
  const int64_t origin = frames.front().timestamp_us;
  for (const auto& frame : frames) {
    Require(frame.sample_rate == sample_rate,
            "timestamp check encountered an unexpected sample rate");
    const int64_t expected =
        origin + av_rescale_q(samples, AVRational{1, sample_rate},
                              AVRational{1, 1000000});
    Require(frame.timestamp_us == expected,
            "audio output timestamps are not sample-contiguous");
    samples += static_cast<int64_t>(frame.samples.size() / frame.channels);
  }
}

int64_t AudioSampleCount(
    const std::vector<lmflow::ffmpeg::AudioFrame>& frames) {
  int64_t samples = 0;
  for (const auto& frame : frames) {
    Require(frame.channels > 0 &&
                frame.samples.size() % static_cast<size_t>(frame.channels) == 0,
            "synthetic audio output is not channel-aligned");
    samples += static_cast<int64_t>(frame.samples.size() / frame.channels);
  }
  return samples;
}

void CollectPendingAndDrain(lmflow::ffmpeg::AudioDecoder* decoder,
                            std::vector<lmflow::ffmpeg::AudioFrame>* frames,
                            std::string* error) {
  lmflow::ffmpeg::AudioFrame frame;
  while (lmflow::ffmpeg::AudioDecoderTestAccess::PopPending(decoder, &frame)) {
    frames->push_back(std::move(frame));
  }
  while (
      lmflow::ffmpeg::AudioDecoderTestAccess::Drain(decoder, &frame, error)) {
    frames->push_back(std::move(frame));
  }
  Require(error->empty(), "failed to drain synthetic audio decoder: " + *error);
}

void TestAudioDecoderResamplerTransitions() {
  using lmflow::ffmpeg::AudioDecoder;
  using lmflow::ffmpeg::AudioDecoderTestAccess;
  using lmflow::ffmpeg::AudioFrame;
  constexpr int kInputRate = 48000;
  constexpr int kOutputRate = 8000;
  constexpr int kSamples = 1024;
  std::string error;

  auto first_format_frame = MakeSyntheticFrame(
      AV_SAMPLE_FMT_S16, kInputRate, AV_CH_LAYOUT_MONO, kSamples, 0, 0.25F);
  auto second_format_frame = MakeSyntheticFrame(
      AV_SAMPLE_FMT_S32, 44100, AV_CH_LAYOUT_MONO, kSamples, 21333, -0.25F);

  AudioDecoder first_format_only;
  AudioDecoderTestAccess::Configure(&first_format_only, kInputRate, 1,
                                    kOutputRate, 1);
  std::vector<AudioFrame> first_format_output;
  AudioFrame output;
  Require(AudioDecoderTestAccess::Convert(
              &first_format_only, first_format_frame.get(), &output, &error),
          "failed to convert first format segment: " + error);
  first_format_output.push_back(std::move(output));
  CollectPendingAndDrain(&first_format_only, &first_format_output, &error);

  AudioDecoder second_format_only;
  AudioDecoderTestAccess::Configure(&second_format_only, 44100, 1, kOutputRate,
                                    1);
  std::vector<AudioFrame> second_format_output;
  Require(AudioDecoderTestAccess::Convert(
              &second_format_only, second_format_frame.get(), &output, &error),
          "failed to convert second format segment: " + error);
  second_format_output.push_back(std::move(output));
  CollectPendingAndDrain(&second_format_only, &second_format_output, &error);

  AudioDecoder format_transition;
  AudioDecoderTestAccess::Configure(&format_transition, kInputRate, 1,
                                    kOutputRate, 1);
  std::vector<AudioFrame> transition_output;
  Require(AudioDecoderTestAccess::Convert(
              &format_transition, first_format_frame.get(), &output, &error),
          "failed to convert format transition input: " + error);
  transition_output.push_back(std::move(output));
  Require(AudioDecoderTestAccess::Convert(
              &format_transition, second_format_frame.get(), &output, &error),
          "failed to convert changed audio format: " + error);
  transition_output.push_back(std::move(output));
  CollectPendingAndDrain(&format_transition, &transition_output, &error);
  const int64_t expected_format_samples =
      AudioSampleCount(first_format_output) +
      AudioSampleCount(second_format_output);
  Require(AudioSampleCount(transition_output) == expected_format_samples,
          "audio format change dropped delayed resampler samples");
  RequireContiguousTimestamps(transition_output, kOutputRate);

  auto first_layout_frame = MakeSyntheticFrame(
      AV_SAMPLE_FMT_S16, kInputRate, AV_CH_LAYOUT_2POINT1, kSamples, 0, 0.2F);
  auto second_layout_frame =
      MakeSyntheticFrame(AV_SAMPLE_FMT_S16, kInputRate, AV_CH_LAYOUT_SURROUND,
                         kSamples, 21333, -0.2F);
  AudioDecoder layout_transition;
  AudioDecoderTestAccess::Configure(&layout_transition, kInputRate, 3,
                                    kOutputRate, 2);
  std::vector<AudioFrame> layout_output;
  Require(AudioDecoderTestAccess::Convert(
              &layout_transition, first_layout_frame.get(), &output, &error),
          "failed to convert first channel layout: " + error);
  layout_output.push_back(std::move(output));
  SwrContext* previous_resampler =
      AudioDecoderTestAccess::Resampler(&layout_transition);
  Require(AudioDecoderTestAccess::Convert(
              &layout_transition, second_layout_frame.get(), &output, &error),
          "failed to convert changed channel layout: " + error);
  layout_output.push_back(std::move(output));
  SwrContext* current_resampler =
      AudioDecoderTestAccess::Resampler(&layout_transition);
  Require(previous_resampler != nullptr && current_resampler != nullptr &&
              previous_resampler != current_resampler,
          "same-count channel layout change reused the stale resampler");
  CollectPendingAndDrain(&layout_transition, &layout_output, &error);
  Require(AudioSampleCount(layout_output) > 0,
          "channel layout change produced no audio samples");
  RequireContiguousTimestamps(layout_output, kOutputRate);

  std::printf(
      "ffmpeg_graph_test: resampler format/layout transitions passed\n");
}

void TestAudioDecoderTimestampOverflow() {
  using lmflow::ffmpeg::AudioDecoderTestAccess;
  constexpr int64_t minimum = std::numeric_limits<int64_t>::min();
  constexpr int64_t maximum = std::numeric_limits<int64_t>::max();

  Require(AudioDecoderTestAccess::TimestampsClose(0, 0),
          "equal timestamps should be close");
  Require(AudioDecoderTestAccess::TimestampsClose(1, 0) &&
              AudioDecoderTestAccess::TimestampsClose(0, 1),
          "one-microsecond timestamp differences should be close");
  Require(AudioDecoderTestAccess::TimestampsClose(maximum, maximum - 1) &&
              AudioDecoderTestAccess::TimestampsClose(minimum + 1, minimum),
          "one-microsecond differences at int64 limits should be close");
  Require(!AudioDecoderTestAccess::TimestampsClose(maximum, -1) &&
              !AudioDecoderTestAccess::TimestampsClose(-1, maximum),
          "opposite-sign extreme timestamps should not be close");
  Require(!AudioDecoderTestAccess::TimestampsClose(maximum, minimum) &&
              !AudioDecoderTestAccess::TimestampsClose(minimum, maximum) &&
              !AudioDecoderTestAccess::TimestampsClose(maximum, 0) &&
              !AudioDecoderTestAccess::TimestampsClose(0, minimum),
          "extreme timestamp distances should not be close");

  Require(AudioDecoderTestAccess::SaturatingAdd(maximum, 1) == maximum,
          "positive timestamp overflow should saturate at INT64_MAX");
  Require(AudioDecoderTestAccess::SaturatingAdd(minimum, -1) == minimum,
          "negative timestamp overflow should saturate at INT64_MIN");
  Require(AudioDecoderTestAccess::SaturatingAdd(maximum, minimum) == -1 &&
              AudioDecoderTestAccess::SaturatingAdd(-1, 1) == 0,
          "non-overflowing timestamp addition changed its result");
  std::printf("ffmpeg_graph_test: timestamp overflow boundaries passed\n");
}

void TestAudioDecoderTimestampDiscontinuity() {
  using lmflow::ffmpeg::AudioDecoder;
  using lmflow::ffmpeg::AudioDecoderTestAccess;
  using lmflow::ffmpeg::AudioFrame;
  constexpr int kInputRate = 48000;
  constexpr int kOutputRate = 8000;
  constexpr int kSamples = 1024;
  constexpr int64_t kGapTimestampUs = 100000;
  auto first_frame = MakeSyntheticFrame(AV_SAMPLE_FMT_S16, kInputRate,
                                        AV_CH_LAYOUT_MONO, kSamples, 0, 0.25F);
  auto second_frame =
      MakeSyntheticFrame(AV_SAMPLE_FMT_S16, kInputRate, AV_CH_LAYOUT_MONO,
                         kSamples, kGapTimestampUs, -0.25F);
  std::string error;

  auto convert_segment = [&](AVFrame* input, std::vector<AudioFrame>* output) {
    AudioDecoder decoder;
    AudioDecoderTestAccess::Configure(&decoder, kInputRate, 1, kOutputRate, 1);
    AudioFrame converted;
    Require(
        AudioDecoderTestAccess::Convert(&decoder, input, &converted, &error),
        "failed to convert discontinuity fixture segment: " + error);
    output->push_back(std::move(converted));
    CollectPendingAndDrain(&decoder, output, &error);
  };
  std::vector<AudioFrame> first_segment;
  std::vector<AudioFrame> second_segment;
  convert_segment(first_frame.get(), &first_segment);
  convert_segment(second_frame.get(), &second_segment);

  AudioDecoder decoder;
  AudioDecoderTestAccess::Configure(&decoder, kInputRate, 1, kOutputRate, 1);
  std::vector<AudioFrame> output;
  AudioFrame converted;
  Require(AudioDecoderTestAccess::Convert(&decoder, first_frame.get(),
                                          &converted, &error),
          "failed to convert first timestamp segment: " + error);
  output.push_back(std::move(converted));
  Require(AudioDecoderTestAccess::Convert(&decoder, second_frame.get(),
                                          &converted, &error),
          "failed to convert timestamp discontinuity: " + error);
  output.push_back(std::move(converted));
  CollectPendingAndDrain(&decoder, &output, &error);
  const int64_t expected_samples =
      AudioSampleCount(first_segment) + AudioSampleCount(second_segment);
  Require(AudioSampleCount(output) == expected_samples,
          "timestamp discontinuity lost or duplicated samples: got " +
              std::to_string(AudioSampleCount(output)) + ", expected " +
              std::to_string(expected_samples));

  bool found_gap = false;
  int64_t gap_origin_us = 0;
  int64_t samples_after_gap = 0;
  for (const auto& frame : output) {
    if (!found_gap && frame.timestamp_us >= kGapTimestampUs) {
      Require(frame.timestamp_us == kGapTimestampUs,
              "timestamp discontinuity did not reset the output timeline");
      found_gap = true;
      gap_origin_us = frame.timestamp_us;
    }
    if (found_gap) {
      const int64_t expected_timestamp =
          gap_origin_us + av_rescale_q(samples_after_gap,
                                       AVRational{1, kOutputRate},
                                       AVRational{1, 1000000});
      Require(frame.timestamp_us == expected_timestamp,
              "audio timestamps are not contiguous after a discontinuity");
      samples_after_gap += static_cast<int64_t>(frame.samples.size());
    }
  }
  Require(found_gap,
          "timestamp discontinuity fixture produced no post-gap audio");
  std::printf("ffmpeg_graph_test: resampler timestamp discontinuity passed\n");
}

void TestAudioDecoderResampledTimestamps(const TempDir& dir) {
  constexpr int kInputRate = 48000;
  constexpr int kOutputRate = 8000;
  constexpr int kInputFrames = 5000;
  std::vector<int16_t> pcm(static_cast<size_t>(kInputFrames));
  for (int i = 0; i < kInputFrames; ++i) {
    const double phase = 2.0 * 3.14159265358979323846 * 440.0 * i / kInputRate;
    pcm[static_cast<size_t>(i)] =
        static_cast<int16_t>(12000.0 * std::sin(phase));
  }
  const fs::path wav_path = dir.path() / "resample-input.wav";
  WriteWav(wav_path, kInputRate, 1, pcm);
  const std::vector<uint8_t> wav_bytes = ReadFile(wav_path);

  std::string error;
  lmflow::ffmpeg::AudioDecoder decoder;
  Require(decoder.OpenMemory(wav_bytes, kOutputRate, 0, &error),
          "failed to open WAV resampler fixture: " + error);
  int64_t total_samples = 0;
  int64_t timestamp_origin_us = 0;
  bool first_frame = true;
  int output_frames = 0;
  for (;;) {
    lmflow::ffmpeg::AudioFrame frame;
    bool eof = false;
    Require(decoder.NextFrame(&frame, &eof, &error),
            "failed to decode resampler fixture: " + error);
    if (eof) break;
    Require(frame.sample_rate == kOutputRate && frame.channels == 1,
            "resampled audio frame has unexpected metadata");
    if (first_frame) {
      timestamp_origin_us = frame.timestamp_us;
      first_frame = false;
    }
    const int64_t expected_timestamp =
        timestamp_origin_us + av_rescale_q(total_samples,
                                           AVRational{1, kOutputRate},
                                           AVRational{1, 1000000});
    Require(frame.timestamp_us == expected_timestamp,
            "resampled audio timestamps are not sample-contiguous: got " +
                std::to_string(frame.timestamp_us) + ", expected " +
                std::to_string(expected_timestamp));
    total_samples += static_cast<int64_t>(frame.samples.size());
    ++output_frames;
  }
  const int64_t expected_samples =
      av_rescale_rnd(kInputFrames, kOutputRate, kInputRate, AV_ROUND_UP);
  const int64_t sample_difference = total_samples > expected_samples
                                        ? total_samples - expected_samples
                                        : expected_samples - total_samples;
  Require(output_frames > 1,
          "resampler fixture did not produce multiple output frames");
  Require(sample_difference <= 2,
          "resampler fixture lost or duplicated samples: got " +
              std::to_string(total_samples) + ", expected " +
              std::to_string(expected_samples));
  std::printf("ffmpeg_graph_test: resampled timestamps and drain passed\n");
}

void TestAudioEncoderPacketTimestamps() {
  constexpr int kSampleRate = 8000;
  constexpr int kFrames = 5000;
  lmflow::ffmpeg::AudioFrame input;
  input.sample_rate = kSampleRate;
  input.channels = 1;
  input.samples.resize(static_cast<size_t>(kFrames));
  for (int i = 0; i < kFrames; ++i) {
    const double phase = 2.0 * 3.14159265358979323846 * 440.0 * i / kSampleRate;
    input.samples[static_cast<size_t>(i)] =
        static_cast<float>(0.25 * std::sin(phase));
  }
  std::string error;
  lmflow::ffmpeg::AudioEncoder encoder(AV_CODEC_ID_MP3, "mp3");
  Require(encoder.AddFrame(input, &error),
          "failed to encode MP3 PTS fixture: " + error);
  std::vector<uint8_t> mp3;
  Require(encoder.Finish(&mp3, &error),
          "failed to finish MP3 PTS fixture: " + error);

  lmflow::ffmpeg::MemoryInput memory(mp3);
  AVFormatContext* format = nullptr;
  Require(memory.Open(&format, &error),
          "failed to open MP3 PTS fixture: " + error);
  lmflow::ffmpeg::FormatContextPtr format_holder(format);
  const int stream_index =
      av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
  Require(stream_index >= 0, "MP3 PTS fixture has no audio stream");
  AVStream* stream = format->streams[stream_index];
  int64_t first_pts = AV_NOPTS_VALUE;
  int64_t previous_end = AV_NOPTS_VALUE;
  int packets = 0;
  for (;;) {
    lmflow::ffmpeg::PacketPtr packet(av_packet_alloc());
    Require(packet != nullptr, "av_packet_alloc failed for MP3 PTS fixture");
    const int result = av_read_frame(format, packet.get());
    if (result == AVERROR_EOF) break;
    Require(result >= 0, "failed to read MP3 PTS packet: " +
                             lmflow::ffmpeg::AvError(result));
    if (packet->stream_index != stream_index) continue;
    Require(packet->pts != AV_NOPTS_VALUE && packet->duration > 0,
            "MP3 packet has invalid timestamp or duration");
    if (first_pts == AV_NOPTS_VALUE) first_pts = packet->pts;
    if (previous_end != AV_NOPTS_VALUE) {
      Require(packet->pts == previous_end,
              "MP3 packet timestamps are not contiguous");
    }
    previous_end = packet->pts + packet->duration;
    ++packets;
  }
  Require(packets >= 2, "MP3 PTS fixture produced fewer than two packets");
  const int64_t duration_samples = av_rescale_q(
      previous_end - first_pts, stream->time_base, AVRational{1, kSampleRate});
  Require(duration_samples >= kFrames,
          "MP3 packet timestamps advance by less than the frame sample count");
  std::printf("ffmpeg_graph_test: audio encoder packet timestamps passed\n");
}

void TestMemoryOutputFlushError() {
  std::string error;
  lmflow::ffmpeg::MemoryOutput output;
  Require(output.Open("mp3", &error), "failed to open MemoryOutput: " + error);
  const uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  avio_write(output.context()->pb, payload, sizeof(payload));
  Require(output.context()->pb->error == 0,
          "failed to buffer MemoryOutput payload");
  output.SetWriteFailureAfterForTest(0);
  std::vector<uint8_t> bytes{0xAA};
  Require(!output.Finish(&bytes, &error),
          "MemoryOutput::Finish ignored the final AVIO write failure");
  Require(error.find("avio_flush failed") != std::string::npos,
          "MemoryOutput::Finish returned an unhelpful flush error: " + error);
  Require(bytes.size() == 1 && bytes[0] == 0xAA,
          "MemoryOutput::Finish replaced output after a failed flush");
  std::printf("ffmpeg_graph_test: MemoryOutput final flush error passed\n");
}

std::vector<lmflow::ffmpeg::VideoFrame> MakeVideoFrames() {
  constexpr int kWidth = 32;
  constexpr int kHeight = 24;
  constexpr int kFrames = 6;
  std::vector<lmflow::ffmpeg::VideoFrame> frames;
  frames.reserve(kFrames);
  for (int index = 0; index < kFrames; ++index) {
    lmflow::ffmpeg::VideoFrame frame;
    frame.width = kWidth;
    frame.height = kHeight;
    frame.fps_num = 6;
    frame.fps_den = 1;
    frame.timestamp_us = static_cast<int64_t>(index) * 1000000 / frame.fps_num;
    frame.rgb.resize(static_cast<size_t>(kWidth * kHeight * 3));
    for (int y = 0; y < kHeight; ++y) {
      for (int x = 0; x < kWidth; ++x) {
        const size_t offset = static_cast<size_t>((y * kWidth + x) * 3);
        frame.rgb[offset] = static_cast<uint8_t>(x * 255 / (kWidth - 1));
        frame.rgb[offset + 1] = static_cast<uint8_t>(y * 255 / (kHeight - 1));
        frame.rgb[offset + 2] = static_cast<uint8_t>(index * 255 / (kFrames - 1));
      }
    }
    frames.push_back(std::move(frame));
  }
  return frames;
}

bool HasEncoder(const char* name) {
  return avcodec_find_encoder_by_name(name) != nullptr;
}

void TestVideoRoundTrip(const TempDir& dir) {
  if (!HasEncoder("libx264") || !HasEncoder("libx265")) {
    std::printf("ffmpeg_graph_test: skip H.264/H.265 round-trip; "
                "libx264/libx265 are unavailable\n");
    return;
  }

  const std::vector<lmflow::ffmpeg::VideoFrame> frames = MakeVideoFrames();
  std::vector<uint8_t> h264;
  std::string error;
  lmflow::ffmpeg::VideoEncoder encoder(AV_CODEC_ID_H264, "mp4");
  for (const auto& frame : frames) {
    Require(encoder.AddFrame(frame, &error), "failed to encode H.264: " + error);
  }
  Require(encoder.Finish(&h264, &error), "failed to finish H.264: " + error);
  Require(!h264.empty(), "H.264 encoder produced no bytes");

  const fs::path h264_input = dir.path() / "input-h264.mp4";
  const fs::path h265_output = dir.path() / "output-h265.mp4";
  WriteFile(h264_input, h264);
  RunGraph(VideoGraph(h264_input, "h264", "h265", h265_output),
           "H.264 to H.265 graph");
  const std::vector<uint8_t> h265 = ReadFile(h265_output);
  Require(!h265.empty(), "VideoEncode(format=h265) produced no bytes");

  lmflow::ffmpeg::VideoDecoder decoder;
  Require(decoder.OpenMemory(h265, &error, AV_CODEC_ID_H265),
          "failed to open H.265 output: " + error);
  int decoded_frames = 0;
  for (;;) {
    lmflow::ffmpeg::VideoFrame frame;
    bool eof = false;
    Require(decoder.NextFrame(&frame, &eof, &error),
            "failed to decode H.265 output: " + error);
    if (eof) break;
    Require(frame.width == frames.front().width &&
                frame.height == frames.front().height &&
                frame.rgb.size() ==
                    static_cast<size_t>(frame.width * frame.height * 3),
            "decoded H.265 frame has unexpected dimensions");
    ++decoded_frames;
  }
  Require(decoded_frames == static_cast<int>(frames.size()),
          "H.264 to H.265 round-trip changed the frame count");

  lmflow::ffmpeg::VideoDecoder wrong_codec;
  Require(!wrong_codec.OpenMemory(h264, &error, AV_CODEC_ID_H265),
          "VideoDecode(format=h265) accepted H.264 input");
  Require(error.find("does not match") != std::string::npos,
          "video codec mismatch error was not descriptive");

  ExpectGraphFailure(VideoGraph(h264_input, "av1", "h265", h265_output),
                     "format must be h264 or h265",
                     "invalid VideoDecode format");
  ExpectGraphFailure(VideoGraph(h264_input, "h264", "av1", h265_output),
                     "format must be h264 or h265",
                     "invalid VideoEncode format");

  std::printf("ffmpeg_graph_test: H.264 -> H.265 graph round-trip passed\n");
}

void TestMediaMux(const TempDir& dir) {
  if (!HasEncoder("libx264")) {
    std::printf("ffmpeg_graph_test: skip MediaMux; libx264 is unavailable\n");
    return;
  }

  std::vector<uint8_t> h264;
  std::string error;
  lmflow::ffmpeg::VideoEncoder video_encoder(AV_CODEC_ID_H264, "mp4");
  for (const auto& frame : MakeVideoFrames()) {
    Require(video_encoder.AddFrame(frame, &error),
            "failed to encode MediaMux video fixture: " + error);
  }
  Require(video_encoder.Finish(&h264, &error),
          "failed to finish MediaMux video fixture: " + error);

  lmflow::ffmpeg::AudioFrame audio;
  audio.sample_rate = 44100;
  audio.channels = 1;
  audio.samples.resize(44100);
  for (size_t i = 0; i < audio.samples.size(); ++i) {
    const double phase = 2.0 * 3.14159265358979323846 * 440.0 * i / 44100.0;
    audio.samples[i] = static_cast<float>(0.25 * std::sin(phase));
  }
  std::vector<uint8_t> mp3;
  lmflow::ffmpeg::AudioEncoder audio_encoder(AV_CODEC_ID_MP3, "mp3");
  Require(audio_encoder.AddFrame(audio, &error),
          "failed to encode MediaMux audio fixture: " + error);
  Require(audio_encoder.Finish(&mp3, &error),
          "failed to finish MediaMux audio fixture: " + error);
  Require(LooksLikeMp3(mp3), "MediaMux audio fixture is not MP3");

  const fs::path video_input = dir.path() / "mux-input-h264.mp4";
  const fs::path audio_input = dir.path() / "mux-input.mp3";
  const fs::path output_path = dir.path() / "mux-output.mp4";
  WriteFile(video_input, h264);
  WriteFile(audio_input, mp3);

  const std::string yaml = std::string(R"(
    nodes:
      - name: video_read
        kernel: VideoFileRead
        output_ports: [video_bytes]
        options: { path: )") + YamlQuote(video_input.string()) + R"( }
      - name: audio_read
        kernel: AudioFileRead
        output_ports: [audio_bytes]
        options: { path: )" + YamlQuote(audio_input.string()) + R"( }
      - name: mux
        kernel: MediaMux
        input_ports: [video_bytes, audio_bytes]
        output_ports: [muxed]
        options: { format: mp4 }
      - name: write
        kernel: VideoFileWrite
        input_ports: [muxed]
        options: { path: )" + YamlQuote(output_path.string()) + R"( }
  )";
  RunGraph(yaml, "MediaMux graph");
  const std::vector<uint8_t> muxed = ReadFile(output_path);
  Require(!muxed.empty(), "MediaMux produced no bytes");

  lmflow::ffmpeg::VideoDecoder video_decoder;
  Require(video_decoder.OpenMemory(muxed, &error, AV_CODEC_ID_H264),
          "failed to open muxed video stream: " + error);
  int video_frames = 0;
  for (;;) {
    lmflow::ffmpeg::VideoFrame frame;
    bool eof = false;
    Require(video_decoder.NextFrame(&frame, &eof, &error),
            "failed to decode muxed video stream: " + error);
    if (eof) break;
    ++video_frames;
  }
  Require(video_frames == static_cast<int>(MakeVideoFrames().size()),
          "MediaMux changed the video frame count: got " +
              std::to_string(video_frames));

  lmflow::ffmpeg::AudioDecoder audio_decoder;
  Require(audio_decoder.OpenMemory(muxed, 0, 0, &error, AV_CODEC_ID_MP3),
          "failed to open muxed audio stream: " + error);
  int audio_frames = 0;
  for (;;) {
    lmflow::ffmpeg::AudioFrame frame;
    bool eof = false;
    Require(audio_decoder.NextFrame(&frame, &eof, &error),
            "failed to decode muxed audio stream: " + error);
    if (eof) break;
    ++audio_frames;
  }
  Require(audio_frames > 0, "MediaMux output has no decodable audio frames");

  const std::string invalid_format = std::string(R"(
    nodes:
      - name: video_read
        kernel: VideoFileRead
        output_ports: [video_bytes]
        options: { path: )") + YamlQuote(video_input.string()) + R"( }
      - name: audio_read
        kernel: AudioFileRead
        output_ports: [audio_bytes]
        options: { path: )" + YamlQuote(audio_input.string()) + R"( }
      - name: mux
        kernel: MediaMux
        input_ports: [video_bytes, audio_bytes]
        output_ports: [muxed]
        options: { format: mkv }
  )";
  ExpectGraphFailure(invalid_format, "format must be mp4", "invalid MediaMux format");

  std::printf("ffmpeg_graph_test: MediaMux audio/video graph passed\n");
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc == 3 && std::strcmp(argv[1], "--fixture-wav") == 0) {
      constexpr int kSampleRate = 44100;
      constexpr int kFrames = 44100;
      std::vector<int16_t> pcm(static_cast<size_t>(kFrames));
      for (int i = 0; i < kFrames; ++i) {
        const double phase = 2.0 * 3.14159265358979323846 * 440.0 * i / kSampleRate;
        pcm[static_cast<size_t>(i)] = static_cast<int16_t>(12000.0 * std::sin(phase));
      }
      fs::create_directories(fs::path(argv[2]).parent_path());
      WriteWav(argv[2], kSampleRate, 1, pcm);
      return 0;
    }
    if (argc == 3 && std::strcmp(argv[1], "--fixture-h264") == 0) {
      if (!HasEncoder("libx264")) return 0;
      std::vector<uint8_t> h264;
      std::string error;
      lmflow::ffmpeg::VideoEncoder encoder(AV_CODEC_ID_H264, "mp4");
      for (const auto& frame : MakeVideoFrames()) {
        Require(encoder.AddFrame(frame, &error),
                "failed to encode H.264 fixture: " + error);
      }
      Require(encoder.Finish(&h264, &error),
              "failed to finish H.264 fixture: " + error);
      fs::create_directories(fs::path(argv[2]).parent_path());
      WriteFile(argv[2], h264);
      return 0;
    }
    TestAvioSeekBounds();
    TestMemoryOutputFlushError();
    const TempDir dir;
    TestAudioRoundTrip(dir);
    TestAudioDecoderResamplerTransitions();
    TestAudioDecoderTimestampOverflow();
    TestAudioDecoderTimestampDiscontinuity();
    TestAudioDecoderResampledTimestamps(dir);
    TestAudioEncoderPacketTimestamps();
    TestVideoRoundTrip(dir);
    TestMediaMux(dir);
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "ffmpeg_graph_test: %s\n", error.what());
    return 1;
  }
}

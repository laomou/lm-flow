#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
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
    const TempDir dir;
    TestAudioRoundTrip(dir);
    TestVideoRoundTrip(dir);
    TestMediaMux(dir);
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "ffmpeg_graph_test: %s\n", error.what());
    return 1;
  }
}

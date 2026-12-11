#define STB_IMAGE_STATIC
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image.h"
#include "stb_image_write.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#include "lmflow/flow.hpp"

namespace {
namespace fs = std::filesystem;

void Require(bool condition, const std::string &message) {
  if (!condition)
    throw std::runtime_error(message);
}

std::string YamlQuote(const std::string &value) {
  std::string out = "\"";
  for (char c : value) {
    if (c == '\\' || c == '"')
      out.push_back('\\');
    out.push_back(c);
  }
  out.push_back('"');
  return out;
}

bool WritePng(const fs::path &path, int width, int height, int channels,
              const std::vector<uint8_t> &pixels) {
  return stbi_write_png(path.string().c_str(), width, height, channels,
                        pixels.data(), width * channels) != 0;
}

bool ReadImage(const fs::path &path, int *width, int *height, int *channels,
               std::vector<uint8_t> *pixels, int desired_channels = 0) {
  int w = 0, h = 0, c = 0;
  uint8_t *data =
      stbi_load(path.string().c_str(), &w, &h, &c, desired_channels);
  c = desired_channels == 0 ? c : desired_channels;
  if (!data)
    return false;
  pixels->assign(data, data + static_cast<size_t>(w) * h * c);
  stbi_image_free(data);
  *width = w;
  *height = h;
  *channels = c;
  return true;
}

void CheckBuffer(const lmflow::Packet &packet, int64_t timestamp, int ndim,
                 const std::vector<int64_t> &shape,
                 const std::vector<int64_t> &strides,
                 const std::vector<uint8_t> &pixels) {
  Require(packet.Timestamp() == timestamp, "unexpected output timestamp");
  LMFlowBuffer buffer{};
  Require(packet.AsBuffer(&buffer), "output is not a BUFFER packet");
  Require(buffer.dtype == LMFLOW_DTYPE_U8, "output dtype is not U8");
  Require(buffer.ndim == ndim, "unexpected output rank");
  for (int i = 0; i < ndim; ++i) {
    Require(buffer.shape[i] == shape[static_cast<size_t>(i)],
            "unexpected output shape");
    Require(buffer.strides[i] == strides[static_cast<size_t>(i)],
            "unexpected output strides");
  }
  const auto *data = static_cast<const uint8_t *>(buffer.data);
  Require(data != nullptr, "output buffer data is null");
  const int64_t rows = shape[0];
  int64_t row_bytes = shape[ndim - 1];
  for (int d = 1; d < ndim - 1; ++d)
    row_bytes *= shape[static_cast<size_t>(d)];
  for (int64_t y = 0; y < rows; ++y) {
    const auto *expected = pixels.data() + static_cast<size_t>(y * row_bytes);
    const auto *actual = data + static_cast<size_t>(y * strides[0]);
    Require(std::equal(expected, expected + row_bytes, actual),
            "output pixels differ");
  }
}

void TestPngRoundTrip(const fs::path &dir) {
  const fs::path input_path = dir / "roundtrip-input.png";
  const fs::path output_path = dir / "roundtrip-output.png";
  const std::vector<uint8_t> pixels{255, 0,  0,  0,  255, 0,  0,  0,  255,
                                    10,  20, 30, 40, 50,  60, 70, 80, 90};
  Require(WritePng(input_path, 3, 2, 3, pixels), "write PNG fixture failed");

  const std::string yaml = std::string(R"(
    nodes:
      - name: read
        kernel: ImageRead
        input_ports: [path]
        output_ports: [image]
      - name: write
        kernel: ImageWrite
        input_ports: [image]
        output_ports: [saved]
        options:
          path: )") + YamlQuote(output_path.string()) +
                           R"(
    input_ports: [path]
    output_ports: [saved]
  )";
  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
  lmflow::Poller poller = graph.add_poller("saved");
  lmflow::Input input = graph.input("path");
  Require(graph.start().ok(),
          std::string("start failed: ") + graph.last_error());
  Require(
      input.send(lmflow::Packet::FromStr(input_path.string().c_str()).At(17))
          .ok(),
      std::string("send failed: ") + graph.last_error());

  auto result = poller.next_timeout(5000);
  Require(result.has_value(), "timed out waiting for image output");
  CheckBuffer(*result, 17, 3, {2, 3, 3}, {9, 3, 1}, pixels);
  Require(graph.finish().ok(),
          std::string("finish failed: ") + graph.last_error());

  int width = 0, height = 0, channels = 0;
  std::vector<uint8_t> decoded;
  Require(ReadImage(output_path, &width, &height, &channels, &decoded),
          "written PNG cannot be decoded");
  Require(width == 3 && height == 2 && channels == 3 && decoded == pixels,
          "written PNG did not round-trip");
}

void TestImageReadSourceMode(const fs::path &dir) {
  const fs::path input_path = dir / "source-input.png";
  const std::vector<uint8_t> pixels{255, 0,  0,  0,  255, 0,  0,  0,  255,
                                    10,  20, 30, 40, 50,  60, 70, 80, 90};
  Require(WritePng(input_path, 3, 2, 3, pixels),
          "write source-mode PNG fixture failed");

  const std::string yaml = std::string(R"(
    nodes:
      - name: read
        kernel: ImageRead
        input_ports: []
        output_ports: [image]
        options: { path: )") +
                           YamlQuote(input_path.string()) +
                           R"( }
    input_ports: []
    output_ports: [image]
  )";
  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
  lmflow::Poller poller = graph.add_poller("image");
  Require(graph.start().ok(),
          std::string("source-mode start failed: ") + graph.last_error());

  auto result = poller.next_timeout(5000);
  Require(result.has_value(), "timed out waiting for source-mode image");
  Require(result->Timestamp() != LMFLOW_TS_UNSET,
          "source-mode image has no assigned timestamp");
  CheckBuffer(*result, result->Timestamp(), 3, {2, 3, 3}, {9, 3, 1}, pixels);
  Require(graph.finish().ok(),
          std::string("source-mode finish failed: ") + graph.last_error());
  Require(!poller.next_timeout(0).has_value(),
          "source-mode graph produced more than one image");
}

void TestBlockRoundTrip(const fs::path &dir) {
  const fs::path input_path = dir / "roundtrip-input.png";
  const fs::path output_path = dir / "block-output.png";
  const std::vector<uint8_t> pixels{255, 0,  0,  0,  255, 0,  0,  0,  255,
                                    10,  20, 30, 40, 50,  60, 70, 80, 90};
  Require(WritePng(input_path, 3, 2, 3, pixels), "write PNG fixture failed");

  const std::string yaml = std::string(R"(
    nodes:
      - name: image_io
        input_ports: [path]
        output_ports: [saved]
        block:
          - name: read
            kernel: ImageRead
            input_ports: [path]
            output_ports: [image]
          - name: write
            kernel: ImageWrite
            input_ports: [image]
            output_ports: [saved]
            options:
              path: )") + YamlQuote(output_path.string()) +
                           R"(
    input_ports: [path]
    output_ports: [saved]
  )";
  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
  lmflow::Poller poller = graph.add_poller("saved");
  lmflow::Input input = graph.input("path");
  Require(graph.start().ok(),
          std::string("block start failed: ") + graph.last_error());
  Require(
      input.send(lmflow::Packet::FromStr(input_path.string().c_str()).At(23))
          .ok(),
      std::string("block send failed: ") + graph.last_error());

  auto result = poller.next_timeout(5000);
  Require(result.has_value(), "timed out waiting for block output");
  CheckBuffer(*result, 23, 3, {2, 3, 3}, {9, 3, 1}, pixels);
  Require(graph.finish().ok(),
          std::string("block finish failed: ") + graph.last_error());

  int width = 0, height = 0, channels = 0;
  std::vector<uint8_t> decoded;
  Require(ReadImage(output_path, &width, &height, &channels, &decoded),
          "block-written PNG cannot be decoded");
  Require(width == 3 && height == 2 && channels == 3 && decoded == pixels,
          "block-written PNG did not round-trip");
}

void TestBgrRoundTrip(const fs::path &dir) {
  const fs::path input_path = dir / "bgr-input.png";
  const fs::path output_path = dir / "bgr-output.png";
  const std::vector<uint8_t> pixels{255, 0,  0,  0,  255, 0,  0,  0,  255,
                                    10,  20, 30, 40, 50,  60, 70, 80, 90};
  std::vector<uint8_t> bgr = pixels;
  for (size_t i = 0; i < bgr.size(); i += 3)
    std::swap(bgr[i], bgr[i + 2]);
  Require(WritePng(input_path, 3, 2, 3, pixels), "write BGR fixture failed");

  const std::string yaml = std::string(R"(
    nodes:
      - name: read
        kernel: ImageRead
        input_ports: [path]
        output_ports: [image]
        options: { color_order: bgr }
      - name: write
        kernel: ImageWrite
        input_ports: [image]
        output_ports: [saved]
        options:
          path: )") + YamlQuote(output_path.string()) +
                           R"(
          color_order: bgr
    input_ports: [path]
    output_ports: [saved]
  )";
  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
  lmflow::Poller poller = graph.add_poller("saved");
  lmflow::Input input = graph.input("path");
  Require(graph.start().ok(),
          std::string("BGR start failed: ") + graph.last_error());
  Require(
      input.send(lmflow::Packet::FromStr(input_path.string().c_str()).At(29))
          .ok(),
      std::string("BGR send failed: ") + graph.last_error());

  auto result = poller.next_timeout(5000);
  Require(result.has_value(), "timed out waiting for BGR output");
  CheckBuffer(*result, 29, 3, {2, 3, 3}, {9, 3, 1}, bgr);
  Require(graph.finish().ok(),
          std::string("BGR finish failed: ") + graph.last_error());

  int width = 0, height = 0, channels = 0;
  std::vector<uint8_t> decoded;
  Require(ReadImage(output_path, &width, &height, &channels, &decoded),
          "BGR-written PNG cannot be decoded");
  Require(width == 3 && height == 2 && channels == 3 && decoded == pixels,
          "BGR-to-RGB round-trip changed pixels");
}

void TestGrayscaleAndJpeg(const fs::path &dir) {
  const fs::path gray_input = dir / "gray-input.png";
  const fs::path gray_output = dir / "gray-output.png";
  std::vector<uint8_t> gray;
  for (int i = 0; i < 12; ++i)
    gray.push_back(static_cast<uint8_t>(i * 17));
  Require(WritePng(gray_input, 4, 3, 1, gray),
          "write grayscale fixture failed");

  const std::string gray_yaml = std::string(R"(
    nodes:
      - name: read
        kernel: ImageRead
        input_ports: [path]
        output_ports: [image]
      - name: write
        kernel: ImageWrite
        input_ports: [image]
        output_ports: [saved]
        options: { path: )") + YamlQuote(gray_output.string()) +
                                R"( }
    input_ports: [path]
    output_ports: [saved]
  )";
  lmflow::Graph gray_graph = lmflow::Graph::from_yaml(gray_yaml.c_str());
  lmflow::Poller gray_poller = gray_graph.add_poller("saved");
  lmflow::Input gray_input_handle = gray_graph.input("path");
  Require(gray_graph.start().ok(),
          std::string("grayscale start failed: ") + gray_graph.last_error());
  Require(gray_input_handle
              .send(lmflow::Packet::FromStr(gray_input.string().c_str()).At(31))
              .ok(),
          std::string("grayscale send failed: ") + gray_graph.last_error());
  auto gray_result = gray_poller.next_timeout(5000);
  Require(gray_result.has_value(), "timed out waiting for grayscale output");
  CheckBuffer(*gray_result, 31, 2, {3, 4}, {4, 1}, gray);
  Require(gray_graph.finish().ok(),
          std::string("grayscale finish failed: ") + gray_graph.last_error());

  int width = 0, height = 0, channels = 0;
  std::vector<uint8_t> decoded;
  Require(ReadImage(gray_output, &width, &height, &channels, &decoded),
          "grayscale PNG cannot be decoded");
  Require(width == 4 && height == 3 && channels == 1 && decoded == gray,
          "grayscale PNG did not round-trip");

  const fs::path jpeg_input = dir / "jpeg-input.png";
  const fs::path jpeg_output = dir / "jpeg-output.jpg";
  const std::vector<uint8_t> uniform(16 * 16, 128);
  Require(WritePng(jpeg_input, 16, 16, 1, uniform),
          "write JPEG fixture failed");
  const std::string jpeg_yaml = std::string(R"(
    nodes:
      - name: read
        kernel: ImageRead
        input_ports: [path]
        output_ports: [image]
      - name: write
        kernel: ImageWrite
        input_ports: [image]
        output_ports: [saved]
        options: { path: )") + YamlQuote(jpeg_output.string()) +
                                R"(, quality: 100 }
    input_ports: [path]
    output_ports: [saved]
  )";
  lmflow::Graph jpeg_graph = lmflow::Graph::from_yaml(jpeg_yaml.c_str());
  lmflow::Poller jpeg_poller = jpeg_graph.add_poller("saved");
  lmflow::Input jpeg_input_handle = jpeg_graph.input("path");
  Require(jpeg_graph.start().ok(),
          std::string("JPEG start failed: ") + jpeg_graph.last_error());
  Require(jpeg_input_handle
              .send(lmflow::Packet::FromStr(jpeg_input.string().c_str()).At(37))
              .ok(),
          std::string("JPEG send failed: ") + jpeg_graph.last_error());
  auto jpeg_result = jpeg_poller.next_timeout(5000);
  Require(jpeg_result.has_value(), "timed out waiting for JPEG output");
  CheckBuffer(*jpeg_result, 37, 2, {16, 16}, {16, 1}, uniform);
  Require(jpeg_graph.finish().ok(),
          std::string("JPEG finish failed: ") + jpeg_graph.last_error());
  Require(ReadImage(jpeg_output, &width, &height, &channels, &decoded, 1),
          "written JPEG cannot be decoded");
  Require(width == 16 && height == 16 && channels == 1 &&
              decoded.size() == uniform.size(),
          "written JPEG has unexpected layout");
  for (size_t i = 0; i < decoded.size(); ++i) {
    Require(std::abs(static_cast<int>(decoded[i]) - 128) <= 2,
            "written JPEG changed uniform grayscale too much");
  }
}

void TestStridedMetadataForwarding(const fs::path &dir) {
  const fs::path output_path = dir / "strided-output.png";
  const int64_t width = 2;
  const int64_t height = 2;
  const int64_t channels = 3;
  const int64_t row_stride = 8;
  std::vector<uint8_t> storage(16, 0xEE);
  const std::vector<uint8_t> pixels{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  for (int64_t y = 0; y < height; ++y) {
    for (int64_t x = 0; x < width * channels; ++x) {
      storage[static_cast<size_t>(y * row_stride + x)] =
          pixels[static_cast<size_t>(y * width * channels + x)];
    }
  }

  LMFlowBuffer buffer{};
  buffer.data = storage.data();
  buffer.shape[0] = height;
  buffer.shape[1] = width;
  buffer.shape[2] = channels;
  buffer.strides[0] = row_stride;
  buffer.strides[1] = channels;
  buffer.strides[2] = 1;
  buffer.ndim = 3;
  buffer.dtype = LMFLOW_DTYPE_U8;
  buffer.device = LMFLOW_DEVICE_CPU;

  const std::string yaml = std::string(R"(
    nodes:
      - name: write
        kernel: ImageWrite
        input_ports: [image]
        output_ports: [saved]
        options: { path: )") +
                           YamlQuote(output_path.string()) + R"( }
    input_ports: [image]
    output_ports: [saved]
  )";
  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
  lmflow::Poller poller = graph.add_poller("saved");
  lmflow::Input input = graph.input("image");
  Require(graph.start().ok(),
          std::string("strided start failed: ") + graph.last_error());

  lmflow::Packet packet = lmflow::Packet::AdoptBuffer(
      buffer, [](void *) {}, const_cast<uint8_t *>(storage.data()));
  Require(packet.SetMetadata("frame_id", int64_t{42}) == LMFLOW_OK,
          "set metadata failed");
  Require(input.send(std::move(packet).At(41)).ok(),
          std::string("strided send failed: ") + graph.last_error());
  auto result = poller.next_timeout(5000);
  Require(result.has_value(), "timed out waiting for strided output");
  CheckBuffer(*result, 41, 3, {height, width, channels},
              {row_stride, channels, 1}, pixels);
  int64_t metadata = 0;
  Require(result->Metadata("frame_id", &metadata) && metadata == 42,
          "ImageWrite did not preserve packet metadata");
  Require(graph.finish().ok(),
          std::string("strided finish failed: ") + graph.last_error());

  int decoded_width = 0, decoded_height = 0, decoded_channels = 0;
  std::vector<uint8_t> decoded;
  Require(ReadImage(output_path, &decoded_width, &decoded_height,
                    &decoded_channels, &decoded),
          "strided-written PNG cannot be decoded");
  Require(decoded_width == width && decoded_height == height &&
              decoded_channels == channels && decoded == pixels,
          "strided buffer was not packed correctly");
}

void TestMemoryCodecRoundTrip() {
  const std::string yaml = R"(
    nodes:
      - name: encode
        kernel: ImageEncode
        input_ports: [image]
        output_ports: [encoded]
        options: { format: png }
      - name: decode
        kernel: ImageDecode
        input_ports: [encoded]
        output_ports: [decoded]
    input_ports: [image]
    output_ports: [encoded, decoded]
  )";
  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
  lmflow::Poller encoded_poller = graph.add_poller("encoded");
  lmflow::Poller decoded_poller = graph.add_poller("decoded");
  lmflow::Input input = graph.input("image");
  Require(graph.start().ok(),
          std::string("memory codec start failed: ") + graph.last_error());

  const int64_t shape[3]{2, 2, 3};
  const std::vector<uint8_t> pixels{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  LMFlowBuffer buffer{};
  lmflow::Packet packet =
      lmflow::Packet::NewBuffer(3, shape, LMFLOW_DTYPE_U8, &buffer);
  Require(!packet.IsEmpty(), "allocate memory codec input failed");
  std::memcpy(buffer.data, pixels.data(), pixels.size());
  Require(input.send(std::move(packet).At(53)).ok(),
          std::string("memory codec send failed: ") + graph.last_error());

  auto encoded = encoded_poller.next_timeout(5000);
  Require(encoded.has_value(), "timed out waiting for encoded bytes");
  const void *bytes = nullptr;
  size_t byte_count = 0;
  Require(encoded->AsBytes(&bytes, &byte_count),
          "ImageEncode output is not BYTES");
  const auto *signature = static_cast<const uint8_t *>(bytes);
  Require(byte_count > 8 && signature[0] == 0x89 && signature[1] == 'P' &&
              signature[2] == 'N' && signature[3] == 'G',
          "ImageEncode did not produce PNG bytes");

  auto decoded = decoded_poller.next_timeout(5000);
  Require(decoded.has_value(), "timed out waiting for decoded image");
  CheckBuffer(*decoded, 53, 3, {2, 2, 3}, {6, 3, 1}, pixels);
  Require(graph.finish().ok(),
          std::string("memory codec finish failed: ") + graph.last_error());
}

void TestGeometryBlock() {
  const std::string yaml = R"(
    nodes:
      - name: geometry
        input_ports: [image]
        output_ports: [out]
        block:
          - name: resize
            kernel: ResizeKernel
            input_ports: [image]
            output_ports: [resized]
            options: { width: 6, height: 4, interpolation: nearest }
          - name: crop
            kernel: CropKernel
            input_ports: [resized]
            output_ports: [cropped]
            options: { x: 1, y: 1, width: 4, height: 2 }
          - name: flip
            kernel: FlipKernel
            input_ports: [cropped]
            output_ports: [out]
            options: { axis: horizontal }
    input_ports: [image]
    output_ports: [out]
  )";
  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
  lmflow::Poller poller = graph.add_poller("out");
  lmflow::Input input = graph.input("image");
  Require(graph.start().ok(),
          std::string("geometry start failed: ") + graph.last_error());

  const int64_t shape[3]{2, 3, 3};
  std::vector<uint8_t> pixels;
  for (int i = 0; i < 18; ++i)
    pixels.push_back(static_cast<uint8_t>(i + 1));
  LMFlowBuffer buffer{};
  lmflow::Packet packet =
      lmflow::Packet::NewBuffer(3, shape, LMFLOW_DTYPE_U8, &buffer);
  Require(!packet.IsEmpty(), "allocate geometry input failed");
  std::memcpy(buffer.data, pixels.data(), pixels.size());
  Require(input.send(std::move(packet).At(61)).ok(),
          std::string("geometry send failed: ") + graph.last_error());

  auto result = poller.next_timeout(5000);
  Require(result.has_value(), "timed out waiting for geometry output");
  const std::vector<uint8_t> expected{7,  8,  9,  4,  5,  6,  4,  5,
                                      6,  1,  2,  3,  16, 17, 18, 13,
                                      14, 15, 13, 14, 15, 10, 11, 12};
  CheckBuffer(*result, 61, 3, {2, 4, 3}, {12, 3, 1}, expected);
  Require(graph.finish().ok(),
          std::string("geometry finish failed: ") + graph.last_error());
}

void TestImageSequenceRoundTrip(const fs::path &dir) {
  const fs::path input_dir = dir / "sequence-input";
  const fs::path output_dir = dir / "sequence-output";
  fs::create_directories(input_dir);
  const std::vector<uint8_t> first{1, 2, 3, 4, 5, 6};
  const std::vector<uint8_t> second{11, 12, 13, 14, 15, 16};
  Require(WritePng(input_dir / "frame_000.png", 1, 2, 3, first),
          "write first sequence fixture failed");
  Require(WritePng(input_dir / "frame_002.png", 1, 2, 3, second),
          "write second sequence fixture failed");

  const std::string yaml = std::string(R"(
    nodes:
      - name: read
        kernel: ImageSequenceRead
        input_ports: []
        output_ports: [image]
        options:
          pattern: )") + YamlQuote((input_dir / "frame_%03d.png").string()) +
                          R"(
          start: 0
          step: 2
          count: 2
      - name: write
        kernel: ImageSequenceWrite
        input_ports: [image]
        output_ports: []
        options:
          pattern: )" + YamlQuote((output_dir / "out_%04d.png").string()) +
                          R"(
          start: 10
          step: 3
    input_ports: []
    output_ports: []
  )";
  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
  Require(graph.start().ok(),
          std::string("sequence start failed: ") + graph.last_error());
  Require(graph.finish().ok(),
          std::string("sequence finish failed: ") + graph.last_error());

  int width = 0, height = 0, channels = 0;
  std::vector<uint8_t> decoded;
  Require(ReadImage(output_dir / "out_0010.png", &width, &height, &channels,
                    &decoded) &&
              width == 1 && height == 2 && channels == 3 && decoded == first,
          "first sequence output did not round-trip");
  Require(ReadImage(output_dir / "out_0013.png", &width, &height, &channels,
                    &decoded) &&
              width == 1 && height == 2 && channels == 3 && decoded == second,
          "second sequence output did not round-trip");
  Require(!fs::exists(output_dir / "out_0016.png"),
          "sequence writer produced an unexpected third frame");

  const std::string auto_yaml = std::string(R"(
    nodes:
      - name: read
        kernel: ImageSequenceRead
        input_ports: []
        output_ports: [image]
        options:
          pattern: )") + YamlQuote((input_dir / "frame_%03d.png").string()) +
                          R"(
          start: 0
          step: 2
    input_ports: []
    output_ports: [image]
  )";
  lmflow::Graph auto_graph = lmflow::Graph::from_yaml(auto_yaml.c_str());
  lmflow::Poller poller = auto_graph.add_poller("image");
  Require(auto_graph.start().ok(),
          std::string("auto-sequence start failed: ") + auto_graph.last_error());
  auto one = poller.next_timeout(5000);
  auto two = poller.next_timeout(5000);
  Require(one.has_value() && two.has_value(),
          "auto sequence did not emit both available frames");
  Require(auto_graph.finish().ok(),
          std::string("auto-sequence finish failed: ") + auto_graph.last_error());
  Require(!poller.next_timeout(0).has_value(),
          "auto sequence did not stop at the first missing index");
}

void TestImageSequenceFailures(const fs::path &dir) {
  const auto expect_start_failure = [](const std::string &yaml,
                                       const std::string &text) {
    lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
    Require(!graph.start().ok(),
            "invalid image sequence config unexpectedly started");
    Require(std::string(graph.last_error()).find(text) != std::string::npos,
            "image sequence config error is not descriptive: " +
                std::string(graph.last_error()));
  };
  expect_start_failure(R"(
    nodes:
      - name: read
        kernel: ImageSequenceRead
        input_ports: []
        output_ports: [image]
    input_ports: []
    output_ports: [image]
  )",
                       "pattern");
  expect_start_failure(R"(
    nodes:
      - name: read
        kernel: ImageSequenceRead
        input_ports: []
        output_ports: [image]
        options: { pattern: "/tmp/frame.png" }
    input_ports: []
    output_ports: [image]
  )",
                       "placeholder");
  expect_start_failure(R"(
    nodes:
      - name: write
        kernel: ImageSequenceWrite
        input_ports: [image]
        output_ports: []
        options: { pattern: "/tmp/frame_%03d.png", step: 0 }
    input_ports: [image]
    output_ports: []
  )",
                       "step");

  const std::string missing_yaml = std::string(R"(
    nodes:
      - name: read
        kernel: ImageSequenceRead
        input_ports: []
        output_ports: [image]
        options:
          pattern: )") + YamlQuote((dir / "missing_%03d.png").string()) +
                          R"(
    input_ports: []
    output_ports: [image]
  )";
  lmflow::Graph missing_graph = lmflow::Graph::from_yaml(missing_yaml.c_str());
  lmflow::Poller poller = missing_graph.add_poller("image");
  Require(missing_graph.start().ok(), "missing sequence graph failed to start");
  Require(!missing_graph.finish().ok(),
          "sequence with no matching images unexpectedly succeeded");
  Require(std::string(missing_graph.last_error()).find("no images found") !=
              std::string::npos,
          "missing sequence error is not descriptive");
  (void)poller;
}

void TestImageToAsciiImageAndVideoFrames() {
  const std::string yaml = R"(
    nodes:
      - name: ascii
        kernel: ImageToAscii
        input_ports: [frame]
        output_ports: [text]
        options: { width: 4, charset: " .#@" }
    input_ports: [frame]
    output_ports: [text]
  )";
  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
  lmflow::Poller poller = graph.add_poller("text");
  lmflow::Input input = graph.input("frame");
  Require(graph.start().ok(),
          std::string("ascii start failed: ") + graph.last_error());

  const int64_t gray_shape[2]{2, 4};
  const std::vector<uint8_t> gray{0, 85, 170, 255, 255, 170, 85, 0};
  LMFlowBuffer gray_buffer{};
  lmflow::Packet gray_packet =
      lmflow::Packet::NewBuffer(2, gray_shape, LMFLOW_DTYPE_U8, &gray_buffer);
  Require(!gray_packet.IsEmpty(), "allocate grayscale ascii input failed");
  std::memcpy(gray_buffer.data, gray.data(), gray.size());
  Require(input.send(std::move(gray_packet).At(71)).ok(),
          std::string("grayscale ascii send failed: ") + graph.last_error());
  auto gray_result = poller.next_timeout(5000);
  Require(gray_result.has_value(), "timed out waiting for grayscale ASCII");
  const char *gray_text = nullptr;
  Require(gray_result->AsStr(&gray_text) && gray_text &&
              std::string(gray_text) == " .#@\n",
          "grayscale ASCII output is incorrect");
  Require(gray_result->Timestamp() == 71,
          "ImageToAscii did not preserve the frame timestamp");

  const int64_t rgb_shape[3]{2, 2, 3};
  const std::vector<uint8_t> rgb{0, 0, 0, 255, 255, 255,
                                 255, 255, 255, 0, 0, 0};
  LMFlowBuffer rgb_buffer{};
  lmflow::Packet rgb_packet =
      lmflow::Packet::NewBuffer(3, rgb_shape, LMFLOW_DTYPE_U8, &rgb_buffer);
  Require(!rgb_packet.IsEmpty(), "allocate RGB ascii input failed");
  std::memcpy(rgb_buffer.data, rgb.data(), rgb.size());
  Require(rgb_packet.SetMetadata("video.width", int64_t{2}) == LMFLOW_OK,
          "set video metadata failed");
  Require(input.send(std::move(rgb_packet).At(72)).ok(),
          std::string("RGB ascii send failed: ") + graph.last_error());
  auto rgb_result = poller.next_timeout(5000);
  Require(rgb_result.has_value(), "timed out waiting for video-frame ASCII");
  const char *rgb_text = nullptr;
  Require(rgb_result->AsStr(&rgb_text) && rgb_text &&
              std::string(rgb_text) == " @\n",
          "video-frame ASCII output is incorrect");
  Require(rgb_result->Timestamp() == 72,
          "ImageToAscii did not preserve the video frame timestamp");
  Require(graph.finish().ok(),
          std::string("ascii finish failed: ") + graph.last_error());
}

void TestImageKernelConfigFailures() {
  const auto expect_start_failure = [](const std::string &yaml,
                                       const std::string &text) {
    lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
    Require(!graph.start().ok(),
            "invalid image kernel config unexpectedly started: " + yaml);
    Require(std::string(graph.last_error()).find(text) != std::string::npos,
            "image kernel config error is not descriptive: " +
                std::string(graph.last_error()));
  };
  expect_start_failure(R"(
    nodes:
      - name: read
        kernel: ImageRead
        input_ports: []
        output_ports: [image]
    input_ports: []
    output_ports: [image]
  )",
                       "path");
  expect_start_failure(R"(
    nodes:
      - name: read
        kernel: ImageRead
        input_ports: [path]
        output_ports: [image]
        options: { path: "/tmp/input.png" }
    input_ports: [path]
    output_ports: [image]
  )",
                       "source mode");
  expect_start_failure(R"(
    nodes:
      - name: encode
        kernel: ImageEncode
        input_ports: [image]
        output_ports: [encoded]
        options: { format: bmp }
    input_ports: [image]
    output_ports: [encoded]
  )",
                       "format");
  expect_start_failure(R"(
    nodes:
      - name: resize
        kernel: ResizeKernel
        input_ports: [image]
        output_ports: [resized]
        options: { width: 0, height: 4 }
    input_ports: [image]
    output_ports: [resized]
  )",
                       "width");
  expect_start_failure(R"(
    nodes:
      - name: resize
        kernel: ResizeKernel
        input_ports: [image]
        output_ports: [resized]
        options: { width: 4, height: 4, interpolation: 3 }
    input_ports: [image]
    output_ports: [resized]
  )",
                       "interpolation");
  expect_start_failure(R"(
    nodes:
      - name: crop
        kernel: CropKernel
        input_ports: [image]
        output_ports: [cropped]
        options: { x: 0, y: 0, width: 0, height: 2 }
    input_ports: [image]
    output_ports: [cropped]
  )",
                       "width");
  expect_start_failure(R"(
    nodes:
      - name: flip
        kernel: FlipKernel
        input_ports: [image]
        output_ports: [flipped]
        options: { axis: diagonal }
    input_ports: [image]
    output_ports: [flipped]
  )",
                       "axis");
}

void TestConfigurationAndRuntimeFailures(const fs::path &dir) {
  const fs::path output_path = dir / "error-output.png";
  const std::string missing_file_yaml = std::string(R"(
    nodes:
      - name: read
        kernel: ImageRead
        input_ports: [path]
        output_ports: [image]
      - name: write
        kernel: ImageWrite
        input_ports: [image]
        output_ports: [saved]
        options: { path: )") + YamlQuote(output_path.string()) +
                                        R"( }
    input_ports: [path]
    output_ports: [saved]
  )";
  lmflow::Graph missing_file_graph =
      lmflow::Graph::from_yaml(missing_file_yaml.c_str());
  lmflow::Poller missing_file_poller = missing_file_graph.add_poller("saved");
  lmflow::Input missing_file_input = missing_file_graph.input("path");
  Require(missing_file_graph.start().ok(),
          "missing-file graph failed to start");
  const std::string missing_path = (dir / "does-not-exist.png").string();
  const lmflow::Status missing_send = missing_file_input.send(
      lmflow::Packet::FromStr(missing_path.c_str()).At(1));
  Require(missing_send.ok(),
          std::string("missing-file send failed: code=") +
              std::to_string(static_cast<int>(missing_send.code())) + ": " +
              missing_file_graph.last_error());
  Require(!missing_file_graph.finish().ok(),
          "missing input file unexpectedly succeeded");
  Require(std::string(missing_file_graph.last_error())
                  .find("failed to decode image") != std::string::npos,
          "missing input file error is not descriptive");

  const std::string bad_decode_yaml = R"(
    nodes:
      - name: decode
        kernel: ImageDecode
        input_ports: [encoded]
        output_ports: [image]
    input_ports: [encoded]
    output_ports: [image]
  )";
  lmflow::Graph bad_decode_graph =
      lmflow::Graph::from_yaml(bad_decode_yaml.c_str());
  Require(bad_decode_graph.start().ok(),
          "invalid-decode graph failed to start");
  Require(bad_decode_graph.input("encoded")
              .send(lmflow::Packet::FromBytes("not an image", 12).At(2))
              .ok(),
          "invalid encoded bytes send failed");
  Require(!bad_decode_graph.finish().ok(),
          "invalid encoded bytes unexpectedly decoded");
  Require(std::string(bad_decode_graph.last_error()).find("failed to decode") !=
              std::string::npos,
          "invalid encoded bytes error is not descriptive");

  const std::string bad_crop_yaml = R"(
    nodes:
      - name: crop
        kernel: CropKernel
        input_ports: [image]
        output_ports: [cropped]
        options: { x: 3, y: 0, width: 2, height: 2 }
    input_ports: [image]
    output_ports: [cropped]
  )";
  lmflow::Graph bad_crop_graph =
      lmflow::Graph::from_yaml(bad_crop_yaml.c_str());
  Require(bad_crop_graph.start().ok(), "bad-crop graph failed to start");
  const int64_t square_shape[3]{2, 2, 1};
  LMFlowBuffer square_buffer{};
  lmflow::Packet square_packet = lmflow::Packet::NewBuffer(
      3, square_shape, LMFLOW_DTYPE_U8, &square_buffer);
  Require(!square_packet.IsEmpty(), "allocate bad-crop input failed");
  Require(
      bad_crop_graph.input("image").send(std::move(square_packet).At(3)).ok(),
      "bad-crop send failed");
  Require(!bad_crop_graph.finish().ok(),
          "out-of-bounds crop unexpectedly succeeded");
  Require(std::string(bad_crop_graph.last_error()).find("outside") !=
              std::string::npos,
          "out-of-bounds crop error is not descriptive");

  const std::string bad_extension_yaml = std::string(R"(
    nodes:
      - name: write
        kernel: ImageWrite
        input_ports: [image]
        output_ports: [saved]
        options: { path: )") + YamlQuote((dir / "output.bmp").string()) +
                                         R"( }
    input_ports: [image]
    output_ports: [saved]
  )";
  lmflow::Graph bad_extension_graph =
      lmflow::Graph::from_yaml(bad_extension_yaml.c_str());
  Require(!bad_extension_graph.start().ok(),
          "unsupported output extension unexpectedly started");
  Require(std::string(bad_extension_graph.last_error()).find(".png") !=
              std::string::npos,
          "unsupported extension error is not descriptive");

  const std::string bad_color_yaml = "nodes:\n"
                                     "  - name: read\n"
                                     "    kernel: ImageRead\n"
                                     "    input_ports: [path]\n"
                                     "    output_ports: [image]\n"
                                     "    options: { color_order: xyz }\n"
                                     "input_ports: [path]\n"
                                     "output_ports: [image]\n";
  lmflow::Graph bad_color_graph =
      lmflow::Graph::from_yaml(bad_color_yaml.c_str());
  Require(!bad_color_graph.start().ok(),
          "invalid color_order unexpectedly started");
  Require(std::string(bad_color_graph.last_error()).find("color_order") !=
              std::string::npos,
          "invalid color_order error is not descriptive");

  const std::string bad_quality_yaml = std::string(R"(
    nodes:
      - name: write
        kernel: ImageWrite
        input_ports: [image]
        output_ports: [saved]
        options: { path: )") + YamlQuote(output_path.string()) +
                                       R"(, quality: 101 }
    input_ports: [image]
    output_ports: [saved]
  )";
  lmflow::Graph bad_quality_graph =
      lmflow::Graph::from_yaml(bad_quality_yaml.c_str());
  Require(!bad_quality_graph.start().ok(),
          "invalid JPEG quality unexpectedly started");
  Require(std::string(bad_quality_graph.last_error()).find("quality") !=
              std::string::npos,
          "invalid quality error is not descriptive");
}
} // namespace

int main() {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "lmflow-image-io-test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  if (ec) {
    std::fprintf(stderr, "create temp dir failed: %s\n", ec.message().c_str());
    return 1;
  }

  try {
    TestPngRoundTrip(dir);
    TestImageReadSourceMode(dir);
    TestBlockRoundTrip(dir);
    TestBgrRoundTrip(dir);
    TestGrayscaleAndJpeg(dir);
    TestStridedMetadataForwarding(dir);
    TestMemoryCodecRoundTrip();
    TestGeometryBlock();
    TestImageSequenceRoundTrip(dir);
    TestImageSequenceFailures(dir);
    TestImageToAsciiImageAndVideoFrames();
    TestImageKernelConfigFailures();
    TestConfigurationAndRuntimeFailures(dir);
  } catch (const std::exception &error) {
    std::fprintf(stderr, "image io graph test failed: %s\n", error.what());
    return 2;
  }

  fs::remove_all(dir, ec);
  std::printf("image io graph test ok\n");
  return 0;
}

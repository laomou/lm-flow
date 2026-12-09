#include <chrono>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#include <opencv2/imgcodecs.hpp>

#include "lmflow/flow.hpp"
#include "lmflow/opencv.hpp"

namespace {

void Require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

std::string YamlString(const std::filesystem::path& path) {
  std::string escaped;
  for (char c : path.generic_string()) {
    if (c == '\\' || c == '"') escaped.push_back('\\');
    escaped.push_back(c);
  }
  return "\"" + escaped + "\"";
}

class TempDirectory {
 public:
  TempDirectory() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            ("lmflow-image-io-" + std::to_string(stamp));
    std::filesystem::create_directories(path_);
  }

  ~TempDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

cv::Mat MakeImage() {
  cv::Mat image(3, 4, CV_8UC3);
  for (int row = 0; row < image.rows; ++row) {
    for (int col = 0; col < image.cols; ++col) {
      image.at<cv::Vec3b>(row, col) =
          cv::Vec3b(static_cast<uchar>(row * 40 + col * 3),
                    static_cast<uchar>(row * 5 + col * 17 + 11),
                    static_cast<uchar>(255 - row * 30 - col * 9));
    }
  }
  return image;
}

void RequireSameImage(const cv::Mat& expected, const cv::Mat& actual) {
  Require(expected.size() == actual.size() && expected.type() == actual.type(),
          "image shape or type changed");
  Require(cv::norm(expected, actual, cv::NORM_INF) == 0.0,
          "image pixels changed");
}

void SetTestMetadata(lmflow::Packet& packet) {
  Require(packet.SetMetadata("frame_id", int64_t{42}) == LMFLOW_OK,
          "failed to set frame_id metadata");
  Require(packet.SetMetadata("gain", 1.5) == LMFLOW_OK,
          "failed to set gain metadata");
  Require(packet.SetMetadata("valid", true) == LMFLOW_OK,
          "failed to set valid metadata");
  Require(packet.SetMetadata("label", "image-frame") == LMFLOW_OK,
          "failed to set label metadata");
}

void RequireTestMetadata(const lmflow::Packet& packet) {
  int64_t frame_id = 0;
  double gain = 0.0;
  bool valid = false;
  const char* label = nullptr;
  Require(packet.Metadata("frame_id", &frame_id) && frame_id == 42,
          "frame_id metadata was dropped or changed");
  Require(packet.Metadata("gain", &gain) && gain == 1.5,
          "gain metadata was dropped or changed");
  Require(packet.Metadata("valid", &valid) && valid,
          "valid metadata was dropped or changed");
  Require(packet.Metadata("label", &label) && label &&
              std::string(label) == "image-frame",
          "label metadata was dropped or changed");
}

void TestFileRoundTrip(const std::filesystem::path& directory) {
  const cv::Mat original = MakeImage();
  const auto input_path = directory / "input.png";
  const auto output_path = directory / "output.png";
  Require(cv::imwrite(input_path.generic_string(), original),
          "failed to create test input image");

  const std::string yaml = R"yaml(
    nodes:
      - name: read
        kernel: ImReadKernel
        output_ports: [image]
        options: {path: )yaml" + YamlString(input_path) + R"yaml(, flags: 1}
      - name: encode
        kernel: ImEncodeKernel
        input_ports: [image]
        output_ports: [encoded]
        options: {ext: png, params: [16, 9]}
      - name: decode
        kernel: ImDecodeKernel
        input_ports: [encoded]
        output_ports: [decoded]
        options: {flags: 1}
      - name: write
        kernel: ImWriteKernel
        input_ports: [decoded]
        options: {path: )yaml" + YamlString(output_path) + R"yaml(, params: [16, 9]}
  )yaml";

  lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
  Require(graph.start().ok(), std::string("failed to start image graph: ") +
                                  graph.last_error());
  Require(graph.finish().ok(), std::string("image graph failed: ") +
                                   graph.last_error());

  const cv::Mat actual = cv::imread(output_path.generic_string(), cv::IMREAD_COLOR);
  Require(!actual.empty(), "ImWriteKernel did not create a readable image");
  RequireSameImage(original, actual);
}

void TestEncode(lmflow::Packet packet, const cv::Mat& expected) {
  lmflow::Graph graph = lmflow::Graph::from_yaml(R"yaml(
    nodes:
      - name: encode
        kernel: ImEncodeKernel
        input_ports: [in]
        output_ports: [out]
        options: {ext: .png}
    input_ports: [in]
    output_ports: [out]
  )yaml");
  lmflow::Poller poller = graph.add_poller("out");
  lmflow::Input input = graph.input("in");
  Require(graph.start().ok(), std::string("failed to start encode graph: ") +
                                  graph.last_error());
  SetTestMetadata(packet);
  Require(input.send(std::move(packet).At(17)).ok(), "failed to send image");
  auto output = poller.next_timeout(2000);
  Require(output.has_value(), "ImEncodeKernel produced no output");
  Require(output->Timestamp() == 17, "ImEncodeKernel changed timestamp");
  RequireTestMetadata(*output);

  const void* bytes = nullptr;
  size_t size = 0;
  Require(output->AsBytes(&bytes, &size) && bytes != nullptr && size > 0,
          "ImEncodeKernel output is not non-empty encoded bytes");
  const cv::Mat decoded = cv::imdecode(cv::Mat(1, static_cast<int>(size), CV_8U,
                                               const_cast<void*>(bytes)),
                                       cv::IMREAD_COLOR);
  Require(!decoded.empty(), "ImEncodeKernel produced invalid image bytes");
  RequireSameImage(expected, decoded);
  Require(graph.finish().ok(), std::string("encode graph failed: ") +
                                   graph.last_error());
}

void TestDecode(lmflow::Packet packet, const cv::Mat& expected) {
  lmflow::Graph graph = lmflow::Graph::from_yaml(R"yaml(
    nodes:
      - name: decode
        kernel: ImDecodeKernel
        input_ports: [in]
        output_ports: [out]
        options: {flags: 1}
    input_ports: [in]
    output_ports: [out]
  )yaml");
  lmflow::Poller poller = graph.add_poller("out");
  lmflow::Input input = graph.input("in");
  Require(graph.start().ok(), std::string("failed to start decode graph: ") +
                                  graph.last_error());
  SetTestMetadata(packet);
  Require(input.send(std::move(packet).At(23)).ok(), "failed to send encoded bytes");
  auto output = poller.next_timeout(2000);
  Require(output.has_value(), "ImDecodeKernel produced no output");
  Require(output->Timestamp() == 23, "ImDecodeKernel changed timestamp");
  RequireTestMetadata(*output);
  const cv::Mat actual = lmflow::CvView(*output);
  RequireSameImage(expected, actual);
  Require(graph.finish().ok(), std::string("decode graph failed: ") +
                                   graph.last_error());
}

void ExpectFailure(const std::string& yaml, const std::string& expected_error,
                   lmflow::Packet packet = lmflow::Packet()) {
  try {
    lmflow::Graph graph = lmflow::Graph::from_yaml(yaml.c_str());
    lmflow::Status status = graph.start();
    if (status.ok() && !packet.IsEmpty()) {
      lmflow::Input input = graph.input("in");
      status = input.send(std::move(packet).At(1));
    }
    if (status.ok()) status = graph.finish();
    Require(!status.ok(), "graph unexpectedly succeeded");
    const std::string error = graph.last_error();
    Require(error.find(expected_error) != std::string::npos,
            "unexpected graph error: " + error);
  } catch (const std::exception& error) {
    Require(std::string(error.what()).find(expected_error) != std::string::npos,
            std::string("unexpected exception: ") + error.what());
  }
}

void TestFailures(const std::filesystem::path& directory) {
  ExpectFailure(R"yaml(
    nodes:
      - name: read
        kernel: ImReadKernel
        output_ports: [out]
  )yaml", "options.path");

  ExpectFailure(R"yaml(
    nodes:
      - name: read
        kernel: ImReadKernel
        output_ports: [out]
        options: {path: 'definitely-missing-lmflow-image.png'}
  )yaml", "imread");

  ExpectFailure(R"yaml(
    nodes:
      - name: encode
        kernel: ImEncodeKernel
        input_ports: [in]
        output_ports: [out]
        options: {ext: .not-a-codec}
    input_ports: [in]
    output_ports: [out]
  )yaml", "imencode", lmflow::PacketFromMat(MakeImage()));

  ExpectFailure(R"yaml(
    nodes:
      - name: decode
        kernel: ImDecodeKernel
        input_ports: [in]
        output_ports: [out]
    input_ports: [in]
    output_ports: [out]
  )yaml", "imdecode", lmflow::Packet::FromBytes("not an image", 12));

  const std::string write_yaml = R"yaml(
    nodes:
      - name: read
        kernel: ImReadKernel
        output_ports: [image]
        options: {path: )yaml" + YamlString(directory / "roundtrip-input.png") +
                              R"yaml(}
      - name: write
        kernel: ImWriteKernel
        input_ports: [image]
        options: {path: )yaml" + YamlString(directory / "missing" / "output.png") +
                              R"yaml(}
  )yaml";
  Require(cv::imwrite((directory / "roundtrip-input.png").generic_string(), MakeImage()),
          "failed to create test input image");
  ExpectFailure(write_yaml, "imwrite");
}

}  // namespace

int main() {
  try {
    const TempDirectory directory;
    const cv::Mat original = MakeImage();
    TestFileRoundTrip(directory.path());

    std::vector<uchar> encoded;
    Require(cv::imencode(".png", original, encoded),
            "failed to encode test image");
    TestEncode(lmflow::PacketFromMat(original), original);
    TestDecode(lmflow::Packet::FromBytes(encoded.data(), encoded.size()), original);
    TestFailures(directory.path());

    std::printf("image_io_graph_test: all assertions passed\n");
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "image_io_graph_test: %s\n", error.what());
    return 1;
  }
}

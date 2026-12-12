// lmflow OpenCV adapter 单元测试 —— 需要 OpenCV,并链接引擎库。
//
//   g++ -std=c++17 -Iinclude adapters/opencv/tests/opencv_test.cc target/release/liblmflow.a
//       $(pkg-config --cflags --libs opencv4) -lpthread -ldl -lm -o lmflow_opencv_test
//   (以上两行是一条命令;这里不用反斜杠续行,免得 -Werror=comment 报「多行注释」)
//
// 覆盖:引擎分配、复制输入、零拷贝 adopt、非连续 ROI、CoW 与 owner 生命周期。

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>

#include "lmflow/opencv.hpp"

#define CHECK(condition)                                                        \
  do {                                                                          \
    if (!(condition)) {                                                         \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, \
                   #condition);                                                 \
      return EXIT_FAILURE;                                                      \
    }                                                                           \
  } while (false)

static void ReleaseExternalBuffer(void*) {}

static lmflow::Packet AdoptExternalBuffer(const LMFlowBuffer& buffer) {
  lmflow::Packet packet =
      lmflow::Packet::AdoptBuffer(buffer, &ReleaseExternalBuffer, nullptr);
  if (packet.IsEmpty()) {
    const char* error = lmflow_last_error();
    throw std::runtime_error(std::string("failed to adopt test buffer: ") +
                             (error ? error : "unknown error"));
  }
  return packet;
}

template <typename F>
static bool RejectsWith(F&& fn, const std::string& expected) {
  try {
    fn();
  } catch (const std::invalid_argument& error) {
    return std::string(error.what()).find(expected) != std::string::npos;
  }
  return false;
}

static bool RejectsPacketWithBothViews(const LMFlowBuffer& buffer,
                                       const std::string& expected) {
  lmflow::Packet packet = AdoptExternalBuffer(buffer);
  cv::Mat mutable_view;
  const bool view_rejected =
      RejectsWith([&] { (void)lmflow::CvView(packet); }, expected);
  const bool mutable_rejected =
      RejectsWith([&] { (void)lmflow::CvMutable(packet, &mutable_view); }, expected);
  return view_rejected && mutable_rejected;
}

int main() {
  // 1) 引擎分配缓冲 -> cv::Mat 写入 -> 只读视图读回
  {
    cv::Mat m;
    lmflow::Packet p = lmflow::NewMatPacket(3, 4, 1, LMFLOW_DTYPE_U8, &m);
    CHECK(m.rows == 3 && m.cols == 4 && m.channels() == 1);
    m.at<uint8_t>(1, 2) = 200;
    const cv::Mat v = lmflow::CvView(p);
    CHECK(v.at<uint8_t>(1, 2) == 200);
  }

  // 2) 连续多通道 Mat -> 包(拷贝)-> 视图,内容逐字节一致
  {
    cv::Mat src(2, 3, CV_8UC3);
    for (int i = 0; i < 2 * 3 * 3; ++i) src.data[i] = static_cast<uint8_t>(i);
    lmflow::Packet p = lmflow::PacketFromMat(src);
    const cv::Mat v = lmflow::CvView(p);
    CHECK(v.rows == 2 && v.cols == 3 && v.channels() == 3);
    CHECK(std::equal(src.data, src.data + 18, v.data));
  }

  // 3) 非连续 ROI Mat -> 包:必须按 strides 拷对(引擎侧 N 维 strided copy)
  {
    cv::Mat big(4, 4, CV_8UC1);
    for (int i = 0; i < 16; ++i) big.data[i] = static_cast<uint8_t>(i);
    cv::Mat roi = big(cv::Rect(1, 1, 2, 2));  // 取中间 2x2:step0=4、cols=2 → 非连续
    CHECK(!roi.isContinuous());
    lmflow::Packet p = lmflow::PacketFromMat(roi);
    const cv::Mat v = lmflow::CvView(p);
    // big[1..2][1..2] = 值 5,6,9,10
    CHECK(v.at<uint8_t>(0, 0) == 5 && v.at<uint8_t>(0, 1) == 6);
    CHECK(v.at<uint8_t>(1, 0) == 9 && v.at<uint8_t>(1, 1) == 10);
  }

  // 4) 可写 CoW:独占的包应能就地改写
  {
    cv::Mat m;
    lmflow::Packet p = lmflow::NewMatPacket(2, 2, 1, LMFLOW_DTYPE_U8, &m);
    m.setTo(0);
    cv::Mat mut;
    LMFlowStatus st = lmflow::CvMutable(p, &mut);
    CHECK(st == LMFLOW_OK);
    mut.at<uint8_t>(0, 0) = 42;
    const cv::Mat v = lmflow::CvView(p);
    CHECK(v.at<uint8_t>(0, 0) == 42);
  }

  // 5) 连续 Mat 零拷贝 adopt:地址相同,原 header 释放后 Packet 仍持有 allocation
  {
    cv::Mat src(2, 3, CV_8UC3);
    for (int i = 0; i < 18; ++i) src.data[i] = static_cast<uint8_t>(i + 1);
    const uint8_t* address = src.data;
    lmflow::Packet p = lmflow::AdoptMat(std::move(src));
    CHECK(src.empty());
    const cv::Mat v = lmflow::CvView(p);
    CHECK(v.data == address);
    CHECK(v.at<cv::Vec3b>(1, 2)[2] == 18);
  }

  // 6) ROI 零拷贝:保留 data 起点和行步长;释放 base/roi header 后 Packet 仍有效
  {
    cv::Mat big(4, 5, CV_8UC1);
    for (int i = 0; i < 20; ++i) big.data[i] = static_cast<uint8_t>(i);
    cv::Mat roi = big(cv::Rect(1, 1, 3, 2));
    const uint8_t* address = roi.data;
    const size_t row_step = roi.step[0];
    lmflow::Packet p = lmflow::AdoptMat(std::move(roi));
    big.release();
    const cv::Mat v = lmflow::CvView(p);
    CHECK(v.data == address);
    CHECK(v.step[0] == row_step);
    CHECK(v.at<uint8_t>(0, 0) == 6 && v.at<uint8_t>(1, 2) == 13);
  }

  // 7) adopted Mat 是 READONLY:请求可写视图必须 CoW,不能污染仍存在的 alias
  {
    cv::Mat src(2, 2, CV_8UC1);
    src.setTo(7);
    cv::Mat alias = src;
    CHECK(alias.u && alias.u->refcount == 2);
    const uint8_t* source_address = src.data;
    {
      lmflow::Packet p = lmflow::AdoptMat(std::move(src));
      CHECK(alias.u->refcount == 2);
      cv::Mat mut;
      CHECK(lmflow::CvMutable(p, &mut) == LMFLOW_OK);
      CHECK(mut.data != source_address);
      CHECK(alias.u->refcount == 1);
      mut.at<uint8_t>(0, 0) = 99;
      CHECK(alias.at<uint8_t>(0, 0) == 7);
      CHECK(lmflow::CvView(p).at<uint8_t>(0, 0) == 99);
    }
    CHECK(alias.u->refcount == 1);
  }

  // 8) 外部裸指针 Mat 没有 OpenCV owner,必须拒绝隐式 adopt
  {
    uint8_t bytes[4] = {1, 2, 3, 4};
    cv::Mat borrowed(2, 2, CV_8UC1, bytes);
    bool rejected = false;
    try {
      (void)lmflow::AdoptMat(std::move(borrowed));
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    CHECK(rejected);
  }

  // 9) 行填充是合法布局:2-D 与 HWC 视图都必须保留行步长
  {
    uint8_t storage[128]{};
    LMFlowBuffer buffer{};
    buffer.data = storage;
    buffer.ndim = 2;
    buffer.dtype = LMFLOW_DTYPE_U8;
    buffer.shape[0] = 2;
    buffer.shape[1] = 4;
    buffer.strides[0] = 12;
    buffer.strides[1] = 1;
    lmflow::Packet packet = AdoptExternalBuffer(buffer);
    cv::Mat view = lmflow::CvView(packet);
    CHECK(view.rows == 2 && view.cols == 4 && view.step[0] == 12);
    view.at<uint8_t>(1, 3) = 31;
    cv::Mat mutable_view;
    CHECK(lmflow::CvMutable(packet, &mutable_view) == LMFLOW_OK);
    CHECK(mutable_view.step[0] == 12);
    mutable_view.at<uint8_t>(0, 2) = 47;
    CHECK(view.at<uint8_t>(0, 2) == 47);

    buffer.ndim = 3;
    buffer.shape[0] = 2;
    buffer.shape[1] = 3;
    buffer.shape[2] = 3;
    buffer.strides[0] = 16;
    buffer.strides[1] = 3;
    buffer.strides[2] = 1;
    lmflow::Packet color = AdoptExternalBuffer(buffer);
    const cv::Mat color_view = lmflow::CvView(color);
    CHECK(color_view.rows == 2 && color_view.cols == 3 && color_view.channels() == 3);
    CHECK(color_view.step[0] == 16);
    cv::Mat mutable_color;
    CHECK(lmflow::CvMutable(color, &mutable_color) == LMFLOW_OK);
    CHECK(mutable_color.step[0] == 16);
  }

  // 10) 2-D 转置布局有非像素步长,必须拒绝
  {
    uint8_t storage[32]{};
    LMFlowBuffer buffer{};
    buffer.data = storage;
    buffer.ndim = 2;
    buffer.dtype = LMFLOW_DTYPE_U8;
    buffer.shape[0] = 2;
    buffer.shape[1] = 3;
    buffer.strides[0] = 3;
    buffer.strides[1] = 2;
    CHECK(RejectsPacketWithBothViews(buffer, "requires stride[1]"));
  }

  // 11) 负行步长不能转换为 size_t,必须拒绝
  {
    uint8_t storage[32]{};
    LMFlowBuffer buffer{};
    buffer.data = storage + 4;
    buffer.ndim = 2;
    buffer.dtype = LMFLOW_DTYPE_U8;
    buffer.shape[0] = 2;
    buffer.shape[1] = 4;
    buffer.strides[0] = -4;
    buffer.strides[1] = 1;
    CHECK(RejectsPacketWithBothViews(buffer, "non-negative stride[0]"));
  }

  // 12) 非空视图的零行步长会重叠行,必须拒绝
  {
    uint8_t storage[32]{};
    LMFlowBuffer buffer{};
    buffer.data = storage;
    buffer.ndim = 2;
    buffer.dtype = LMFLOW_DTYPE_U8;
    buffer.shape[0] = 2;
    buffer.shape[1] = 4;
    buffer.strides[0] = 0;
    buffer.strides[1] = 1;
    CHECK(RejectsPacketWithBothViews(buffer, "positive stride[0]"));
  }

  // 13) 行步长小于打包行字节数会导致行重叠,必须拒绝
  {
    uint8_t storage[32]{};
    LMFlowBuffer buffer{};
    buffer.data = storage;
    buffer.ndim = 2;
    buffer.dtype = LMFLOW_DTYPE_U8;
    buffer.shape[0] = 2;
    buffer.shape[1] = 4;
    buffer.strides[0] = 3;
    buffer.strides[1] = 1;
    CHECK(RejectsPacketWithBothViews(buffer, "smaller than packed row bytes"));
  }

  // 14) HWC 列之间有填充时,内层步长不再等于像素大小
  {
    uint8_t storage[64]{};
    LMFlowBuffer buffer{};
    buffer.data = storage;
    buffer.ndim = 3;
    buffer.dtype = LMFLOW_DTYPE_U8;
    buffer.shape[0] = 2;
    buffer.shape[1] = 3;
    buffer.shape[2] = 3;
    buffer.strides[0] = 16;
    buffer.strides[1] = 4;
    buffer.strides[2] = 1;
    CHECK(RejectsPacketWithBothViews(buffer, "requires stride[1]"));
  }

  // 15) planar/channel-strided HWC 不是 cv::Mat 的交错布局
  {
    uint8_t storage[64]{};
    LMFlowBuffer buffer{};
    buffer.data = storage;
    buffer.ndim = 3;
    buffer.dtype = LMFLOW_DTYPE_U8;
    buffer.shape[0] = 2;
    buffer.shape[1] = 3;
    buffer.shape[2] = 3;
    buffer.strides[0] = 9;
    buffer.strides[1] = 3;
    buffer.strides[2] = 3;
    CHECK(RejectsPacketWithBothViews(buffer, "requires stride[2]"));
  }

  // 16) OpenCV 无法表示的维度与通道数必须在构造 Mat 前拒绝
  {
    uint8_t storage[64]{};
    LMFlowBuffer buffer{};
    buffer.data = storage;
    buffer.ndim = 3;
    buffer.dtype = LMFLOW_DTYPE_U8;
    buffer.shape[0] = 2;
    buffer.shape[1] = 1;
    buffer.shape[2] = 1;
    buffer.strides[0] = 1;
    buffer.strides[1] = 1;
    buffer.strides[2] = 1;
    buffer.shape[0] = static_cast<int64_t>(std::numeric_limits<int>::max()) + 1;
    CHECK(RejectsPacketWithBothViews(buffer, "shape[0] must fit"));

    buffer.shape[0] = 2;
    buffer.shape[2] = static_cast<int64_t>(CV_CN_MAX) + 1;
    buffer.strides[0] = buffer.shape[2];
    buffer.strides[1] = buffer.shape[2];
    CHECK(RejectsPacketWithBothViews(buffer, "channel count must be in"));
  }

  // 17) 合法空视图允许零行步长和空数据指针
  {
    LMFlowBuffer buffer{};
    buffer.ndim = 2;
    buffer.dtype = LMFLOW_DTYPE_U8;
    buffer.shape[1] = 4;
    buffer.strides[1] = 1;
    const cv::Mat empty = lmflow::CvWrap(buffer);
    CHECK(empty.empty() && empty.rows == 0 && empty.cols == 4);
  }

  std::printf("all lmflow OpenCV adapter tests passed\n");
  return EXIT_SUCCESS;
}

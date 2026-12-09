#include "lmflow/mat.hpp"

#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {

void require(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}

template <typename F> void require_invalid(F &&fn, const char *message) {
  bool caught = false;
  try {
    fn();
  } catch (const std::runtime_error &) {
    caught = true;
  }
  require(caught, message);
}

} // namespace

int main() {
  try {
    lmflow_mat_free(nullptr);
    require(lmflow_mat_clone(nullptr) == nullptr,
            "null clone must fail safely");
    LMFlowPacket null_packet = lmflow_mat_to_packet(nullptr);
    require(null_packet.payload == nullptr && null_packet.owner == nullptr,
            "null mat conversion must return an empty packet");

    const int64_t bad_ndim[] = {2, 2, 2, 2};
    require(lmflow_mat_new(4, bad_ndim, LMFLOW_DTYPE_U8) == nullptr,
            "Mat must reject non-2D/HWC shapes");
    require(lmflow_mat_new(2, nullptr, LMFLOW_DTYPE_U8) == nullptr,
            "Mat must reject a null shape");
    const int64_t bad_dtype[] = {2, 2};
    require(lmflow_mat_new(2, bad_dtype, 99) == nullptr,
            "Mat must reject an unknown dtype");
    const int64_t overflow[] = {std::numeric_limits<int64_t>::max(), 2};
    require(lmflow_mat_new(2, overflow, LMFLOW_DTYPE_F64) == nullptr,
            "Mat must reject overflowing layouts");

    const int64_t shape[] = {2, 3, 2};
    auto mat = lmflow::Mat::New(3, shape, LMFLOW_DTYPE_U8);
    require(mat.View().readonly(), "Mat::View must be read-only");
    require(mat.View().rows() == 2 && mat.View().cols() == 3 &&
                mat.View().channels() == 2,
            "Mat view dimensions are wrong");
    require(mat.View().is_contiguous(), "new Mat must be contiguous");

    {
      auto writable = mat.MutableView();
      require(!writable.readonly(), "mutable Mat view must be writable");
      auto *bytes = static_cast<unsigned char *>(writable.data());
      for (int i = 0; i < 12; ++i)
        bytes[i] = static_cast<unsigned char>(i + 1);
    }

    auto clone = mat.Clone();
    {
      auto writable = mat.MutableView();
      std::memset(writable.data(), 9, 12);
    }
    const auto *clone_bytes =
        static_cast<const unsigned char *>(clone.View().data());
    for (int i = 0; i < 12; ++i) {
      require(clone_bytes[i] == static_cast<unsigned char>(i + 1),
              "Mat clone must isolate later copy-on-write mutations");
    }

    auto packet = std::move(mat).ToPacket();
    require(packet.type_id() == LMFLOW_TYPE_BUFFER,
            "Mat conversion must preserve the BUFFER type id");
    packet.At(42);
    require(packet.SetMetadata("frame", int64_t{7}) == LMFLOW_OK,
            "packet metadata setup failed");

    auto roundtrip = lmflow::Mat::FromPacket(std::move(packet));
    auto restored = std::move(roundtrip).ToPacket();
    require(restored.Timestamp() == 42, "Mat roundtrip lost packet timestamp");
    int64_t frame = 0;
    require(restored.Metadata("frame", &frame) && frame == 7,
            "Mat roundtrip lost packet metadata");
    LMFlowBuffer restored_buffer{};
    require(restored.AsBuffer(&restored_buffer),
            "Mat packet lost its buffer view");
    require(restored_buffer.ndim == 3 && restored_buffer.shape[0] == 2 &&
                restored_buffer.shape[1] == 3 && restored_buffer.shape[2] == 2,
            "Mat roundtrip changed its shape");
    const auto *restored_bytes =
        static_cast<const unsigned char *>(restored_buffer.data);
    for (int i = 0; i < 12; ++i) {
      require(restored_bytes[i] == 9,
              "Mat packet roundtrip changed its contents");
    }

    require_invalid(
        [] {
          auto scalar = lmflow::Packet::FromI64(1);
          auto invalid = lmflow::Mat::FromPacket(std::move(scalar));
          (void)invalid;
        },
        "Mat must reject non-BUFFER packets");

    LMFlowPacket rejected = lmflow_packet_from_i64(1, 0);
    void *rejected_owner = rejected.owner;
    require(rejected_owner != nullptr, "scalar packet must be engine-owned");
    require(lmflow_mat_from_packet(&rejected) == nullptr,
            "raw Mat conversion must reject non-BUFFER packets");
    require(rejected.owner == rejected_owner &&
                rejected.type_id == LMFLOW_TYPE_I64,
            "failed Mat conversion must preserve caller packet ownership");
    lmflow_packet_drop(&rejected);

    LMFlowMat *raw = lmflow_mat_new(3, shape, LMFLOW_DTYPE_U8);
    require(raw != nullptr, "raw Mat construction failed");
    LMFlowBuffer raw_view{};
    require(lmflow_mat_as_buffer(raw, &raw_view) == LMFLOW_OK,
            "raw Mat read view failed");
    require((raw_view.flags & LMFLOW_BUF_FLAG_READONLY) != 0,
            "raw Mat read view must be marked read-only");
    require(lmflow_mat_make_mutable_buffer(raw, &raw_view) == LMFLOW_OK,
            "raw Mat mutable view failed");
    require((raw_view.flags & LMFLOW_BUF_FLAG_READONLY) == 0,
            "raw Mat mutable view must not be marked read-only");
    require(lmflow_mat_as_buffer(raw, nullptr) == LMFLOW_ERR_INVALID_ARG,
            "null view output must be rejected");
    require(lmflow_mat_make_mutable_buffer(nullptr, &raw_view) ==
                LMFLOW_ERR_INVALID_ARG,
            "null mutable Mat must be rejected");
    lmflow_mat_free(raw);

    std::cout << "mat_test passed\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << "mat_test failed: " << error.what() << '\n';
    return 1;
  }
}

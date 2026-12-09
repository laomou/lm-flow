#ifndef LMFLOW_CPP_KERNELS_OPENCV_IMAGE_IO_COMMON_HPP_
#define LMFLOW_CPP_KERNELS_OPENCV_IMAGE_IO_COMMON_HPP_

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include <opencv2/imgcodecs.hpp>

#include "lmflow/flow.hpp"

namespace lmflow {
namespace image_io {

inline std::string RequiredString(Context& cc, const char* key) {
  const char* value = cc.OptionStr(key, nullptr);
  if (value == nullptr || *value == '\0') {
    throw std::invalid_argument(std::string("required parameter options.") + key +
                                " is missing or empty");
  }
  return value;
}

inline int ReadFlags(Context& cc) {
  const int64_t flags = cc.OptionI64("flags", cv::IMREAD_COLOR);
  if (flags < std::numeric_limits<int>::min() || flags > std::numeric_limits<int>::max()) {
    throw std::invalid_argument("options.flags is outside the OpenCV int range");
  }
  return static_cast<int>(flags);
}

inline std::vector<int> ReadParams(Context& cc) {
  const size_t count = cc.OptionCount("params");
  std::vector<int64_t> values(count);
  if (count != 0 && cc.OptionArray("params", values.data(), count) != count) {
    throw std::invalid_argument("options.params must be an integer array");
  }
  std::vector<int> params;
  params.reserve(count);
  for (int64_t value : values) {
    if (value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max()) {
      throw std::invalid_argument("options.params contains a value outside the OpenCV int range");
    }
    params.push_back(static_cast<int>(value));
  }
  return params;
}

inline void CopyMetadata(const Packet& source, Packet& destination) {
  for (const std::string& key : source.MetadataKeys()) {
    int64_t i64 = 0;
    double f64 = 0.0;
    bool boolean = false;
    const char* text = nullptr;
    LMFlowStatus status = LMFLOW_ERR_STATE;
    if (source.Metadata(key.c_str(), &i64)) {
      status = destination.SetMetadata(key.c_str(), i64);
    } else if (source.Metadata(key.c_str(), &f64)) {
      status = destination.SetMetadata(key.c_str(), f64);
    } else if (source.Metadata(key.c_str(), &boolean)) {
      status = destination.SetMetadata(key.c_str(), boolean);
    } else if (source.Metadata(key.c_str(), &text)) {
      // The C ABI returns a thread-local pointer; copy before the next metadata lookup.
      const std::string value = text == nullptr ? "" : text;
      status = destination.SetMetadata(key.c_str(), value.c_str());
    } else {
      throw std::runtime_error("unsupported metadata type for key '" + key + "'");
    }
    if (status != LMFLOW_OK) {
      throw std::runtime_error("failed to copy metadata key '" + key + "'");
    }
  }
}

}  // namespace image_io
}  // namespace lmflow

#endif  // LMFLOW_CPP_KERNELS_OPENCV_IMAGE_IO_COMMON_HPP_

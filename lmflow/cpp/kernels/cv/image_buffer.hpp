#ifndef LMFLOW_CPP_KERNELS_IMAGE_BUFFER_HPP_
#define LMFLOW_CPP_KERNELS_IMAGE_BUFFER_HPP_

#include <cstdint>
#include <string>
#include <vector>

#include "lmflow/flow.h"
#include "../kernel_api.hpp"

namespace lmflow {
namespace detail {

struct ImageShape {
  int width = 0;
  int height = 0;
  int channels = 0;
};

bool ValidateImageBuffer(const LMFlowBuffer &buffer, ImageShape *shape,
                         std::string *error);
bool PackImageBuffer(const LMFlowBuffer &buffer, const ImageShape &shape,
                     std::vector<uint8_t> *pixels, std::string *error);
bool ReadImageBuffer(const LMFlowBuffer &buffer, ImageShape *shape,
                     std::vector<uint8_t> *pixels, std::string *error);
lmflow::Packet NewImagePacket(const ImageShape &shape, LMFlowBuffer *buffer);

} // namespace detail
} // namespace lmflow

#endif // LMFLOW_CPP_KERNELS_IMAGE_BUFFER_HPP_

#ifndef LMFLOW_CPP_KERNELS_CV_IMAGE_SEQUENCE_HPP_
#define LMFLOW_CPP_KERNELS_CV_IMAGE_SEQUENCE_HPP_

#include <cstddef>
#include <cstdint>
#include <string>

namespace lmflow {
namespace detail {

struct SequencePattern {
  std::string prefix;
  std::string suffix;
  size_t width = 0;
  bool zero_pad = false;
};

inline bool ParseSequencePattern(const std::string &pattern,
                                 SequencePattern *parsed,
                                 std::string *error) {
  if (!parsed) return false;
  parsed->prefix.clear();
  parsed->suffix.clear();
  parsed->width = 0;
  parsed->zero_pad = false;

  std::string literal;
  bool found = false;
  size_t i = 0;
  while (i < pattern.size()) {
    const char c = pattern[i];
    if (c != '%') {
      literal.push_back(c);
      ++i;
      continue;
    }
    if (i + 1 < pattern.size() && pattern[i + 1] == '%') {
      literal.push_back('%');
      i += 2;
      continue;
    }
    if (found) {
      if (error) *error = "pattern must contain exactly one integer placeholder";
      return false;
    }

    size_t cursor = i + 1;
    bool zero_pad = false;
    if (cursor < pattern.size() && pattern[cursor] == '0') {
      zero_pad = true;
      ++cursor;
    }
    const size_t width_start = cursor;
    size_t width = 0;
    while (cursor < pattern.size() && pattern[cursor] >= '0' &&
           pattern[cursor] <= '9') {
      const size_t digit = static_cast<size_t>(pattern[cursor] - '0');
      if (width > 4096) {
        if (error) *error = "pattern integer width is too large";
        return false;
      }
      width = width * 10 + digit;
      ++cursor;
    }
    if (cursor == width_start || cursor >= pattern.size() ||
        pattern[cursor] != 'd') {
      if (error)
        *error = "pattern placeholder must be an integer conversion such as %d or %06d";
      return false;
    }
    if (width > 4096) {
      if (error) *error = "pattern integer width is too large";
      return false;
    }

    parsed->prefix = literal;
    literal.clear();
    parsed->width = width;
    parsed->zero_pad = zero_pad;
    found = true;
    i = cursor + 1;
  }

  if (!found) {
    if (error) *error = "pattern must contain exactly one integer placeholder";
    return false;
  }
  parsed->suffix = literal;
  return true;
}

inline std::string FormatSequencePath(const SequencePattern &pattern,
                                      int64_t index) {
  std::string digits;
  if (index < 0) {
    digits.push_back('-');
    uint64_t magnitude = static_cast<uint64_t>(-(index + 1)) + 1;
    const std::string value = std::to_string(magnitude);
    digits += value;
  } else {
    digits = std::to_string(index);
  }
  if (pattern.width > digits.size()) {
    const size_t padding = pattern.width - digits.size();
    const char fill = pattern.zero_pad ? '0' : ' ';
    if (pattern.zero_pad && !digits.empty() && digits[0] == '-')
      digits.insert(1, padding, fill);
    else
      digits.insert(0, padding, fill);
  }
  return pattern.prefix + digits + pattern.suffix;
}

} // namespace detail
} // namespace lmflow

#endif // LMFLOW_CPP_KERNELS_CV_IMAGE_SEQUENCE_HPP_

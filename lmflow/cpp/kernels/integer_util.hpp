// integer_util.hpp —— I64 算术的可移植溢出检查(**非公开 ABI**,只给 cpp/kernels
// 用)。
//
// 不用编译器内建:MSVC / clang / gcc 在不同优化级别下行为一致,也不会触发
// "signed integer overflow" UB。溢出时返回 false,由 kernel 把错误文本送回引擎。
#ifndef LMFLOW_CPP_KERNELS_INTEGER_UTIL_HPP_
#define LMFLOW_CPP_KERNELS_INTEGER_UTIL_HPP_

#include <cstdint>
#include <limits>

namespace lmflow_numeric {

inline bool checked_add_i64(int64_t a, int64_t b, int64_t& out) noexcept {
  constexpr int64_t lo = std::numeric_limits<int64_t>::min();
  constexpr int64_t hi = std::numeric_limits<int64_t>::max();
  if ((b > 0 && a > hi - b) || (b < 0 && a < lo - b)) return false;
  out = a + b;
  return true;
}

inline bool checked_mul_i64(int64_t a, int64_t b, int64_t& out) noexcept {
  constexpr int64_t lo = std::numeric_limits<int64_t>::min();
  constexpr int64_t hi = std::numeric_limits<int64_t>::max();
  if (a > 0) {
    if ((b > 0 && a > hi / b) || (b < 0 && b < lo / a)) return false;
  } else if (a < 0) {
    if ((b > 0 && a < lo / b) || (b < 0 && a < hi / b)) return false;
  }
  out = a * b;
  return true;
}

}  // namespace lmflow_numeric

#endif  // LMFLOW_CPP_KERNELS_INTEGER_UTIL_HPP_

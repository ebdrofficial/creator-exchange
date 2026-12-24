// CRC-32C checksum. Uses the CPU's crc32 instruction when the build targets a CPU
// that has one, and a lookup table otherwise. Both give the same answer.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#ifdef __SSE4_2__
#include <nmmintrin.h>
#endif

namespace cx {

inline constexpr auto kCrcTable = [] {
  std::array<std::uint32_t, 256> table{};
  for (std::uint32_t i = 0; i < 256; ++i) {
    std::uint32_t c = i;
    for (int bit = 0; bit < 8; ++bit) c = (c & 1) != 0 ? 0x82F63B78u ^ (c >> 1) : c >> 1;
    table[i] = c;
  }
  return table;
}();

inline std::uint32_t crc32c_table(const void* data, std::size_t n) {
  const auto* p = static_cast<const unsigned char*>(data);
  std::uint32_t crc = ~0u;
  for (; n > 0; --n, ++p) crc = kCrcTable[(crc ^ *p) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

inline std::uint32_t crc32c(const void* data, std::size_t n) {
#ifdef __SSE4_2__
  const auto* p = static_cast<const unsigned char*>(data);
  std::uint64_t crc = ~0u;
  for (; n >= 8; n -= 8, p += 8) {
    std::uint64_t word = 0;
    std::memcpy(&word, p, 8);
    crc = _mm_crc32_u64(crc, word);
  }
  auto tail = static_cast<std::uint32_t>(crc);
  for (; n > 0; --n, ++p) tail = _mm_crc32_u8(tail, *p);
  return ~tail;
#else
  return crc32c_table(data, n);
#endif
}

}  // namespace cx

#pragma once

#include <stdint.h>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

/// Helpers that convert a memory access into cache lines and byte masks.
/// A byte mask has one bit for each byte of a 64-byte line: bit N is byte N of the line.
namespace CacheSim
{
  constexpr uint32_t kLineSize        = 64;
  constexpr uint32_t kLineShift       = 6;
  constexpr uint64_t kLineOffsetMask  = kLineSize - 1;

  inline uint64_t LineAddress(uint64_t addr)
  {
    return addr & ~kLineOffsetMask;
  }

  /// Mask of the bytes [begin, end) of one line. Requires begin < end <= 64.
  inline uint64_t ByteRangeMask(uint32_t begin, uint32_t end)
  {
    const uint32_t count = end - begin;
    const uint64_t bits = count >= 64 ? ~0ull : ((1ull << count) - 1);
    return bits << begin;
  }

  inline uint32_t PopCount64(uint64_t v)
  {
#if defined(_MSC_VER)
    return uint32_t(__popcnt64(v));
#else
    return uint32_t(__builtin_popcountll(v));
#endif
  }

  /// Index of the lowest set bit. Requires v != 0.
  inline uint32_t CountTrailingZeros64(uint64_t v)
  {
#if defined(_MSC_VER)
    unsigned long index;
    _BitScanForward64(&index, v);
    return uint32_t(index);
#else
    return uint32_t(__builtin_ctzll(v));
#endif
  }

  /// Calls fn(line_address, byte_mask) one time for each line that [addr, addr + size) touches.
  template <typename Fn>
  inline void ForEachLine(uint64_t addr, uint64_t size, Fn&& fn)
  {
    if (size == 0)
      return;

    const uint64_t end = addr + size;
    const uint64_t last_line = LineAddress(end - 1);

    for (uint64_t line = LineAddress(addr);; line += kLineSize)
    {
      const uint64_t lo = addr > line ? addr - line : 0;
      const uint64_t hi = end < line + kLineSize ? end - line : kLineSize;
      fn(line, ByteRangeMask(uint32_t(lo), uint32_t(hi)));

      if (line == last_line)
        break;
    }
  }

  /// Number of lines that [addr, addr + size) touches.
  inline uint32_t LineCount(uint64_t addr, uint64_t size)
  {
    if (size == 0)
      return 0;
    return uint32_t(((addr + size - 1) >> kLineShift) - (addr >> kLineShift) + 1);
  }
}

#include "gtest/gtest.h"

#include "CacheSim/ByteMask.h"

#include <utility>
#include <vector>

using namespace CacheSim;

namespace
{
  std::vector<std::pair<uint64_t, uint64_t>> Lines(uint64_t addr, uint64_t size)
  {
    std::vector<std::pair<uint64_t, uint64_t>> result;
    ForEachLine(addr, size, [&](uint64_t line, uint64_t mask) { result.emplace_back(line, mask); });
    return result;
  }
}

TEST(ByteMask, RangeMask)
{
  EXPECT_EQ(0x1ull, ByteRangeMask(0, 1));
  EXPECT_EQ(0xF0ull, ByteRangeMask(4, 8));
  EXPECT_EQ(~0ull, ByteRangeMask(0, 64));
  EXPECT_EQ(0x8000000000000000ull, ByteRangeMask(63, 64));
}

TEST(ByteMask, AccessThatEndsOnLineBoundaryTouchesOneLine)
{
  auto lines = Lines(0x1038, 8);
  ASSERT_EQ(1u, lines.size());
  EXPECT_EQ(0x1000ull, lines[0].first);
  EXPECT_EQ(0xFF00000000000000ull, lines[0].second);
}

TEST(ByteMask, StraddleSplitsBytes)
{
  auto lines = Lines(0x103C, 8);
  ASSERT_EQ(2u, lines.size());
  EXPECT_EQ(0x1000ull, lines[0].first);
  EXPECT_EQ(0xF000000000000000ull, lines[0].second);
  EXPECT_EQ(0x1040ull, lines[1].first);
  EXPECT_EQ(0xFull, lines[1].second);
}

TEST(ByteMask, LargeAccessCoversFullLines)
{
  auto lines = Lines(0x2010, 512);
  ASSERT_EQ(9u, lines.size());
  EXPECT_EQ(0xFFFFFFFFFFFF0000ull, lines.front().second);
  EXPECT_EQ(~0ull, lines[1].second);
  EXPECT_EQ(0xFFFFull, lines.back().second);
  EXPECT_EQ(9u, LineCount(0x2010, 512));
}

TEST(ByteMask, PopCount)
{
  EXPECT_EQ(0u, PopCount64(0));
  EXPECT_EQ(64u, PopCount64(~0ull));
  EXPECT_EQ(4u, PopCount64(0xF0));
}

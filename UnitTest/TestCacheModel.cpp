#include "gtest/gtest.h"

#include "CacheSim/CacheModel.h"
#include "CacheSim/ByteMask.h"

#include <map>
#include <vector>

using namespace CacheSim;

namespace
{
  struct RecordingSink : public ResidencySink
  {
    std::vector<ResidencyEnd> m_Ends;

    void OnResidencyEnd(const ResidencyEnd& e) override
    {
      m_Ends.push_back(e);
    }

    std::vector<ResidencyEnd> Level(uint8_t level) const
    {
      std::vector<ResidencyEnd> result;
      for (const ResidencyEnd& e : m_Ends)
      {
        if (e.m_Level == level && !(e.m_Flags & kResidencyCode))
          result.push_back(e);
      }
      return result;
    }

    const ResidencyEnd* Find(uint8_t level, uint64_t line) const
    {
      for (const ResidencyEnd& e : m_Ends)
      {
        if (e.m_Level == level && e.m_LineAddress == line)
          return &e;
      }
      return nullptr;
    }
  };

  struct CacheModelFixture : public ::testing::Test
  {
    CacheModel m_Cache;
    RecordingSink m_Sink;

    void Init(CachePreset preset)
    {
      m_Cache.Init(preset, &m_Sink);
      m_Sink.m_Ends.clear();
    }
  };

  constexpr uint64_t kBase = 0x10000000;
}

TEST_F(CacheModelFixture, FourBytesInEachLine)
{
  Init(CachePreset::kJaguar);
  AccessContext ctx;
  ctx.m_FillTag = 42;
  for (int i = 0; i < 100; ++i)
    m_Cache.Access(0, kBase + i * 64 + 8, 4, kRead, ctx);
  m_Cache.FlushAll();

  const auto memory = m_Sink.Level(kFillMemory);
  ASSERT_EQ(100u, memory.size());
  for (const ResidencyEnd& e : memory)
  {
    EXPECT_EQ(4u, PopCount64(e.m_UsedMask));
    EXPECT_EQ(0xF00ull, e.m_UsedMask);
    EXPECT_EQ(42u, e.m_FillTag);
    EXPECT_TRUE(e.m_Flags & kResidencyFlushed);
  }
  EXPECT_EQ(100u, m_Sink.Level(kFillL1).size());
}

TEST_F(CacheModelFixture, SequentialReadsUseTheWholeLine)
{
  Init(CachePreset::kJaguar);
  for (int i = 0; i < 16; ++i)
    m_Cache.Access(0, kBase + i * 4, 4, kRead);
  m_Cache.FlushAll();

  const auto memory = m_Sink.Level(kFillMemory);
  ASSERT_EQ(1u, memory.size());
  EXPECT_EQ(~0ull, memory[0].m_UsedMask);
}

TEST_F(CacheModelFixture, StraddleSplitsTheBytes)
{
  Init(CachePreset::kJaguar);
  m_Cache.Access(0, kBase + 60, 8, kRead);
  m_Cache.FlushAll();

  const ResidencyEnd* first = m_Sink.Find(kFillMemory, kBase);
  const ResidencyEnd* second = m_Sink.Find(kFillMemory, kBase + 64);
  ASSERT_TRUE(first && second);
  EXPECT_EQ(0xF000000000000000ull, first->m_UsedMask);
  EXPECT_EQ(0xFull, second->m_UsedMask);
}

TEST_F(CacheModelFixture, L1EvictionEndsTheL1Residency)
{
  Init(CachePreset::kJaguar);
  // Jaguar L1D: 64 sets of 8 ways, so a 4 KB stride hits one set.
  for (int i = 0; i < 9; ++i)
    m_Cache.Access(0, kBase + i * 4096, 8, kRead);

  const auto l1 = m_Sink.Level(kFillL1);
  ASSERT_EQ(1u, l1.size());
  EXPECT_EQ(kBase, l1[0].m_LineAddress);
  EXPECT_TRUE(l1[0].m_Flags & kResidencyEvicted);
  EXPECT_EQ(0xFFull, l1[0].m_UsedMask);
  EXPECT_TRUE(m_Sink.Level(kFillMemory).empty());   // Still in the L2.
}

TEST_F(CacheModelFixture, WriteOfOtherModuleInvalidates)
{
  Init(CachePreset::kJaguar);
  m_Cache.Access(0, kBase, 4, kRead);
  m_Cache.Access(4, kBase + 32, 4, kWrite);   // Core 4 is in the other module.

  const ResidencyEnd* memory = m_Sink.Find(kFillMemory, kBase);
  ASSERT_TRUE(memory != nullptr);
  EXPECT_TRUE(memory->m_Flags & kResidencyInvalidated);
  EXPECT_EQ(0xFull, memory->m_UsedMask);

  m_Cache.FlushAll();
  int memory_count = 0;
  for (const ResidencyEnd& e : m_Sink.Level(kFillMemory))
  {
    if (e.m_LineAddress == kBase && (e.m_Flags & kResidencyFlushed))
    {
      ++memory_count;
      EXPECT_EQ(0xFull << 32, e.m_UsedMask);
      EXPECT_EQ(0xFull << 32, e.m_WrittenMask);
    }
  }
  EXPECT_EQ(1, memory_count);
}

TEST_F(CacheModelFixture, UnusedPrefetch)
{
  Init(CachePreset::kJaguar);
  EXPECT_EQ(kHitMemory, m_Cache.Prefetch(0, kBase + 5));
  EXPECT_EQ(kHitL1, m_Cache.Prefetch(0, kBase + 9));
  m_Cache.FlushAll();

  const ResidencyEnd* memory = m_Sink.Find(kFillMemory, kBase);
  ASSERT_TRUE(memory != nullptr);
  EXPECT_EQ(0u, memory->m_UsedMask);
  EXPECT_TRUE(memory->m_Flags & kResidencyPrefetch);
}

TEST_F(CacheModelFixture, StackFlagIsKept)
{
  Init(CachePreset::kJaguar);
  AccessContext ctx;
  ctx.m_Flags = kResidencyStack;
  m_Cache.Access(0, kBase, 8, kWrite, ctx);
  m_Cache.FlushAll();

  const ResidencyEnd* memory = m_Sink.Find(kFillMemory, kBase);
  ASSERT_TRUE(memory != nullptr);
  EXPECT_TRUE(memory->m_Flags & kResidencyStack);
}

TEST_F(CacheModelFixture, CodeFillsAreFlagged)
{
  Init(CachePreset::kJaguar);
  m_Cache.Access(0, kBase, 4, kCodeRead);
  m_Cache.FlushAll();

  ASSERT_EQ(1u, m_Sink.m_Ends.size());
  EXPECT_TRUE(m_Sink.m_Ends[0].m_Flags & kResidencyCode);
  EXPECT_EQ(kFillMemory, m_Sink.m_Ends[0].m_Level);
}

TEST_F(CacheModelFixture, Zen2LevelsOfOneCore)
{
  Init(CachePreset::kZen2);
  HitLevel level;
  m_Cache.Access(0, kBase, 4, kRead, AccessContext(), &level);
  EXPECT_EQ(kHitMemory, level);
  m_Cache.Access(0, kBase, 4, kRead, AccessContext(), &level);
  EXPECT_EQ(kHitL1, level);

  // Zen 2 L2: 1024 sets of 8 ways, so a 64 KB stride hits one set. Nine lines push kBase to the L3.
  for (int i = 1; i <= 8; ++i)
    m_Cache.Access(0, kBase + i * 65536, 4, kRead);
  EXPECT_TRUE(m_Sink.Find(kFillMemory, kBase) == nullptr);   // The residency continues in the L3.

  EXPECT_EQ(kL2Hit, m_Cache.Access(0, kBase + 16, 4, kRead, AccessContext(), &level));
  EXPECT_EQ(kHitL3, level);
  m_Cache.FlushAll();

  int count = 0;
  for (const ResidencyEnd& e : m_Sink.Level(kFillMemory))
  {
    if (e.m_LineAddress == kBase)
    {
      ++count;
      EXPECT_EQ(0xF000Full, e.m_UsedMask);
    }
  }
  EXPECT_EQ(1, count);
}

TEST_F(CacheModelFixture, Zen2ClusterSharesOneMemoryFill)
{
  Init(CachePreset::kZen2);
  HitLevel level;
  m_Cache.Access(0, kBase, 4, kRead, AccessContext(), &level);
  EXPECT_EQ(kHitMemory, level);
  m_Cache.Access(1, kBase + 8, 4, kRead, AccessContext(), &level);
  EXPECT_EQ(kHitL3, level);
  m_Cache.FlushAll();

  const auto memory = m_Sink.Level(kFillMemory);
  ASSERT_EQ(1u, memory.size());
  EXPECT_EQ(0xF0Full, memory[0].m_UsedMask);
}

TEST_F(CacheModelFixture, Zen2OtherClusterIsAMemoryFill)
{
  Init(CachePreset::kZen2);
  HitLevel level;
  m_Cache.Access(0, kBase, 4, kRead, AccessContext(), &level);
  m_Cache.Access(4, kBase, 4, kRead, AccessContext(), &level);
  EXPECT_EQ(kHitMemory, level);
  m_Cache.FlushAll();
  EXPECT_EQ(2u, m_Sink.Level(kFillMemory).size());
}

TEST_F(CacheModelFixture, Zen2WriteInClusterKeepsTheResidency)
{
  Init(CachePreset::kZen2);
  m_Cache.Access(0, kBase, 4, kRead);
  m_Cache.Access(1, kBase + 4, 4, kRead);
  m_Cache.Access(1, kBase + 8, 4, kWrite);

  // Core 0 lost its copies, but the memory residency continues with core 1.
  const ResidencyEnd* l1 = m_Sink.Find(kFillL1, kBase);
  ASSERT_TRUE(l1 != nullptr);
  EXPECT_TRUE(l1->m_Flags & kResidencyInvalidated);
  EXPECT_TRUE(m_Sink.Find(kFillMemory, kBase) == nullptr);

  m_Cache.FlushAll();
  const ResidencyEnd* memory = m_Sink.Find(kFillMemory, kBase);
  ASSERT_TRUE(memory != nullptr);
  EXPECT_EQ(0xFFFull, memory->m_UsedMask);
  EXPECT_EQ(0xF00ull, memory->m_WrittenMask);
}

TEST_F(CacheModelFixture, Zen2LegacyResults)
{
  Init(CachePreset::kZen2);
  EXPECT_EQ(kL2DMiss, m_Cache.Access(0, kBase, 8, kRead));
  EXPECT_EQ(kD1Hit, m_Cache.Access(0, kBase, 8, kRead));
  EXPECT_EQ(kL2IMiss, m_Cache.Access(0, kBase + 4096, 8, kCodeRead));
  EXPECT_EQ(kI1Hit, m_Cache.Access(0, kBase + 4096, 8, kCodeRead));
}

TEST(CachePresets, Names)
{
  CachePreset preset;
  EXPECT_TRUE(FindCachePreset("zen2", &preset));
  EXPECT_EQ(CachePreset::kZen2, preset);
  EXPECT_TRUE(FindCachePreset("JAGUAR", &preset));
  EXPECT_EQ(CachePreset::kJaguar, preset);
  EXPECT_FALSE(FindCachePreset("zen", &preset));
  EXPECT_STREQ("zen2", GetCachePresetName(CachePreset::kZen2));
}

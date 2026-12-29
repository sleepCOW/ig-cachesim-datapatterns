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

namespace
{
  /// Runs one test for each row of kCacheProfiles.
  struct CacheProfileFixture : public CacheModelFixture, public ::testing::WithParamInterface<CacheProfile>
  {
    const CacheProfile& m_Profile = GetParam();
    const CacheGeometry& m_Geometry = m_Profile.m_Geometry;

    void SetUp() override
    {
      Init(m_Profile.m_Preset);
    }

    uint32_t LastLevelLines() const
    {
      return (m_Geometry.m_L2.m_SizeBytes + m_Geometry.m_L3.m_SizeBytes) / kLineSize;
    }

    HitLevel Read(int core, uint64_t address)
    {
      HitLevel level;
      m_Cache.Access(core, address, 4, kRead, AccessContext(), &level);
      return level;
    }
  };
}

INSTANTIATE_TEST_CASE_P(AllProfiles, CacheProfileFixture, ::testing::ValuesIn(kCacheProfiles));

TEST_P(CacheProfileFixture, L1KeepsItsSizeAndNoMore)
{
  const uint32_t lines = m_Geometry.m_L1D.m_SizeBytes / kLineSize;
  for (uint32_t i = 0; i < lines; ++i)
    EXPECT_EQ(kHitMemory, Read(0, kBase + i * kLineSize));
  for (uint32_t i = 0; i < lines; ++i)
    ASSERT_EQ(kHitL1, Read(0, kBase + i * kLineSize)) << "line " << i;

  EXPECT_TRUE(m_Sink.Level(kFillL1).empty());
  Read(0, kBase + lines * kLineSize);
  EXPECT_EQ(1u, m_Sink.Level(kFillL1).size());
}

TEST_P(CacheProfileFixture, LastLevelKeepsItsSize)
{
  // Contiguous lines fill each set equally, also when the set count is not a power of two. The L3 is a
  // victim cache, so three quarters of the L2 and the L3 together must stay without a second memory fill.
  const uint32_t lines = LastLevelLines() / 4 * 3;
  for (uint32_t i = 0; i < lines; ++i)
    Read(0, kBase + uint64_t(i) * kLineSize);
  uint32_t misses = 0;
  for (uint32_t i = 0; i < lines; ++i)
    misses += Read(0, kBase + uint64_t(i) * kLineSize) == kHitMemory;
  EXPECT_EQ(0u, misses);

  // Two times the size in a cycle leaves no line for the second pass.
  Init(m_Profile.m_Preset);
  const uint32_t many = LastLevelLines() * 2;
  for (int pass = 0; pass < 2; ++pass)
  {
    misses = 0;
    for (uint32_t i = 0; i < many; ++i)
      misses += Read(0, kBase + uint64_t(i) * kLineSize) == kHitMemory;
    EXPECT_EQ(many, misses);
  }
}

TEST_P(CacheProfileFixture, CoresOfOneClusterShareTheMemoryFill)
{
  const uint32_t per_cluster = GetCoresPerCluster(m_Profile);
  for (uint32_t core = 0; core < m_Profile.m_Cores; ++core)
  {
    const HitLevel level = Read(int(core), kBase);
    if (core % per_cluster == 0)
      EXPECT_EQ(kHitMemory, level) << "core " << core;
    else
      EXPECT_TRUE(level == kHitL2 || level == kHitL3) << "core " << core;
  }

  // A write leaves one copy, with the writer.
  m_Cache.Access(int(m_Profile.m_Cores) - 1, kBase, 4, kWrite);
  m_Cache.FlushAll();
  EXPECT_EQ(m_Profile.m_Cores, m_Sink.Level(kFillL1).size());
  size_t flushed = 0;
  for (const ResidencyEnd& e : m_Sink.Level(kFillMemory))
    flushed += (e.m_Flags & kResidencyFlushed) != 0;
  EXPECT_EQ(1u, flushed);
  EXPECT_EQ(m_Profile.m_Cores / per_cluster, m_Sink.Level(kFillMemory).size());
}

TEST_P(CacheProfileFixture, CoreNumbersWrapAround)
{
  EXPECT_EQ(kHitMemory, Read(0, kBase));
  EXPECT_EQ(kHitL1, Read(int(m_Profile.m_Cores), kBase));
}

TEST_P(CacheProfileFixture, AllCachesFull)
{
  // Each core reads its own lines, until all caches of all cores are full and replace lines.
  const uint32_t per_core = LastLevelLines() * 2 / GetCoresPerCluster(m_Profile) + m_Geometry.m_L2.m_SizeBytes / kLineSize;
  uint64_t fills = 0;
  for (uint32_t i = 0; i < per_core; ++i)
  {
    for (uint32_t core = 0; core < m_Profile.m_Cores; ++core)
      fills += Read(int(core), kBase + (uint64_t(i) * m_Profile.m_Cores + core) * kLineSize) == kHitMemory;
  }
  m_Cache.FlushAll();
  EXPECT_EQ(uint64_t(per_core) * m_Profile.m_Cores, fills);
  EXPECT_EQ(fills, m_Sink.Level(kFillMemory).size());
  EXPECT_EQ(fills, m_Sink.Level(kFillL1).size());
}

TEST(CacheProfiles, SwitchOnOneModel)
{
  CacheModel cache;
  RecordingSink sink;
  for (const CacheProfile& from : kCacheProfiles)
  {
    for (const CacheProfile& to : kCacheProfiles)
    {
      cache.Init(from.m_Preset, &sink);
      for (uint32_t core = 0; core < from.m_Cores; ++core)
        cache.Access(int(core), kBase + core * kLineSize, 4, kWrite);
      cache.Init(to.m_Preset, &sink);
      EXPECT_EQ(to.m_Preset, cache.GetPreset());
      for (uint32_t core = 0; core < to.m_Cores; ++core)
      {
        HitLevel level;
        cache.Access(int(core), kBase + core * kLineSize, 4, kRead, AccessContext(), &level);
        EXPECT_EQ(kHitMemory, level) << from.m_Name << " to " << to.m_Name;
      }
    }
  }
}

TEST(CacheProfiles, Names)
{
  for (const char* name : { "jaguar", "zen2", "ps5", "xbox_series_x", "steam_deck", "i5_12600", "ryzen5_5600" })
  {
    const CacheProfile* profile = FindCacheProfile(name);
    ASSERT_TRUE(profile != nullptr) << name;
    EXPECT_STREQ(name, profile->m_Name);
    EXPECT_STREQ(name, GetCachePresetName(profile->m_Preset));
  }
  EXPECT_EQ(CachePreset::kXboxSeriesX, FindCacheProfile("Xbox_Series_X")->m_Preset);
  EXPECT_TRUE(FindCacheProfile("zen") == nullptr);
  EXPECT_TRUE(FindCacheProfile("zen22") == nullptr);
  EXPECT_TRUE(FindCacheProfile("") == nullptr);
  EXPECT_TRUE(FindCacheProfile(nullptr) == nullptr);
  EXPECT_STREQ("unknown", GetCachePresetName(CachePreset(kCachePresetCount)));
}

TEST(CacheProfiles, ValuesInCaptureFiles)
{
  // Capture files hold these numbers.
  EXPECT_EQ(0u, uint32_t(CachePreset::kJaguar));
  EXPECT_EQ(1u, uint32_t(CachePreset::kZen2));
  EXPECT_EQ(2u, uint32_t(CachePreset::kPS5));
  EXPECT_EQ(3u, uint32_t(CachePreset::kXboxSeriesX));
  EXPECT_EQ(4u, uint32_t(CachePreset::kSteamDeck));
  EXPECT_EQ(5u, uint32_t(CachePreset::kCoreI5_12600));
  EXPECT_EQ(6u, uint32_t(CachePreset::kRyzen5_5600));
}

TEST(CacheProfiles, CompileTimeDefault)
{
  static_assert(kDefaultCachePreset == FindCacheProfile(CACHESIM_DEFAULT_MODEL)->m_Preset, "The default follows the compile-time switch.");
  EXPECT_EQ(kDefaultCachePreset, CacheModel().GetPreset());
}

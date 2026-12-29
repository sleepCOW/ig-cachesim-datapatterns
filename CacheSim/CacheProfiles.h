#pragma once

#include <stdint.h>
#include <stdio.h>

/// The compile-time switch: the CPU of all programs that select no CPU at run time.
/// Change the name here, or build with -DCACHESIM_DEFAULT_MODEL=<name> (CMake option of the same name).
/// The names are in kCacheProfiles below. An unknown name does not compile.
#ifndef CACHESIM_DEFAULT_MODEL
#define CACHESIM_DEFAULT_MODEL "ps5"
#endif

/// The CPUs that CacheSim can simulate. This is the only place that defines them.
///
/// Select a CPU:
///  - at compile time: CACHESIM_DEFAULT_MODEL above.
///  - at run time, for one program: CacheSimSetCacheModel("ps5"), or the environment variable CACHESIM_MODEL=ps5.
///    The run-time selection replaces the compile-time selection.
///
/// Add a CPU: add a value at the end of CachePreset and a row at the end of kCacheProfiles. The
/// API, the reports and the examples read the table, and CMake adds the golden tests of the new name.
/// The static_asserts below reject a geometry that the cache model cannot simulate.
namespace CacheSim
{
  /// The value goes into the capture files. Do not change or reuse a value.
  enum class CachePreset : uint32_t
  {
    kJaguar       = 0,
    kZen2         = 1,
    kPS5          = 2,
    kXboxSeriesX  = 3,
    kSteamDeck    = 4,
    kCoreI5_12600 = 5,
    kRyzen5_5600  = 6,
  };

  constexpr uint32_t kKiB = 1024;
  constexpr uint32_t kMiB = 1024 * 1024;

  struct CacheLevelGeometry
  {
    uint32_t m_SizeBytes;       ///< Size of one cache of this level.
    uint32_t m_Ways;
    uint32_t m_CoresPerCache;   ///< Cores that share one cache of this level.
  };

  struct CacheGeometry
  {
    CacheLevelGeometry m_L1D;
    CacheLevelGeometry m_L1I;
    CacheLevelGeometry m_L2;
    CacheLevelGeometry m_L3;    ///< Size 0: no L3. The L2 is then the last level.
  };

  struct CacheProfile
  {
    CachePreset   m_Preset;
    const char*   m_Name;         ///< Name in the API, the environment variable and the reports. Lower case.
    const char*   m_Description;
    uint32_t      m_Cores;        ///< Physical cores. The model has no SMT.
    CacheGeometry m_Geometry;
  };

  /// Row N has the preset with the value N.
  ///
  /// Sources: ps5: CPUID of the AMD 4700S, the PC version of the PS5 chip. steam_deck: CPUID of Van Gogh.
  /// i5_12600: sizes from Intel, ways from the CPUID of the i5-12500, which has the same die (H0).
  /// ryzen5_5600: sizes from AMD, ways from the CPUID of the Ryzen 9 5900X, which has the same chiplet.
  /// xbox_series_x: L2 and L3 sizes from the Hot Chips 2020 talk, L1 and ways from the other Zen 2 chips.
  constexpr CacheProfile kCacheProfiles[] =
  {
    { CachePreset::kJaguar, "jaguar", "PS4 and Xbox One (AMD Jaguar)", 8,
      { { 32 * kKiB, 8, 1 }, { 32 * kKiB, 2, 1 }, { 2 * kMiB, 16, 4 }, { 0, 0, 0 } } },
    { CachePreset::kZen2, "zen2", "PS5 and Xbox Series X|S (AMD Zen 2)", 8,
      { { 32 * kKiB, 8, 1 }, { 32 * kKiB, 8, 1 }, { 512 * kKiB, 8, 1 }, { 4 * kMiB, 16, 4 } } },
    { CachePreset::kPS5, "ps5", "PlayStation 5 (AMD Zen 2)", 8,
      { { 32 * kKiB, 8, 1 }, { 32 * kKiB, 8, 1 }, { 512 * kKiB, 8, 1 }, { 4 * kMiB, 16, 4 } } },
    { CachePreset::kXboxSeriesX, "xbox_series_x", "Xbox Series X (AMD Zen 2)", 8,
      { { 32 * kKiB, 8, 1 }, { 32 * kKiB, 8, 1 }, { 512 * kKiB, 8, 1 }, { 4 * kMiB, 16, 4 } } },
    { CachePreset::kSteamDeck, "steam_deck", "Steam Deck (AMD Van Gogh, Zen 2)", 4,
      { { 32 * kKiB, 8, 1 }, { 32 * kKiB, 8, 1 }, { 512 * kKiB, 8, 1 }, { 4 * kMiB, 16, 4 } } },
    { CachePreset::kCoreI5_12600, "i5_12600", "Intel Core i5-12600 (Alder Lake, 6 P-cores)", 6,
      { { 48 * kKiB, 12, 1 }, { 32 * kKiB, 8, 1 }, { 1280 * kKiB, 10, 1 }, { 18 * kMiB, 12, 6 } } },
    { CachePreset::kRyzen5_5600, "ryzen5_5600", "AMD Ryzen 5 5600 (Zen 3)", 6,
      { { 32 * kKiB, 8, 1 }, { 32 * kKiB, 8, 1 }, { 512 * kKiB, 8, 1 }, { 32 * kMiB, 16, 6 } } },
  };

  constexpr uint32_t kCachePresetCount = uint32_t(sizeof kCacheProfiles / sizeof kCacheProfiles[0]);

  /// Largest core count of a profile.
  constexpr uint32_t kMaxCores = 8;

  constexpr const CacheProfile& GetCacheProfile(CachePreset preset)
  {
    return kCacheProfiles[uint32_t(preset)];
  }

  constexpr const CacheGeometry& GetCacheGeometry(CachePreset preset)
  {
    return GetCacheProfile(preset).m_Geometry;
  }

  /// Also accepts a value from a capture file. Gives "unknown" for a value that is not in the table.
  constexpr const char* GetCachePresetName(CachePreset preset)
  {
    return uint32_t(preset) < kCachePresetCount ? GetCacheProfile(preset).m_Name : "unknown";
  }

  /// Finds a profile by name. Ignores the case of the letters. Null when no profile has the name.
  constexpr const CacheProfile* FindCacheProfile(const char* name)
  {
    if (!name)
      return nullptr;
    for (const CacheProfile& profile : kCacheProfiles)
    {
      const char* a = profile.m_Name;
      const char* b = name;
      while (*a && *a == (*b >= 'A' && *b <= 'Z' ? char(*b + ('a' - 'A')) : *b))
      {
        ++a;
        ++b;
      }
      if (!*a && !*b)
        return &profile;
    }
    return nullptr;
  }

  static_assert(FindCacheProfile(CACHESIM_DEFAULT_MODEL) != nullptr, "CACHESIM_DEFAULT_MODEL is not a name in kCacheProfiles.");

  /// The CPU that CACHESIM_DEFAULT_MODEL selects.
  constexpr CachePreset kDefaultCachePreset = FindCacheProfile(CACHESIM_DEFAULT_MODEL)->m_Preset;

  /// Cores that share the last cache level. A line that one of them loads from memory is a hit for the others.
  constexpr uint32_t GetCoresPerCluster(const CacheProfile& profile)
  {
    const CacheGeometry& g = profile.m_Geometry;
    return g.m_L3.m_SizeBytes ? g.m_L3.m_CoresPerCache : g.m_L2.m_CoresPerCache;
  }

  /// Prints the name and the description of each profile, one for each line.
  inline void PrintCacheProfiles(FILE* f)
  {
    for (const CacheProfile& profile : kCacheProfiles)
      fprintf(f, "  %-14s %s\n", profile.m_Name, profile.m_Description);
  }

  namespace CacheProfileChecks
  {
    constexpr bool IsLevelValid(const CacheLevelGeometry& level, uint32_t cores)
    {
      return level.m_Ways != 0 && level.m_SizeBytes != 0 && level.m_SizeBytes % (64 * level.m_Ways) == 0 &&
             level.m_CoresPerCache != 0 && cores % level.m_CoresPerCache == 0;
    }

    constexpr bool IsProfileValid(const CacheProfile& p)
    {
      const CacheGeometry& g = p.m_Geometry;
      if (p.m_Cores == 0 || p.m_Cores > kMaxCores)
        return false;
      if (!IsLevelValid(g.m_L1D, p.m_Cores) || !IsLevelValid(g.m_L1I, p.m_Cores) || !IsLevelValid(g.m_L2, p.m_Cores))
        return false;
      if (g.m_L1D.m_CoresPerCache != 1 || g.m_L1I.m_CoresPerCache != 1)
        return false;
      // The model has two forms: a shared L2 as the last level, or an L2 for each core below a shared L3.
      return g.m_L3.m_SizeBytes == 0 || (IsLevelValid(g.m_L3, p.m_Cores) && g.m_L2.m_CoresPerCache == 1);
    }

    constexpr bool AreAllValid()
    {
      for (const CacheProfile& p : kCacheProfiles)
      {
        if (!IsProfileValid(p))
          return false;
      }
      return true;
    }

    constexpr bool AreRowsInOrder()
    {
      for (uint32_t i = 0; i < kCachePresetCount; ++i)
      {
        // The search returns the first match, so this check also finds a name that two rows use.
        if (uint32_t(kCacheProfiles[i].m_Preset) != i || FindCacheProfile(kCacheProfiles[i].m_Name) != &kCacheProfiles[i])
          return false;
      }
      return true;
    }
  }

  static_assert(CacheProfileChecks::AreAllValid(), "A row of kCacheProfiles has a geometry that the cache model cannot simulate.");
  static_assert(CacheProfileChecks::AreRowsInOrder(), "Each row of kCacheProfiles needs its own lower-case name and must be at the index of its preset.");
}

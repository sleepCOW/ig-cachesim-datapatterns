#pragma once

#include <stdint.h>

#include "CacheSim/CacheProfiles.h"
#include "CacheSim/CacheSimInternals.h"

/// Set-associative cache hierarchy with one byte mask for each cached line.
///
/// A "residency" is the time between the fill of a line into a cache level and its departure
/// (eviction, invalidation by another core's write, or capture end). During a residency the
/// model ORs the bytes of each access into a used mask. When the residency ends, the model
/// gives it to a ResidencySink, which charges it to the instruction that caused the fill.
namespace CacheSim
{
  /// Level of a residency.
  enum FillLevel : uint8_t
  {
    kFillL1         = 0,  ///< Fill into the L1 data cache of one core.
    kFillMemory     = 1,  ///< Fill from memory into the last cache level that the core uses.
    kFillLevelCount = 2,
  };

  enum ResidencyFlags : uint8_t
  {
    kResidencyPrefetch    = 1 << 0,  ///< A prefetch instruction caused the fill.
    kResidencyCode        = 1 << 1,  ///< An instruction fetch caused the fill.
    kResidencyStack       = 1 << 2,  ///< The line is in the stack of the thread that caused the fill.
    kResidencyEvicted     = 1 << 3,  ///< Ended by replacement.
    kResidencyInvalidated = 1 << 4,  ///< Ended by a write of another core.
    kResidencyFlushed     = 1 << 5,  ///< Ended at capture end.
  };

  struct ResidencyEnd
  {
    uint64_t m_LineAddress;
    uint64_t m_UsedMask;      ///< Bytes read or written during the residency.
    uint64_t m_WrittenMask;   ///< Bytes written during the residency.
    uint64_t m_FillTag;       ///< AccessContext::m_FillTag of the access that caused the fill.
    uint8_t  m_Level;         ///< FillLevel.
    uint8_t  m_Flags;         ///< ResidencyFlags.
  };

  class ResidencySink
  {
  public:
    virtual void OnResidencyEnd(const ResidencyEnd& residency) = 0;

  protected:
    ~ResidencySink() = default;
  };

  struct AccessContext
  {
    uint64_t m_FillTag = 0;   ///< Opaque ID of the instruction (and call path) that makes the access.
    uint8_t  m_Flags = 0;     ///< kResidencyStack when the address is in the stack of the thread.
  };

  /// Deepest level that served an access.
  enum HitLevel : uint8_t
  {
    kHitL1      = 0,
    kHitL2      = 1,
    kHitL3      = 2,          ///< The L3, or the L2 of another core in the same cluster.
    kHitMemory  = 3,
  };

  class CacheModel
  {
  public:
    CacheModel();
    ~CacheModel();
    CacheModel(const CacheModel&) = delete;
    CacheModel& operator=(const CacheModel&) = delete;

    /// Empties all caches. `sink` can be null.
    void Init(CachePreset preset, ResidencySink* sink);

    CachePreset GetPreset() const;

    /// Simulates an access of `size` bytes. A core number above the cores of the CPU wraps around. Returns the legacy result (worst over the lines).
    AccessResult Access(int core, uint64_t addr, uint32_t size, AccessMode mode,
                        const AccessContext& ctx = AccessContext(), HitLevel* deepest = nullptr);

    /// Simulates a prefetch hint: loads the line of `addr` and marks no bytes as used.
    HitLevel Prefetch(int core, uint64_t addr, const AccessContext& ctx = AccessContext());

    /// Ends all residencies with kResidencyFlushed and empties the caches.
    void FlushAll();

  private:
    struct Impl;
    Impl* m_Impl;
  };
}

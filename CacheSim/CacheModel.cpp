#include "CacheSim/CacheModel.h"
#include "CacheSim/ByteMask.h"

#include <string.h>
#include <vector>

namespace CacheSim
{
  namespace
  {
    constexpr uint32_t kNoResidency = 0xFFFFFFFFu;

    /// One set-associative cache with true LRU replacement.
    struct Cache
    {
      uint32_t              m_SetMask = 0;
      uint32_t              m_Ways = 0;
      uint64_t              m_Clock = 0;
      std::vector<uint64_t> m_Tags;     ///< Line address, 0 = empty slot.
      std::vector<uint64_t> m_Ages;     ///< Larger = more recently used.
      std::vector<uint32_t> m_Res;      ///< L1: L1 residency. L2/L3: memory residency.
      std::vector<uint32_t> m_MemRes;   ///< L1 only: memory residency of the line.

      void Init(uint32_t size_bytes, uint32_t ways)
      {
        const uint32_t lines = size_bytes / kLineSize;
        const uint32_t sets = lines / ways;
        m_SetMask = sets - 1;
        m_Ways = ways;
        m_Clock = 0;
        m_Tags.assign(lines, 0);
        m_Ages.assign(lines, 0);
        m_Res.assign(lines, kNoResidency);
        m_MemRes.assign(lines, kNoResidency);
      }

      bool IsUsed() const { return m_Ways != 0; }

      uint32_t SetBase(uint64_t line) const
      {
        return uint32_t((line >> kLineShift) & m_SetMask) * m_Ways;
      }

      int Find(uint64_t line) const
      {
        const uint32_t base = SetBase(line);
        for (uint32_t w = 0; w < m_Ways; ++w)
        {
          if (m_Tags[base + w] == line)
            return int(base + w);
        }
        return -1;
      }

      void Touch(int slot)
      {
        m_Ages[slot] = ++m_Clock;
      }

      /// Empty slot of the set, else the least recently used one.
      int Victim(uint64_t line) const
      {
        const uint32_t base = SetBase(line);
        uint32_t best = base;
        for (uint32_t w = 0; w < m_Ways; ++w)
        {
          const uint32_t slot = base + w;
          if (m_Tags[slot] == 0)
            return int(slot);
          if (m_Ages[slot] < m_Ages[best])
            best = slot;
        }
        return int(best);
      }

      void Clear(int slot)
      {
        m_Tags[slot] = 0;
        m_Ages[slot] = 0;
        m_Res[slot] = kNoResidency;
        m_MemRes[slot] = kNoResidency;
      }
    };

    struct Residency
    {
      uint64_t m_Line;
      uint64_t m_Used;
      uint64_t m_Written;
      uint64_t m_Tag;
      uint16_t m_Copies;   ///< Memory level: number of L2/L3 slots that hold the line in this cluster.
      uint8_t  m_Level;
      uint8_t  m_Flags;
    };
  }

  const char* GetCachePresetName(CachePreset preset)
  {
    switch (preset)
    {
    case CachePreset::kJaguar: return "jaguar";
    case CachePreset::kZen2:   return "zen2";
    }
    return "unknown";
  }

  bool FindCachePreset(const char* name, CachePreset* preset)
  {
    if (!name)
      return false;
    for (uint32_t i = 0; i < kCachePresetCount; ++i)
    {
      const char* candidate = GetCachePresetName(CachePreset(i));
      size_t k = 0;
      while (candidate[k] && name[k] && (candidate[k] == (name[k] | 0x20)))
        ++k;
      if (candidate[k] == 0 && name[k] == 0)
      {
        *preset = CachePreset(i);
        return true;
      }
    }
    return false;
  }

  CacheGeometry GetCacheGeometry(CachePreset preset)
  {
    CacheGeometry g;
    memset(&g, 0, sizeof g);
    switch (preset)
    {
    case CachePreset::kJaguar:
      g.m_L1D = { 32 * 1024, 8, 1 };
      g.m_L1I = { 32 * 1024, 2, 1 };
      g.m_L2  = { 2 * 1024 * 1024, 16, 4 };
      break;
    case CachePreset::kZen2:
      g.m_L1D = { 32 * 1024, 8, 1 };
      g.m_L1I = { 32 * 1024, 8, 1 };
      g.m_L2  = { 512 * 1024, 8, 1 };
      g.m_L3  = { 4 * 1024 * 1024, 16, 4 };
      break;
    }
    return g;
  }

  struct CacheModel::Impl
  {
    CachePreset             m_Preset = CachePreset::kJaguar;
    ResidencySink*          m_Sink = nullptr;
    Cache                   m_L1D[kMaxCores];
    Cache                   m_L1I[kMaxCores];
    Cache                   m_L2[kMaxCores];   ///< Jaguar: one per module (2). Zen 2: one per core.
    Cache                   m_L3[2];           ///< Zen 2: one per cluster.
    std::vector<Residency>  m_Residencies;
    std::vector<uint32_t>   m_FreeResidencies;

    // ---- Residency records -------------------------------------------------------------------

    uint32_t NewResidency(uint64_t line, uint8_t level, const AccessContext& ctx, uint8_t flags)
    {
      const uint32_t index = m_FreeResidencies.back();
      m_FreeResidencies.pop_back();
      Residency& r = m_Residencies[index];
      r.m_Line = line;
      r.m_Used = 0;
      r.m_Written = 0;
      r.m_Tag = ctx.m_FillTag;
      r.m_Copies = 1;
      r.m_Level = level;
      r.m_Flags = uint8_t(flags | (ctx.m_Flags & kResidencyStack));
      return index;
    }

    void EndResidency(uint32_t index, uint8_t end_flag)
    {
      Residency& r = m_Residencies[index];
      if (m_Sink)
      {
        ResidencyEnd e;
        e.m_LineAddress = r.m_Line;
        e.m_UsedMask = r.m_Used;
        e.m_WrittenMask = r.m_Written;
        e.m_FillTag = r.m_Tag;
        e.m_Level = r.m_Level;
        e.m_Flags = uint8_t(r.m_Flags | end_flag);
        m_Sink->OnResidencyEnd(e);
      }
      m_FreeResidencies.push_back(index);
    }

    void ReleaseCopy(uint32_t index, uint8_t end_flag)
    {
      if (index == kNoResidency)
        return;
      Residency& r = m_Residencies[index];
      if (--r.m_Copies == 0)
        EndResidency(index, end_flag);
    }

    void Mark(uint32_t index, uint64_t mask, bool write)
    {
      if (index == kNoResidency)
        return;
      Residency& r = m_Residencies[index];
      r.m_Used |= mask;
      if (write)
        r.m_Written |= mask;
    }

    // ---- Slot helpers ------------------------------------------------------------------------

    void ClearL1Slot(Cache& l1, int slot, uint8_t end_flag)
    {
      if (l1.m_Res[slot] != kNoResidency)
        EndResidency(l1.m_Res[slot], end_flag);
      l1.Clear(slot);
    }

    void InvalidateL1(Cache& l1, uint64_t line, uint8_t end_flag)
    {
      if (!l1.IsUsed())
        return;
      const int slot = l1.Find(line);
      if (slot >= 0)
        ClearL1Slot(l1, slot, end_flag);
    }

    void InvalidateShared(Cache& cache, uint64_t line, uint8_t end_flag)
    {
      if (!cache.IsUsed())
        return;
      const int slot = cache.Find(line);
      if (slot >= 0)
      {
        const uint32_t res = cache.m_Res[slot];
        cache.Clear(slot);
        ReleaseCopy(res, end_flag);
      }
    }

    int InstallL1(Cache& l1, uint64_t line, uint32_t mem_res, bool code, const AccessContext& ctx, uint8_t fill_flags)
    {
      const int slot = l1.Victim(line);
      if (l1.m_Tags[slot])
        ClearL1Slot(l1, slot, kResidencyEvicted);
      l1.m_Tags[slot] = line;
      l1.Touch(slot);
      l1.m_MemRes[slot] = mem_res;
      l1.m_Res[slot] = code ? kNoResidency : NewResidency(line, kFillL1, ctx, fill_flags);
      return slot;
    }

    // ---- Jaguar --------------------------------------------------------------------------------

    HitLevel AccessJaguar(int core, uint64_t line, uint64_t mask, AccessMode mode, const AccessContext& ctx, uint8_t fill_flags)
    {
      const int module = (core >> 2) & 1;
      const bool code = mode == kCodeRead;
      const bool write = mode == kWrite;
      Cache& l2 = m_L2[module];

      if (write)
      {
        // Kick the line out of every other L1 and the other L2 package.
        for (int c = 0; c < kMaxCores; ++c)
        {
          if (c == core)
            continue;
          InvalidateL1(m_L1D[c], line, kResidencyInvalidated);
          InvalidateL1(m_L1I[c], line, kResidencyInvalidated);
        }
        InvalidateShared(m_L2[module ^ 1], line, kResidencyInvalidated);
      }

      // Start at the L2, because the cache hierarchy is inclusive.
      int s2 = l2.Find(line);
      const bool l2_hit = s2 >= 0;
      if (l2_hit)
      {
        l2.Touch(s2);
      }
      else
      {
        s2 = l2.Victim(line);
        if (l2.m_Tags[s2])
        {
          const uint64_t victim = l2.m_Tags[s2];
          const uint32_t victim_res = l2.m_Res[s2];
          for (int c = module * 4; c < module * 4 + 4; ++c)
          {
            InvalidateL1(m_L1D[c], victim, kResidencyEvicted);
            InvalidateL1(m_L1I[c], victim, kResidencyEvicted);
          }
          l2.Clear(s2);
          ReleaseCopy(victim_res, kResidencyEvicted);
        }
        l2.m_Tags[s2] = line;
        l2.Touch(s2);
        l2.m_Res[s2] = NewResidency(line, kFillMemory, ctx, uint8_t(fill_flags | (code ? kResidencyCode : 0)));
      }

      const uint32_t mem_res = l2.m_Res[s2];
      Cache& l1 = code ? m_L1I[core] : m_L1D[core];
      int s1 = l1.Find(line);
      const bool l1_hit = s1 >= 0;
      if (l1_hit)
        l1.Touch(s1);
      else
        s1 = InstallL1(l1, line, mem_res, code, ctx, fill_flags);

      if (!code)
      {
        Mark(mem_res, mask, write);
        Mark(l1.m_Res[s1], mask, write);
      }

      if (l2_hit && l1_hit)
        return kHitL1;
      return l2_hit ? kHitL2 : kHitMemory;
    }

    // ---- Zen 2 ---------------------------------------------------------------------------------

    void VictimToL3(int cluster, uint64_t line, uint32_t res)
    {
      Cache& l3 = m_L3[cluster];
      const int existing = l3.Find(line);
      if (existing >= 0)
      {
        ReleaseCopy(res, kResidencyEvicted);
        return;
      }
      const int slot = l3.Victim(line);
      if (l3.m_Tags[slot])
      {
        const uint32_t old = l3.m_Res[slot];
        l3.Clear(slot);
        ReleaseCopy(old, kResidencyEvicted);
      }
      l3.m_Tags[slot] = line;
      l3.Touch(slot);
      l3.m_Res[slot] = res;
    }

    void InstallL2Zen2(int core, uint64_t line, uint32_t mem_res)
    {
      Cache& l2 = m_L2[core];
      const int slot = l2.Victim(line);
      if (l2.m_Tags[slot])
      {
        const uint64_t victim = l2.m_Tags[slot];
        const uint32_t victim_res = l2.m_Res[slot];
        // The L2 is inclusive of the L1 caches of its core.
        InvalidateL1(m_L1D[core], victim, kResidencyEvicted);
        InvalidateL1(m_L1I[core], victim, kResidencyEvicted);
        l2.Clear(slot);
        if (m_Residencies[victim_res].m_Copies > 1)
          ReleaseCopy(victim_res, kResidencyEvicted);   // Another L2 of the cluster keeps the line.
        else
          VictimToL3(core >> 2, victim, victim_res);     // The L3 is a victim cache of the L2s.
      }
      l2.m_Tags[slot] = line;
      l2.Touch(slot);
      l2.m_Res[slot] = mem_res;
    }

    HitLevel AccessZen2(int core, uint64_t line, uint64_t mask, AccessMode mode, const AccessContext& ctx, uint8_t fill_flags)
    {
      const int cluster = core >> 2;
      const bool code = mode == kCodeRead;
      const bool write = mode == kWrite;

      Cache& l1 = code ? m_L1I[core] : m_L1D[core];
      HitLevel level;
      uint32_t mem_res;
      int s1 = l1.Find(line);
      if (s1 >= 0)
      {
        l1.Touch(s1);
        level = kHitL1;
        mem_res = l1.m_MemRes[s1];
      }
      else
      {
        Cache& l2 = m_L2[core];
        const int s2 = l2.Find(line);
        if (s2 >= 0)
        {
          l2.Touch(s2);
          level = kHitL2;
          mem_res = l2.m_Res[s2];
        }
        else
        {
          Cache& l3 = m_L3[cluster];
          const int s3 = l3.Find(line);
          if (s3 >= 0)
          {
            // The L3 is exclusive: the line moves from the L3 to the L2.
            mem_res = l3.m_Res[s3];
            l3.Clear(s3);
            level = kHitL3;
          }
          else
          {
            mem_res = kNoResidency;
            for (int c = cluster * 4; c < cluster * 4 + 4 && mem_res == kNoResidency; ++c)
            {
              if (c == core)
                continue;
              const int other = m_L2[c].Find(line);
              if (other >= 0)
              {
                mem_res = m_L2[c].m_Res[other];
                ++m_Residencies[mem_res].m_Copies;
              }
            }
            if (mem_res != kNoResidency)
            {
              level = kHitL3;   // Served inside the cluster through the L3 shadow tags.
            }
            else
            {
              mem_res = NewResidency(line, kFillMemory, ctx, uint8_t(fill_flags | (code ? kResidencyCode : 0)));
              level = kHitMemory;
            }
          }
          InstallL2Zen2(core, line, mem_res);
        }
        s1 = InstallL1(l1, line, mem_res, code, ctx, fill_flags);
      }

      if (!code)
      {
        Mark(mem_res, mask, write);
        Mark(l1.m_Res[s1], mask, write);
      }

      if (write)
      {
        // The writer holds the line now. Remove all other copies: in its cluster the memory
        // residency continues with the writer, in the other cluster it ends.
        for (int c = 0; c < kMaxCores; ++c)
        {
          if (c == core)
            continue;
          InvalidateL1(m_L1D[c], line, kResidencyInvalidated);
          InvalidateL1(m_L1I[c], line, kResidencyInvalidated);
          InvalidateShared(m_L2[c], line, kResidencyInvalidated);
        }
        InvalidateShared(m_L3[cluster ^ 1], line, kResidencyInvalidated);
      }
      return level;
    }

    HitLevel AccessLine(int core, uint64_t line, uint64_t mask, AccessMode mode, const AccessContext& ctx, uint8_t fill_flags)
    {
      if (m_Preset == CachePreset::kZen2)
        return AccessZen2(core, line, mask, mode, ctx, fill_flags);
      return AccessJaguar(core, line, mask, mode, ctx, fill_flags);
    }
  };

  CacheModel::CacheModel()
    : m_Impl(new Impl)
  {
    Init(CachePreset::kJaguar, nullptr);
  }

  CacheModel::~CacheModel()
  {
    delete m_Impl;
  }

  void CacheModel::Init(CachePreset preset, ResidencySink* sink)
  {
    Impl& m = *m_Impl;
    m.m_Preset = preset;
    m.m_Sink = sink;

    const CacheGeometry g = GetCacheGeometry(preset);
    size_t residency_capacity = 0;

    for (int c = 0; c < kMaxCores; ++c)
    {
      m.m_L1D[c].Init(g.m_L1D.m_SizeBytes, g.m_L1D.m_Ways);
      m.m_L1I[c].Init(g.m_L1I.m_SizeBytes, g.m_L1I.m_Ways);
      residency_capacity += g.m_L1D.m_SizeBytes / kLineSize;
    }

    const int l2_count = kMaxCores / int(g.m_L2.m_CoresPerCache);
    for (int i = 0; i < kMaxCores; ++i)
    {
      if (i < l2_count)
      {
        m.m_L2[i].Init(g.m_L2.m_SizeBytes, g.m_L2.m_Ways);
        residency_capacity += g.m_L2.m_SizeBytes / kLineSize;
      }
      else
      {
        m.m_L2[i] = Cache();
      }
    }

    const int l3_count = g.m_L3.m_SizeBytes ? kMaxCores / int(g.m_L3.m_CoresPerCache) : 0;
    for (int i = 0; i < 2; ++i)
    {
      if (i < l3_count)
      {
        m.m_L3[i].Init(g.m_L3.m_SizeBytes, g.m_L3.m_Ways);
        residency_capacity += g.m_L3.m_SizeBytes / kLineSize;
      }
      else
      {
        m.m_L3[i] = Cache();
      }
    }

    m.m_Residencies.assign(residency_capacity, Residency());
    m.m_FreeResidencies.resize(residency_capacity);
    for (size_t i = 0; i < residency_capacity; ++i)
      m.m_FreeResidencies[i] = uint32_t(residency_capacity - 1 - i);
  }

  CachePreset CacheModel::GetPreset() const
  {
    return m_Impl->m_Preset;
  }

  AccessResult CacheModel::Access(int core, uint64_t addr, uint32_t size, AccessMode mode, const AccessContext& ctx, HitLevel* deepest)
  {
    HitLevel worst = kHitL1;
    ForEachLine(addr, size ? size : 1, [&](uint64_t line, uint64_t mask)
    {
      const HitLevel level = m_Impl->AccessLine(core & (kMaxCores - 1), line, mask, mode, ctx, 0);
      if (level > worst)
        worst = level;
    });

    if (deepest)
      *deepest = worst;

    const bool code = mode == kCodeRead;
    switch (worst)
    {
    case kHitL1:  return code ? kI1Hit : kD1Hit;
    case kHitL2:
    case kHitL3:  return kL2Hit;
    default:      return code ? kL2IMiss : kL2DMiss;
    }
  }

  HitLevel CacheModel::Prefetch(int core, uint64_t addr, const AccessContext& ctx)
  {
    return m_Impl->AccessLine(core & (kMaxCores - 1), LineAddress(addr), 0, kRead, ctx, kResidencyPrefetch);
  }

  void CacheModel::FlushAll()
  {
    Impl& m = *m_Impl;
    for (int c = 0; c < kMaxCores; ++c)
    {
      Cache* l1s[2] = { &m.m_L1D[c], &m.m_L1I[c] };
      for (Cache* l1 : l1s)
      {
        for (size_t slot = 0; slot < l1->m_Tags.size(); ++slot)
        {
          if (l1->m_Tags[slot])
            m.ClearL1Slot(*l1, int(slot), kResidencyFlushed);
        }
      }
    }

    Cache* shared[kMaxCores + 2];
    int shared_count = 0;
    for (Cache& c : m.m_L2)
      shared[shared_count++] = &c;
    for (Cache& c : m.m_L3)
      shared[shared_count++] = &c;

    for (int i = 0; i < shared_count; ++i)
    {
      Cache& cache = *shared[i];
      for (size_t slot = 0; slot < cache.m_Tags.size(); ++slot)
      {
        if (cache.m_Tags[slot])
        {
          const uint32_t res = cache.m_Res[slot];
          cache.Clear(int(slot));
          m.ReleaseCopy(res, kResidencyFlushed);
        }
      }
    }
  }
}

#include "Analysis/MemoryView.h"
#include "Analysis/Symbols.h"
#include "CacheSim/ByteMask.h"

#include <algorithm>
#include <math.h>
#include <unordered_map>

using namespace CacheSim;

namespace CacheSimAnalysis
{
  namespace
  {
    uint8_t Level(uint64_t count)
    {
      if (!count)
        return 0;
      const double level = 1.0 + 8.0 * log2(double(count));
      return uint8_t(level > 255.0 ? 255.0 : level);
    }

    /// Mask of the bytes of the line at `line` that are inside [begin, end).
    uint64_t RangeMask(uint64_t line, uint64_t begin, uint64_t end)
    {
      const uint64_t lo = begin > line ? begin - line : 0;
      const uint64_t hi = end < line + 64 ? end - line : 64;
      return lo >= hi ? 0 : ByteRangeMask(uint32_t(lo), uint32_t(hi));
    }
  }

  const char* RegionKindName(RegionKind kind)
  {
    switch (kind)
    {
    case RegionKind::kAllocation: return "allocation";
    case RegionKind::kModule:     return "module";
    case RegionKind::kStack:      return "stack";
    case RegionKind::kUntracked:  return "untracked";
    }
    return "untracked";
  }

  std::string Base64(const uint8_t* data, size_t size)
  {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((size + 2) / 3 * 4);
    for (size_t i = 0; i < size; i += 3)
    {
      const uint32_t b0 = data[i];
      const uint32_t b1 = i + 1 < size ? data[i + 1] : 0;
      const uint32_t b2 = i + 2 < size ? data[i + 2] : 0;
      const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
      out += kAlphabet[(v >> 18) & 63];
      out += kAlphabet[(v >> 12) & 63];
      out += i + 1 < size ? kAlphabet[(v >> 6) & 63] : '=';
      out += i + 2 < size ? kAlphabet[v & 63] : '=';
    }
    return out;
  }

  uint32_t MemoryView::RegionFor(const std::string& name, RegionKind kind)
  {
    for (uint32_t i = 0; i < m_Regions.size(); ++i)
    {
      if (m_Regions[i].m_Kind == kind && m_Regions[i].m_Name == name)
        return i;
    }
    MemoryRegion r;
    r.m_Name = name;
    r.m_Kind = kind;
    m_Regions.push_back(r);
    return uint32_t(m_Regions.size() - 1);
  }

  void MemoryView::Build(const CaptureFile& file)
  {
    uint64_t page_count = 0;
    const SerializedPage* pages = file.GetSection<SerializedPage>(kSectionPages, &page_count);
    m_HasData = pages != nullptr;
    if (!m_HasData)
      return;

    // Tags: zero-terminated strings in ID order.
    std::vector<std::string> tags;
    if (const SerializedSection* tag_section = file.FindSection(kSectionAllocationTags))
    {
      uint64_t count = 0;
      const char* text = file.GetSection<char>(kSectionAllocationTags, &count);
      (void)tag_section;
      std::string current;
      for (uint64_t i = 0; i < count; ++i)
      {
        if (text[i])
        {
          current += text[i];
        }
        else
        {
          tags.push_back(current);
          current.clear();
        }
      }
    }

    uint64_t allocation_count = 0;
    const SerializedAllocation* allocations = file.GetSection<SerializedAllocation>(kSectionAllocations, &allocation_count);
    for (uint64_t i = 0; i < allocation_count; ++i)
    {
      const SerializedAllocation& a = allocations[i];
      const std::string tag = a.m_Tag < tags.size() && !tags[a.m_Tag].empty() ? tags[a.m_Tag] : std::string("(no tag)");
      AllocationView v;
      v.m_Address = a.m_Address;
      v.m_Size = a.m_Size;
      v.m_Flags = a.m_Flags;
      v.m_Region = RegionFor(tag, RegionKind::kAllocation);
      ++m_Regions[v.m_Region].m_Allocations;
      m_Regions[v.m_Region].m_AllocatedBytes += a.m_Size;
      m_Allocations.push_back(v);
    }
    std::sort(m_Allocations.begin(), m_Allocations.end(), [](const AllocationView& a, const AllocationView& b) { return a.m_Address < b.m_Address; });

    const std::vector<ModuleInfo>& modules = file.GetModules();
    uint64_t thread_count = 0;
    const SerializedThread* threads = file.GetSection<SerializedThread>(kSectionThreads, &thread_count);

    // Owner of an address without a tracked allocation.
    auto other_owner = [&](uint64_t address) -> uint32_t
    {
      for (const ModuleInfo& m : modules)
      {
        if (address >= m.m_Base && address < m.m_Base + m.m_Size)
        {
          const uint32_t r = RegionFor(BaseName(m.m_Path), RegionKind::kModule);
          if (!m_Regions[r].m_AllocatedBytes)
            m_Regions[r].m_AllocatedBytes = m.m_Size;
          return r;
        }
      }
      for (uint64_t t = 0; t < thread_count; ++t)
      {
        if (address >= threads[t].m_StackLow && address < threads[t].m_StackHigh)
        {
          const uint32_t r = RegionFor("Stack of thread " + std::to_string(threads[t].m_ThreadId), RegionKind::kStack);
          if (!m_Regions[r].m_AllocatedBytes)
          {
            m_Regions[r].m_AllocatedBytes = threads[t].m_StackHigh - threads[t].m_StackLow;
            m_Regions[r].m_Core = int32_t(threads[t].m_Core);
          }
          return r;
        }
      }
      return RegionFor("Untracked memory", RegionKind::kUntracked);
    };

    std::vector<const SerializedPage*> sorted(page_count);
    for (uint64_t i = 0; i < page_count; ++i)
      sorted[i] = &pages[i];
    std::sort(sorted.begin(), sorted.end(), [](const SerializedPage* a, const SerializedPage* b) { return a->m_Address < b->m_Address; });

    // A sweep over the sorted allocations: `active` holds the allocations that overlap the
    // current line. Allocations can overlap each other when the program reused an address.
    size_t next_allocation = 0;
    std::vector<uint32_t> active;
    struct RegionBytes
    {
      uint32_t m_Region;
      uint64_t m_Mask;
    };
    std::vector<RegionBytes> line_regions;

    m_Pages.reserve(page_count);
    for (const SerializedPage* page : sorted)
    {
      PageView view;
      view.m_Address = page->m_Address;
      std::unordered_map<uint32_t, uint32_t> votes;

      for (uint32_t i = 0; i < 64; ++i)
      {
        const uint64_t accesses = uint64_t(page->m_Reads[i]) + page->m_Writes[i];
        const uint64_t mask = page->m_UsedMask[i];
        view.m_AccessLevel[i] = Level(accesses);
        view.m_UsedBytes[i] = uint8_t(PopCount64(mask));
        view.m_FillLevel[i] = Level(page->m_MemoryFills[i]);
        view.m_Accesses += accesses;
        view.m_MemoryFills += page->m_MemoryFills[i];
        if (!accesses && !mask && !page->m_MemoryFills[i])
          continue;

        const uint64_t line = page->m_Address + uint64_t(i) * 64;
        m_TouchedBytes += PopCount64(mask);

        while (next_allocation < m_Allocations.size() && m_Allocations[next_allocation].m_Address < line + 64)
          active.push_back(uint32_t(next_allocation++));
        active.erase(std::remove_if(active.begin(), active.end(), [&](uint32_t a)
        {
          return m_Allocations[a].m_Address + m_Allocations[a].m_Size <= line;
        }), active.end());

        // The allocation with the most touched bytes owns the counters of the line. On a tie, an
        // allocation that is still alive wins over a freed one.
        AllocationView* owner = nullptr;
        uint32_t owner_bytes = 0;
        uint64_t covered = 0;
        line_regions.clear();
        for (uint32_t index : active)
        {
          AllocationView& a = m_Allocations[index];
          const uint64_t range = RangeMask(line, a.m_Address, a.m_Address + a.m_Size);
          const uint32_t touched = PopCount64(mask & range);
          covered |= range;
          a.m_TouchedBytes += touched;
          if (touched)
            ++a.m_Lines;
          auto same = std::find_if(line_regions.begin(), line_regions.end(), [&](const RegionBytes& rb) { return rb.m_Region == a.m_Region; });
          if (same == line_regions.end())
            line_regions.push_back({ a.m_Region, range });
          else
            same->m_Mask |= range;
          const bool alive = !(a.m_Flags & kAllocationFreed);
          if (!owner || touched > owner_bytes || (touched == owner_bytes && alive && (owner->m_Flags & kAllocationFreed)))
          {
            owner = &a;
            owner_bytes = touched;
          }
        }

        // Bytes of tracked allocations count once for each region, and once in the total.
        uint64_t region_bytes = 0;
        for (const RegionBytes& rb : line_regions)
        {
          const uint32_t bytes = PopCount64(mask & rb.m_Mask);
          MemoryRegion& r = m_Regions[rb.m_Region];
          r.m_TouchedBytes += bytes;
          if (bytes)
            ++r.m_Lines;
          region_bytes += bytes;
        }
        m_SharedBytes += region_bytes - PopCount64(mask & covered);

        // Touched bytes outside the tracked allocations belong to a module, a stack or untracked memory.
        const uint32_t other_bytes = PopCount64(mask & ~covered);
        uint32_t other = ~0u;
        if (other_bytes || !owner)
        {
          other = other_owner(line);
          m_Regions[other].m_TouchedBytes += other_bytes;
          if (other_bytes)
            ++m_Regions[other].m_Lines;
        }

        uint32_t region;
        if (owner && (owner_bytes >= other_bytes || other == ~0u))
        {
          region = owner->m_Region;
          owner->m_Reads += page->m_Reads[i];
          owner->m_Writes += page->m_Writes[i];
          owner->m_MemoryFills += page->m_MemoryFills[i];
          if (!owner_bytes && !(mask & covered))
            ++m_Regions[region].m_Lines;   // A line with accesses or fills, but no touched bytes.
        }
        else
        {
          region = other;
          if (!other_bytes)
            ++m_Regions[region].m_Lines;
        }
        MemoryRegion& r = m_Regions[region];
        r.m_Reads += page->m_Reads[i];
        r.m_Writes += page->m_Writes[i];
        r.m_MemoryFills += page->m_MemoryFills[i];
        ++votes[region];
      }

      uint32_t best = 0, best_votes = 0;
      for (const auto& v : votes)
      {
        if (v.second > best_votes)
        {
          best = v.first;
          best_votes = v.second;
        }
      }
      view.m_Region = best;
      if (best < m_Regions.size())
        ++m_Regions[best].m_Pages;
      m_Pages.push_back(view);
    }
  }
}

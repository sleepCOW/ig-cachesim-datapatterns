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
            m_Regions[r].m_AllocatedBytes = threads[t].m_StackHigh - threads[t].m_StackLow;
          return r;
        }
      }
      return RegionFor("Untracked memory", RegionKind::kUntracked);
    };

    std::vector<const SerializedPage*> sorted(page_count);
    for (uint64_t i = 0; i < page_count; ++i)
      sorted[i] = &pages[i];
    std::sort(sorted.begin(), sorted.end(), [](const SerializedPage* a, const SerializedPage* b) { return a->m_Address < b->m_Address; });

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

        // Allocations that overlap the line: the one with the most touched bytes owns the counters.
        AllocationView* owner = nullptr;
        uint32_t owner_bytes = 0;
        auto it = std::upper_bound(m_Allocations.begin(), m_Allocations.end(), line + 63,
                                   [](uint64_t value, const AllocationView& a) { return value < a.m_Address; });
        for (int back = 0; back < 4 && it != m_Allocations.begin(); ++back)
        {
          --it;
          AllocationView& a = *it;
          if (a.m_Address + a.m_Size <= line)
            continue;
          const uint32_t touched = PopCount64(mask & RangeMask(line, a.m_Address, a.m_Address + a.m_Size));
          a.m_TouchedBytes += touched;
          m_Regions[a.m_Region].m_TouchedBytes += touched;
          if (!owner || touched > owner_bytes)
          {
            owner = &a;
            owner_bytes = touched;
          }
        }

        uint32_t region;
        if (owner)
        {
          region = owner->m_Region;
          ++owner->m_Lines;
          owner->m_Reads += page->m_Reads[i];
          owner->m_Writes += page->m_Writes[i];
          owner->m_MemoryFills += page->m_MemoryFills[i];
        }
        else
        {
          region = other_owner(line);
          m_Regions[region].m_TouchedBytes += PopCount64(mask);
        }
        MemoryRegion& r = m_Regions[region];
        ++r.m_Lines;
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

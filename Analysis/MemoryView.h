#pragma once

#include "Analysis/CaptureFile.h"

#include <stdint.h>
#include <string>
#include <vector>

/// Address-space view of a capture: which memory the capture touched, how often and how densely,
/// by owner. An owner is a tracked allocation tag, a module image, a thread stack, or untracked memory.
namespace CacheSimAnalysis
{
  enum class RegionKind
  {
    kAllocation,    ///< Tracked allocations with one tag.
    kModule,        ///< Image of a module: globals, constants, code.
    kStack,         ///< Stack of a traced thread.
    kUntracked,     ///< Memory with no tracked owner.
  };

  const char* RegionKindName(RegionKind kind);

  struct MemoryRegion
  {
    std::string m_Name;
    RegionKind  m_Kind = RegionKind::kUntracked;
    uint64_t    m_Allocations = 0;     ///< Tracked allocations with this tag (allocation regions).
    uint64_t    m_AllocatedBytes = 0;  ///< Their total size, or the size of the module or stack.
    uint64_t    m_Pages = 0;           ///< Pages that this region owns most lines of.
    uint64_t    m_Lines = 0;           ///< Lines with touched bytes of this region, and lines that it owns. A line can count for two regions.
    uint64_t    m_TouchedBytes = 0;    ///< Bytes of this region that any access touched.
    uint64_t    m_Reads = 0;           ///< Counters of the lines that this region owns: the region with the most touched bytes in the line.
    uint64_t    m_Writes = 0;
    uint64_t    m_MemoryFills = 0;
    int32_t     m_Core = -1;           ///< Simulated core of the thread (stack regions), or -1.

    uint64_t Accesses() const { return m_Reads + m_Writes; }
    /// Touched bytes / (touched lines * 64): how much of each touched line the capture used.
    double Density() const { return m_Lines ? double(m_TouchedBytes) / double(m_Lines * 64) : 0.0; }
  };

  struct AllocationView
  {
    uint64_t m_Address = 0;
    uint64_t m_Size = 0;
    uint32_t m_Region = 0;
    uint32_t m_Flags = 0;
    uint64_t m_Lines = 0;           ///< Lines with touched bytes of this allocation.
    uint64_t m_TouchedBytes = 0;
    uint64_t m_Reads = 0;           ///< Counters of the lines that this allocation owns.
    uint64_t m_Writes = 0;
    uint64_t m_MemoryFills = 0;
  };

  /// One touched page in compact form for the heat map.
  struct PageView
  {
    uint64_t m_Address = 0;
    uint32_t m_Region = 0;          ///< Region that owns most touched lines of the page.
    uint64_t m_Accesses = 0;
    uint64_t m_MemoryFills = 0;
    uint8_t  m_AccessLevel[64];     ///< 0: none, else 1 + 8 * log2(accesses), at most 255.
    uint8_t  m_UsedBytes[64];       ///< Touched bytes of each line, 0 to 64.
    uint8_t  m_FillLevel[64];       ///< Same scale as m_AccessLevel, for memory fills.
  };

  class MemoryView
  {
  public:
    void Build(const CaptureFile& file);

    bool HasData() const { return m_HasData; }
    const std::vector<MemoryRegion>& Regions() const { return m_Regions; }
    const std::vector<AllocationView>& Allocations() const { return m_Allocations; }
    const std::vector<PageView>& Pages() const { return m_Pages; }
    uint64_t TouchedBytes() const { return m_TouchedBytes; }
    /// Touched bytes that count for more than one region. The program freed a tracked block and
    /// allocated a block with another tag at the same address: the page counters have no time,
    /// so the bytes count for both tags.
    uint64_t SharedBytes() const { return m_SharedBytes; }

  private:
    uint32_t RegionFor(const std::string& name, RegionKind kind);

    bool                        m_HasData = false;
    std::vector<MemoryRegion>   m_Regions;
    std::vector<AllocationView> m_Allocations;   ///< Sorted by address.
    std::vector<PageView>       m_Pages;         ///< Sorted by address.
    uint64_t                    m_TouchedBytes = 0;
    uint64_t                    m_SharedBytes = 0;
  };

  /// Encodes bytes as base64 (for the compact page data in JSON).
  std::string Base64(const uint8_t* data, size_t size);
}

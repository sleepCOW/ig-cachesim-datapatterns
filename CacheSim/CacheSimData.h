#pragma once

/*
Copyright (c) 2017, Insomniac Games
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

Redistributions of source code must retain the above copyright notice, this
list of conditions and the following disclaimer.

Redistributions in binary form must reproduce the above copyright notice, this
list of conditions and the following disclaimer in the documentation and/or
other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include "CacheSimInternals.h"
#include <algorithm>

/// Describes structures that go in the output standard DataFileWriter-based files
/// after a cache simulation has been run.
namespace CacheSim
{

  struct SerializedModuleEntry
  {
    uint64_t    m_ImageBase;
    uint64_t    m_ImageSegmentOffset; // Linux only
    uint32_t    m_SizeBytes;
    uint32_t    m_StringOffset;
  };
  static_assert(sizeof(SerializedModuleEntry) == 24, "bump version if you're changing this");

  struct SerializedNode
  {
    uint64_t m_Rip;
    uint32_t m_StackIndex;
    uint32_t m_Stats[kAccessResultCount];
    uint32_t m_Padding;
  };
  static_assert(sizeof(SerializedNode) == 48, "bump version if you're changing this");

  inline double BadnessValue(const uint32_t (&stats)[kAccessResultCount])
  {
    uint64_t misses = stats[CacheSim::kL2DMiss];
    uint32_t instructions = stats[CacheSim::kInstructionsExecuted];
    return double(misses * misses) / instructions;
  }

  struct SerializedSymbol
  {
    uintptr_t   m_Rip;
    uint8_t     m_Pad[4];
    uint32_t    m_FileName;
    uint32_t    m_SymbolName;
    uint32_t    m_ModuleIndex;
    uint32_t    m_LineNumber;
    uint32_t    m_Displacement;
  };
  static_assert(sizeof(SerializedSymbol) == 32, "bump version if you're changing this");

  static constexpr uint32_t kCurrentVersion = 0x3;
  static constexpr uint32_t kMagic = 0xcace51af;

  // ---- Version 3 sections ----------------------------------------------------------------------
  //
  // Version 3 keeps the version 2 header and sections unchanged, so a version 2 reader can still
  // open the file. The extension header comes directly after the version 2 header and points to
  // a table of additional sections. All offsets are from the start of the file.

  static constexpr uint32_t kExtensionMagic = 0x33585343u;   // "CSX3"
  static constexpr uint32_t kFillLevels = 2;                  // L1 data, memory (see FillLevel)
  static constexpr uint32_t kUsedBytesBins = 65;              // 0 ... 64 used bytes

  enum SectionType : uint32_t
  {
    kSectionCaptureInfo         = 1,   ///< One SerializedCaptureInfo.
    kSectionNodeFills           = 2,   ///< SerializedNodeFill for each node with fills or L3 hits.
    kSectionRipFillHistograms   = 3,   ///< SerializedRipFillHistogram for each RIP with fills.
    kSectionInvalidInstructions = 4,   ///< SerializedInvalidInstruction: instructions the decoder did not know.
    kSectionThreads             = 5,   ///< SerializedThread for each traced thread.
    kSectionCallFunctions       = 6,   ///< SerializedCallFunction for each function with calls.
    kSectionCallPaths           = 7,   ///< SerializedCallPath for each function on each call path.
    kSectionCallInfo            = 8,   ///< One SerializedCallInfo.
    kSectionAllocations         = 9,   ///< SerializedAllocation for each tracked allocation on a touched page.
    kSectionAllocationTags      = 10,  ///< Tag names: zero-terminated UTF-8 strings in tag ID order. ID 0 is "".
    kSectionPages               = 11,  ///< SerializedPage for each touched 4 KB page.
    kSectionNodeInvalidations   = 12,  ///< SerializedNodeInvalidation for each node with data fills that another core ended.
    kSectionCaptureFlags        = 13,  ///< One SerializedCaptureFlags.
  };

  enum CaptureFlags : uint32_t
  {
    /// Each traced instruction counts one time. A capture without this flag comes from CacheSim
    /// 4423c3e or earlier: on Windows 11 build 26200 it counts each instruction, read and write two times.
    kCaptureSingleCount = 1,
  };

  enum AllocationFlags : uint32_t
  {
    kAllocationNew   = 1,   ///< Allocated during the capture.
    kAllocationFreed = 2,   ///< Freed during the capture.
  };

  struct SerializedExtensionHeader
  {
    uint32_t m_Magic;
    uint32_t m_SectionCount;
    uint64_t m_SectionTableOffset;
  };
  static_assert(sizeof(SerializedExtensionHeader) == 16, "bump version if you're changing this");

  struct SerializedSection
  {
    uint32_t m_Type;
    uint32_t m_ElementSize;
    uint64_t m_Offset;
    uint64_t m_Count;
  };
  static_assert(sizeof(SerializedSection) == 24, "bump version if you're changing this");

  /// Totals of one fill level. "Data" fills exclude instruction fetch and stack lines.
  struct SerializedFillTotals
  {
    uint64_t m_Fills;                 ///< Data residencies (not stack, not code).
    uint64_t m_UsedBytes;             ///< Sum of used bytes of the data residencies.
    uint64_t m_WrittenBytes;
    uint64_t m_UnusedPrefetches;      ///< Prefetched data lines with zero used bytes.
    uint64_t m_StackFills;
    uint64_t m_StackUsedBytes;
    uint64_t m_CodeFills;
    uint64_t m_EndedByEviction;       ///< All residencies (data, stack and code).
    uint64_t m_EndedByInvalidation;
    uint64_t m_EndedByFlush;
    uint64_t m_UsedBytesHistogram[kUsedBytesBins];   ///< Data residencies by number of used bytes.
  };
  static_assert(sizeof(SerializedFillTotals) == 80 + 8 * kUsedBytesBins, "bump version if you're changing this");

  struct SerializedCaptureInfo
  {
    uint32_t m_CachePreset;           ///< CachePreset
    uint32_t m_LineSize;
    uint32_t m_L1DSize, m_L1DWays;
    uint32_t m_L1ISize, m_L1IWays;
    uint32_t m_L2Size, m_L2Ways, m_L2CoresPerCache;
    uint32_t m_L3Size, m_L3Ways, m_L3CoresPerCache;
    uint64_t m_StartTime;             ///< Seconds since 1970.
    uint64_t m_DurationMicroseconds;
    uint64_t m_Instructions;
    uint64_t m_InvalidInstructions;
    uint64_t m_UnknownSizeOperands;
    uint64_t m_BadAddresses;
    uint64_t m_TooManyAccesses;
    uint64_t m_Reads;
    uint64_t m_Writes;
    uint64_t m_Prefetches;
    uint64_t m_StackReads;
    uint64_t m_StackWrites;
    uint64_t m_L3Hits;
    SerializedFillTotals m_Levels[kFillLevels];
  };

  struct SerializedCaptureFlags
  {
    uint32_t m_Flags;                 ///< CaptureFlags
    uint32_t m_Reserved;
  };
  static_assert(sizeof(SerializedCaptureFlags) == 8, "bump version if you're changing this");

  /// Fill statistics of one node (one RIP on one call stack).
  struct SerializedNodeFill
  {
    uint32_t m_NodeIndex;             ///< Index into the version 2 stats array.
    uint32_t m_L3Hits;                ///< Zen 2: accesses served by the L3 (counted as L2Hit in m_Stats).
    uint64_t m_Fills[kFillLevels];
    uint64_t m_UsedBytes[kFillLevels];
    uint64_t m_WrittenBytes[kFillLevels];
    uint32_t m_UnusedPrefetches[kFillLevels];
    uint32_t m_StackFills[kFillLevels];
  };
  static_assert(sizeof(SerializedNodeFill) == 72, "bump version if you're changing this");

  /// Data fills of one node that ended because another core wrote the line: false or true sharing.
  struct SerializedNodeInvalidation
  {
    uint32_t m_NodeIndex;             ///< Index into the version 2 stats array.
    uint32_t m_Reserved;
    uint64_t m_Fills[kFillLevels];
  };
  static_assert(sizeof(SerializedNodeInvalidation) == 24, "bump version if you're changing this");

  /// Data fills of one instruction address (all call stacks).
  struct SerializedRipFillHistogram
  {
    uint64_t m_Rip;
    uint32_t m_UsedBytes[kFillLevels][kUsedBytesBins];  ///< Fills by number of used bytes.
    uint32_t m_ByteUse[64];                             ///< Memory fills that used byte N of the line.
    uint32_t m_Padding;
  };
  static_assert(sizeof(SerializedRipFillHistogram) == 792, "bump version if you're changing this");

  struct SerializedInvalidInstruction
  {
    uint64_t m_Rip;
    uint64_t m_Count;
    uint8_t  m_Bytes[16];
  };
  static_assert(sizeof(SerializedInvalidInstruction) == 32, "bump version if you're changing this");

  struct SerializedThread
  {
    uint64_t m_ThreadId;
    int32_t  m_Core;
    uint32_t m_Padding;
    uint64_t m_StackLow;
    uint64_t m_StackHigh;
    uint64_t m_Instructions;
  };
  static_assert(sizeof(SerializedThread) == 40, "bump version if you're changing this");

  /// Per-call data density of one function. A "call" is one frame from the first instruction
  /// after a CALL to its return. Self = lines that the function's own instructions touched.
  /// Inclusive = self and all callees. The histograms count complete calls only.
  struct SerializedCallFunction
  {
    uint64_t m_Rip;                   ///< Entry address (an address in the function for partial calls).
    uint64_t m_Calls;                 ///< Complete calls.
    uint64_t m_PartialCalls;          ///< Calls that started before the capture or ended after it.
    uint64_t m_Instructions;          ///< Own instructions of the complete calls.
    uint64_t m_SelfLines;
    uint64_t m_SelfUsedBytes;
    uint64_t m_SelfReadBytes;
    uint64_t m_SelfWrittenBytes;
    uint64_t m_InclLines;
    uint64_t m_InclUsedBytes;
    uint64_t m_InclWrittenBytes;
    uint32_t m_SelfUtil[65];          ///< Calls by own utilization: bin N = N/64.
    uint32_t m_InclUtil[65];          ///< Calls by inclusive utilization.
    uint32_t m_InclLinesLog2[32];     ///< Calls by bit length of the inclusive line count.
    uint32_t m_SelfLineBytes[65];     ///< Own lines of all calls by used bytes.
    uint32_t m_MaxInclLines;
    uint32_t m_MaxSelfLines;
  };
  static_assert(sizeof(SerializedCallFunction) == 1008, "bump version if you're changing this");

  struct SerializedCallPath
  {
    uint64_t m_Rip;
    uint32_t m_StackIndex;            ///< Call path in the version 2 stack data (same as SerializedNode::m_StackIndex).
    uint32_t m_Padding;
    uint64_t m_Calls;
    uint64_t m_PartialCalls;
    uint64_t m_SelfLines;
    uint64_t m_SelfUsedBytes;
    uint64_t m_InclLines;
    uint64_t m_InclUsedBytes;
  };
  static_assert(sizeof(SerializedCallPath) == 64, "bump version if you're changing this");

  struct SerializedCallInfo
  {
    uint64_t m_Calls;
    uint64_t m_PartialCalls;
    uint64_t m_Returns;
    uint64_t m_Mismatches;            ///< Returns to an unexpected address (longjmp, exception unwinding).
    uint64_t m_MaxDepth;
    uint64_t m_Paths;                 ///< Distinct call paths.
    uint64_t m_Threads;
    uint64_t m_TailCalls;             ///< Frames that a tail call (JMP) started. Zero in captures of 7f62bcb and earlier.
    uint64_t m_Reserved[8];
  };
  static_assert(sizeof(SerializedCallInfo) == 128, "bump version if you're changing this");

  struct SerializedAllocation
  {
    uint64_t m_Address;
    uint64_t m_Size;
    uint32_t m_Tag;
    uint32_t m_Flags;                 ///< AllocationFlags
  };
  static_assert(sizeof(SerializedAllocation) == 24, "bump version if you're changing this");

  /// Data accesses to one 4 KB page during the capture, by line. Stack accesses are included.
  struct SerializedPage
  {
    uint64_t m_Address;               ///< Multiple of 4096.
    uint32_t m_Reads[64];
    uint32_t m_Writes[64];
    uint64_t m_UsedMask[64];          ///< Bytes of each line that any access touched.
    uint32_t m_MemoryFills[64];       ///< Fills of each line from memory (data, stack included).
  };
  static_assert(sizeof(SerializedPage) == 1288, "bump version if you're changing this");

  template <typename T>
  const T* serializedOffset(const void* base, uint32_t offset)
  {
    return reinterpret_cast<const T*>(reinterpret_cast<uint64_t>(base) + offset);
  }

  struct SerializedHeader
  {
  public:
    uint32_t    m_Magic;
    uint32_t    m_Version;

    uint32_t    m_ModuleOffset;
    uint32_t    m_ModuleCount;
    uint32_t    m_ModuleStringOffset;
    uint32_t    m_FrameOffset;
    uint32_t    m_FrameCount;
    uint32_t    m_StatsOffset;
    uint32_t    m_StatsCount;

    uint32_t    m_SymbolOffset;       // If these are all 0 it means the file is not yet resolved and it lacks this last section.
    uint32_t    m_SymbolCount;

    uint32_t    m_SymbolTextOffset;

  public:
    uint32_t GetModuleCount() const { return m_ModuleCount; }
    const SerializedModuleEntry* GetModules() const { return serializedOffset<SerializedModuleEntry>(this, m_ModuleOffset); }

    const char* GetModuleName(const SerializedModuleEntry& module) const
    {
      return serializedOffset<char>(this, m_ModuleStringOffset + module.m_StringOffset);
    }

    const uintptr_t* GetStacks() const { return serializedOffset<uintptr_t>(this, m_FrameOffset); }
    uint32_t GetStackCount() const { return m_FrameCount; }

    const SerializedNode* GetStats() const { return serializedOffset<SerializedNode>(this, m_StatsOffset); }
    uint32_t GetStatCount() const { return m_StatsCount; }

    const SerializedSymbol* GetSymbols() const { return serializedOffset<SerializedSymbol>(this, m_SymbolOffset); }
    uint32_t GetSymbolCount() const { return m_SymbolCount; }

    /// Null for version 2 files.
    const SerializedExtensionHeader* GetExtension() const
    {
      if (m_Version < 3)
        return nullptr;
      const SerializedExtensionHeader* ext = serializedOffset<SerializedExtensionHeader>(this, sizeof(SerializedHeader));
      return ext->m_Magic == kExtensionMagic ? ext : nullptr;
    }

    /// Null when the file has no section of this type.
    const SerializedSection* FindSection(uint32_t type) const
    {
      const SerializedExtensionHeader* ext = GetExtension();
      if (!ext)
        return nullptr;
      const SerializedSection* table = reinterpret_cast<const SerializedSection*>(reinterpret_cast<const uint8_t*>(this) + ext->m_SectionTableOffset);
      for (uint32_t i = 0; i < ext->m_SectionCount; ++i)
      {
        if (table[i].m_Type == type)
          return &table[i];
      }
      return nullptr;
    }

    template <typename T>
    const T* GetSectionData(const SerializedSection* section) const
    {
      return reinterpret_cast<const T*>(reinterpret_cast<const uint8_t*>(this) + section->m_Offset);
    }

    const SerializedSymbol* FindSymbol(const uintptr_t rip) const
    {
      const SerializedSymbol* b = GetSymbols();
      const SerializedSymbol* e = b + GetSymbolCount();

      const SerializedSymbol* s = std::lower_bound(b, e, rip, [](const SerializedSymbol& sym, uintptr_t rip) -> bool
      {
        return sym.m_Rip < rip;
      });

      if (s == e || s->m_Rip != rip)
      {
        return nullptr;
      }

      return s;
    }
  };

}

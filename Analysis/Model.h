#pragma once

#include "Analysis/CaptureFile.h"

#include <map>
#include <stdint.h>
#include <string>
#include <unordered_map>
#include <vector>

/// Aggregates a capture by function, source line and call path.
namespace CacheSimAnalysis
{
  enum Level : uint32_t
  {
    kLevelL1 = 0,       ///< Fills into the L1 data cache.
    kLevelMemory = 1,   ///< Fills from memory into the last cache level.
    kLevelCount = 2,
  };

  const char* LevelName(Level level);

  struct FillCounters
  {
    uint64_t m_Fills = 0;               ///< Data fills (not stack, not code).
    uint64_t m_UsedBytes = 0;
    uint64_t m_WrittenBytes = 0;
    uint64_t m_UnusedPrefetches = 0;
    uint64_t m_StackFills = 0;
    uint64_t m_Invalidated = 0;         ///< Data fills that a write of another core ended: false or true sharing.

    uint64_t FetchedBytes() const { return m_Fills * 64; }
    uint64_t WastedBytes() const { return FetchedBytes() - m_UsedBytes; }
    double Utilization() const { return m_Fills ? double(m_UsedBytes) / double(FetchedBytes()) : 0.0; }
    void Add(const FillCounters& o);
  };

  struct Counters
  {
    uint64_t m_Instructions = 0;
    uint64_t m_D1Hits = 0;
    uint64_t m_I1Hits = 0;
    uint64_t m_L2Hits = 0;            ///< Includes L3 hits (Zen 2).
    uint64_t m_L3Hits = 0;
    uint64_t m_L2IMisses = 0;
    uint64_t m_L2DMisses = 0;         ///< Data accesses that missed all cache levels.
    uint64_t m_PrefetchHitD1 = 0;
    uint64_t m_PrefetchHitL2 = 0;
    FillCounters m_Fill[kLevelCount];

    void AddNode(const CacheSim::SerializedNode& node, const CacheSim::SerializedNodeFill* fill,
                 const CacheSim::SerializedNodeInvalidation* invalidation);
    void Add(const Counters& o);
  };

  /// Per-call data density of a function (all its call paths). "Lines" are the distinct cache
  /// lines that one call touched, "used" the bytes that it read or wrote.
  struct CallCounters
  {
    uint64_t m_Calls = 0;
    uint64_t m_PartialCalls = 0;
    uint64_t m_Instructions = 0;
    uint64_t m_SelfLines = 0;
    uint64_t m_SelfUsedBytes = 0;
    uint64_t m_SelfReadBytes = 0;
    uint64_t m_SelfWrittenBytes = 0;
    uint64_t m_InclLines = 0;
    uint64_t m_InclUsedBytes = 0;
    uint64_t m_InclWrittenBytes = 0;
    uint64_t m_SelfUtil[65] = {};       ///< Calls by own density: bin N = N/64.
    uint64_t m_InclUtil[65] = {};       ///< Calls by inclusive density.
    uint64_t m_InclLinesLog2[32] = {};  ///< Calls by bit length of the inclusive line count.
    uint64_t m_SelfLineBytes[65] = {};  ///< Own lines of all calls by used bytes.
    uint32_t m_MaxInclLines = 0;
    uint32_t m_MaxSelfLines = 0;

    double SelfDensity() const { return m_SelfLines ? double(m_SelfUsedBytes) / double(m_SelfLines * 64) : 0.0; }
    double InclDensity() const { return m_InclLines ? double(m_InclUsedBytes) / double(m_InclLines * 64) : 0.0; }
    /// Bytes in the lines that the calls touched but did not use, summed over the calls.
    uint64_t InclUnusedBytes() const { return m_InclLines * 64 - m_InclUsedBytes; }
    double MeanInclLines() const { return m_Calls ? double(m_InclLines) / double(m_Calls) : 0.0; }
    void Add(const CacheSim::SerializedCallFunction& f);
  };

  /// Summary of a histogram whose bin N counts the fills with N used bytes.
  struct Distribution
  {
    uint64_t m_Count = 0;
    double   m_Mean = 0;
    uint32_t m_Min = 0, m_P10 = 0, m_P25 = 0, m_P50 = 0, m_P75 = 0, m_P90 = 0, m_P99 = 0, m_Max = 0, m_Mode = 0;
  };

  Distribution Summarize(const uint64_t* bins, uint32_t bin_count);

  struct UsedBytesHistogram
  {
    uint64_t m_Bins[65] = {};
    void Add(const UsedBytesHistogram& o);
    Distribution Summary() const { return Summarize(m_Bins, 65); }
  };

  struct Function
  {
    uint32_t           m_Index = 0;
    std::string        m_Name;
    std::string        m_Module;        ///< File name of the module.
    std::string        m_File;
    uint32_t           m_FirstLine = 0;
    uint64_t           m_Start = 0;     ///< Function start address, 0 when not known.
    Counters           m_Self;          ///< The instructions of this function on all call paths.
    UsedBytesHistogram m_UsedBytes[kLevelCount];
    uint64_t           m_ByteUse[64] = {};   ///< Memory fills that used byte N of the line.
    std::map<uint32_t, Counters> m_Lines;    ///< Source line -> counters.
    std::vector<uint32_t> m_TreeNodes;       ///< Call tree nodes of this function.
    uint32_t           m_Rips = 0;      ///< Distinct instruction addresses.
    CallCounters       m_CallData;      ///< Per-call data density of all calls of this function.
  };

  struct TreeNode
  {
    uint32_t              m_Function = ~0u;  ///< ~0u for the root.
    uint32_t              m_Parent = ~0u;
    uint32_t              m_Depth = 0;
    std::vector<uint32_t> m_Children;
    Counters              m_Self;            ///< Instructions of this function on this exact path.
    Counters              m_Inclusive;       ///< Self and all callees.
    uint64_t              m_Calls = 0;       ///< Complete calls of the function on this path.
    uint64_t              m_PartialCalls = 0;
    uint64_t              m_CallInclLines = 0;
    uint64_t              m_CallInclUsedBytes = 0;
    uint64_t              m_CallSelfLines = 0;
    uint64_t              m_CallSelfUsedBytes = 0;
  };

  struct CaptureSummary
  {
    std::string m_Path;
    uint32_t    m_Version = 0;
    bool        m_HasFillData = false;
    uint32_t    m_Flags = 0;            ///< CacheSim::CaptureFlags. 0 for captures of CacheSim 4423c3e and earlier.
    std::string m_Model;
    CacheSim::SerializedCaptureInfo m_Info = {};
    std::vector<CacheSim::SerializedThread> m_Threads;
    std::vector<CacheSim::SerializedInvalidInstruction> m_InvalidInstructions;
    uint32_t    m_NodeCount = 0;
    uint32_t    m_ModuleCount = 0;
    bool        m_HasCallData = false;
    CacheSim::SerializedCallInfo m_CallInfo = {};
  };

  class Model
  {
  public:
    bool Build(const CaptureFile& file, const std::vector<SymbolInfo>& symbols, std::string* error);

    const CaptureSummary& Summary() const { return m_Summary; }
    const Counters& Totals() const { return m_Totals; }
    const UsedBytesHistogram& TotalUsedBytes(Level level) const { return m_TotalUsedBytes[level]; }
    const std::vector<Function>& Functions() const { return m_Functions; }
    const std::vector<TreeNode>& Tree() const { return m_Tree; }

    /// Exact name first, then a unique case-insensitive substring. -1 when not found or ambiguous;
    /// then `candidates` lists the matches.
    int FindFunction(const std::string& query, std::vector<uint32_t>* candidates) const;

    /// Function names from the root to the node.
    std::vector<std::string> PathOf(uint32_t tree_node) const;

    const SymbolInfo* FindSymbol(uint64_t address) const;

    /// Call data totals over all functions.
    const CallCounters& CallTotals() const { return m_CallTotals; }

  private:
    uint32_t FunctionFor(const SymbolInfo* symbol, uint64_t address, const std::vector<ModuleInfo>& modules);
    uint32_t TreeChild(uint32_t parent, uint32_t function);
    uint32_t ChainNode(const CaptureFile& file, uint32_t stack_index, const std::vector<ModuleInfo>& modules);

    CaptureSummary                         m_Summary;
    Counters                               m_Totals;
    UsedBytesHistogram                     m_TotalUsedBytes[kLevelCount];
    std::vector<Function>                  m_Functions;
    std::unordered_map<std::string, uint32_t> m_FunctionByName;
    std::vector<TreeNode>                  m_Tree;
    std::unordered_map<uint64_t, uint32_t> m_TreeChildren;   ///< (parent << 32 | function) -> child
    std::vector<SymbolInfo>                m_Symbols;
    std::unordered_map<uint64_t, uint32_t> m_SymbolByAddress;
    std::unordered_map<uint32_t, uint32_t> m_ChainNodes;     ///< Stack index -> tree node of the caller chain.
    CallCounters                           m_CallTotals;
  };
}

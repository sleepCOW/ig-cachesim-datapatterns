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

    void AddNode(const CacheSim::SerializedNode& node, const CacheSim::SerializedNodeFill* fill);
    void Add(const Counters& o);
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
  };

  struct TreeNode
  {
    uint32_t              m_Function = ~0u;  ///< ~0u for the root.
    uint32_t              m_Parent = ~0u;
    uint32_t              m_Depth = 0;
    std::vector<uint32_t> m_Children;
    Counters              m_Self;            ///< Instructions of this function on this exact path.
    Counters              m_Inclusive;       ///< Self and all callees.
  };

  struct CaptureSummary
  {
    std::string m_Path;
    uint32_t    m_Version = 0;
    bool        m_HasFillData = false;
    std::string m_Model;
    CacheSim::SerializedCaptureInfo m_Info = {};
    std::vector<CacheSim::SerializedThread> m_Threads;
    std::vector<CacheSim::SerializedInvalidInstruction> m_InvalidInstructions;
    uint32_t    m_NodeCount = 0;
    uint32_t    m_ModuleCount = 0;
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

  private:
    uint32_t FunctionFor(const SymbolInfo* symbol, uint64_t address, const std::vector<ModuleInfo>& modules);
    uint32_t TreeChild(uint32_t parent, uint32_t function);

    CaptureSummary                         m_Summary;
    Counters                               m_Totals;
    UsedBytesHistogram                     m_TotalUsedBytes[kLevelCount];
    std::vector<Function>                  m_Functions;
    std::unordered_map<std::string, uint32_t> m_FunctionByName;
    std::vector<TreeNode>                  m_Tree;
    std::unordered_map<uint64_t, uint32_t> m_TreeChildren;   ///< (parent << 32 | function) -> child
    std::vector<SymbolInfo>                m_Symbols;
    std::unordered_map<uint64_t, uint32_t> m_SymbolByAddress;
  };
}

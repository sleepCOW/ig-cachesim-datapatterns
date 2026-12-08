#pragma once

#include "Analysis/Json.h"
#include "Analysis/MemoryView.h"
#include "Analysis/Model.h"

#include <string>

namespace CacheSimAnalysis
{
  enum class OutputFormat
  {
    kText,
    kMarkdown,
    kJson,
  };

  enum class SortKey
  {
    kWasted,          ///< Fetched bytes that nobody used (default).
    kFills,
    kUtilization,     ///< Lowest utilization first (functions with at least m_MinFills fills).
    kFetched,
    kInstructions,
    kMisses,          ///< Legacy L2 data misses.
    kUnusedPrefetches,
    kInvalidated,     ///< Fills that a write of another core ended: false or true sharing.
  };

  bool ParseSortKey(const std::string& text, SortKey* key);
  const char* SortKeyName(SortKey key);

  /// Sort keys of the per-call view.
  enum class CallSortKey
  {
    kUnused,          ///< Bytes in touched lines that the calls did not use (default).
    kCalls,
    kDensity,         ///< Lowest inclusive density first.
    kLines,           ///< Most lines per call first.
  };

  bool ParseCallSortKey(const std::string& text, CallSortKey* key);
  const char* CallSortKeyName(CallSortKey key);

  struct ReportOptions
  {
    OutputFormat m_Format = OutputFormat::kText;
    Level        m_Level = kLevelMemory;
    SortKey      m_Sort = SortKey::kWasted;
    uint32_t     m_Limit = 25;
    uint32_t     m_TreeDepth = 14;
    double       m_MinShare = 0.005;     ///< Tree: hide nodes below this share of the total.
    uint64_t     m_MinFills = 16;        ///< Utilization sort: ignore functions with fewer fills.
    CallSortKey  m_CallSort = CallSortKey::kUnused;
    uint64_t     m_MinCalls = 1;         ///< Per-call view: ignore functions with fewer complete calls.
    bool         m_ShowSource = true;    ///< Print source text when the file exists.
  };

  std::string ReportSummary(const Model& model, const ReportOptions& options, const MemoryView* memory = nullptr);
  std::string ReportTop(const Model& model, const ReportOptions& options);
  std::string ReportFunction(const Model& model, uint32_t function, const ReportOptions& options);
  std::string ReportTree(const Model& model, const ReportOptions& options);
  std::string ReportLines(const Model& model, uint32_t function, const ReportOptions& options);
  std::string ReportCalls(const Model& model, const ReportOptions& options);
  std::string ReportMemory(const Model& model, const MemoryView& memory, const ReportOptions& options);

  /// Functions with complete calls, sorted by options.m_CallSort.
  std::vector<uint32_t> RankFunctionsByCalls(const Model& model, const ReportOptions& options);

  /// Functions sorted by the options (all functions with any activity).
  std::vector<uint32_t> RankFunctions(const Model& model, const ReportOptions& options);

  /// The complete report as one JSON document ("cachesim-report/1").
  /// `memory` can be null. For HTML the memory part also has the compact page data of the heat map.
  void WriteReportJson(JsonWriter& json, const Model& model, const MemoryView* memory, const ReportOptions& options, bool for_html);

  /// Self-contained HTML page with the JSON report embedded.
  std::string ReportHtml(const Model& model, const MemoryView* memory, const ReportOptions& options);

  /// Compares two captures, for example before and after a data layout change. Functions match by
  /// name, memory owners by kind and name, and stacks by their simulated core. Each change is the
  /// current value minus the base value. The memory views can be null.
  std::string ReportCompare(const Model& base, const MemoryView* base_memory, const Model& current,
                            const MemoryView* current_memory, const ReportOptions& options);

  /// Text of one source line, or "" when the file is not readable.
  std::string SourceLine(const std::string& file, uint32_t line);
}

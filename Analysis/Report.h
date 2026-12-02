#pragma once

#include "Analysis/Json.h"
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
  };

  bool ParseSortKey(const std::string& text, SortKey* key);
  const char* SortKeyName(SortKey key);

  struct ReportOptions
  {
    OutputFormat m_Format = OutputFormat::kText;
    Level        m_Level = kLevelMemory;
    SortKey      m_Sort = SortKey::kWasted;
    uint32_t     m_Limit = 25;
    uint32_t     m_TreeDepth = 14;
    double       m_MinShare = 0.005;     ///< Tree: hide nodes below this share of the total.
    uint64_t     m_MinFills = 16;        ///< Utilization sort: ignore functions with fewer fills.
    bool         m_ShowSource = true;    ///< Print source text when the file exists.
  };

  std::string ReportSummary(const Model& model, const ReportOptions& options);
  std::string ReportTop(const Model& model, const ReportOptions& options);
  std::string ReportFunction(const Model& model, uint32_t function, const ReportOptions& options);
  std::string ReportTree(const Model& model, const ReportOptions& options);
  std::string ReportLines(const Model& model, uint32_t function, const ReportOptions& options);

  /// Functions sorted by the options (all functions with any activity).
  std::vector<uint32_t> RankFunctions(const Model& model, const ReportOptions& options);

  /// The complete report as one JSON document ("cachesim-report/1").
  void WriteReportJson(JsonWriter& json, const Model& model, const ReportOptions& options, bool for_html);

  /// Self-contained HTML page with the JSON report embedded.
  std::string ReportHtml(const Model& model, const ReportOptions& options);

  /// Text of one source line, or "" when the file is not readable.
  std::string SourceLine(const std::string& file, uint32_t line);
}

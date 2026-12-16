#include "Analysis/Report.h"
#include "Analysis/Format.h"
#include "Analysis/Symbols.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <memory>
#include <time.h>
#include <unordered_map>

using namespace CacheSim;

namespace CacheSimAnalysis
{
  namespace
  {
    const FillCounters& FillOf(const Counters& c, Level level)
    {
      return c.m_Fill[level];
    }

    std::string LevelTitle(Level level)
    {
      return level == kLevelMemory ? "memory fills" : "L1 data fills";
    }

    std::string FormatTime(uint64_t unix_seconds)
    {
      if (!unix_seconds)
        return "unknown";
      time_t t = time_t(unix_seconds);
      struct tm tm_utc;
#if defined(_WIN32)
      gmtime_s(&tm_utc, &t);
#else
      gmtime_r(&t, &tm_utc);
#endif
      char text[32];
      strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
      return text;
    }

    std::string CacheDescription(const SerializedCaptureInfo& info)
    {
      char text[256];
      if (info.m_L3Size)
      {
        snprintf(text, sizeof text, "L1D %u KB %u-way, L2 %u KB %u-way per core, L3 %u MB %u-way per %u cores",
          info.m_L1DSize / 1024, info.m_L1DWays, info.m_L2Size / 1024, info.m_L2Ways,
          info.m_L3Size / (1024 * 1024), info.m_L3Ways, info.m_L3CoresPerCache);
      }
      else
      {
        snprintf(text, sizeof text, "L1D %u KB %u-way, L2 %u MB %u-way per %u cores",
          info.m_L1DSize / 1024, info.m_L1DWays, info.m_L2Size / (1024 * 1024), info.m_L2Ways, info.m_L2CoresPerCache);
      }
      return text;
    }

    double DecoderCoverage(const SerializedCaptureInfo& info)
    {
      return info.m_Instructions ? 1.0 - double(info.m_InvalidInstructions) / double(info.m_Instructions) : 1.0;
    }

    uint64_t HistogramFills(const UsedBytesHistogram& h)
    {
      uint64_t n = 0;
      for (uint64_t b : h.m_Bins)
        n += b;
      return n;
    }

    /// One character for each 2 bytes of a line: '#' when at least half of the fills used them,
    /// '+' when at least 10 %, '.' when any, '_' when none.
    std::string ByteStrip(const uint64_t (&byte_use)[64], uint64_t fills)
    {
      std::string s;
      for (int i = 0; i < 64; i += 2)
      {
        const uint64_t use = std::max(byte_use[i], byte_use[i + 1]);
        const double share = fills ? double(use) / double(fills) : 0.0;
        s += share >= 0.5 ? '#' : share >= 0.1 ? '+' : use ? '.' : '_';
      }
      return s;
    }

    std::string DistributionText(const Distribution& d)
    {
      if (!d.m_Count)
        return "no fills";
      char text[160];
      snprintf(text, sizeof text, "min %u  p10 %u  p50 %u  p90 %u  max %u  mode %u  mean %.1f",
        d.m_Min, d.m_P10, d.m_P50, d.m_P90, d.m_Max, d.m_Mode, d.m_Mean);
      return text;
    }

    std::string FractionDistributionText(const Distribution& d)
    {
      if (!d.m_Count)
        return "no calls with data";
      char text[200];
      snprintf(text, sizeof text, "min %.0f %%  p10 %.0f %%  p50 %.0f %%  p90 %.0f %%  max %.0f %%  mode %.0f %%",
        d.m_Min * 100.0 / 64, d.m_P10 * 100.0 / 64, d.m_P50 * 100.0 / 64, d.m_P90 * 100.0 / 64, d.m_Max * 100.0 / 64, d.m_Mode * 100.0 / 64);
      return text;
    }

    std::string ShortDistribution(const Distribution& d)
    {
      if (!d.m_Count)
        return "-";
      char text[48];
      snprintf(text, sizeof text, "%u / %u / %u", d.m_P50, d.m_P90, d.m_Mode);
      return text;
    }

    struct SourceCache
    {
      std::map<std::string, std::unique_ptr<std::vector<std::string>>> m_Files;

      const std::vector<std::string>* Get(const std::string& path)
      {
        auto it = m_Files.find(path);
        if (it != m_Files.end())
          return it->second.get();
        std::unique_ptr<std::vector<std::string>> lines;
        std::ifstream in(path);
        if (in)
        {
          lines.reset(new std::vector<std::string>());
          std::string line;
          while (std::getline(in, line))
          {
            if (!line.empty() && line.back() == '\r')
              line.pop_back();
            for (char& c : line)
            {
              if (c == '\t')
                c = ' ';
            }
            lines->push_back(line);
          }
        }
        const std::vector<std::string>* result = lines.get();
        m_Files.emplace(path, std::move(lines));
        return result;
      }
    };

    SourceCache s_Sources;

    std::string Trim(const std::string& s)
    {
      size_t b = 0;
      while (b < s.size() && s[b] == ' ')
        ++b;
      return s.substr(b);
    }

    double SortValue(const Function& f, const ReportOptions& o)
    {
      const FillCounters& fill = FillOf(f.m_Self, o.m_Level);
      switch (o.m_Sort)
      {
      case SortKey::kWasted:            return double(fill.WastedBytes());
      case SortKey::kFills:             return double(fill.m_Fills);
      case SortKey::kUtilization:       return -fill.Utilization();
      case SortKey::kFetched:           return double(fill.FetchedBytes());
      case SortKey::kInstructions:      return double(f.m_Self.m_Instructions);
      case SortKey::kMisses:            return double(f.m_Self.m_L2DMisses);
      case SortKey::kUnusedPrefetches:  return double(fill.m_UnusedPrefetches);
      case SortKey::kInvalidated:       return double(fill.m_Invalidated);
      }
      return 0;
    }

    // ---- JSON pieces -----------------------------------------------------------------------------

    void WriteDistribution(JsonWriter& j, const Distribution& d)
    {
      j.BeginObject();
      j.KeyUInt("count", d.m_Count);
      j.KeyNumber("mean", d.m_Mean, 2);
      j.KeyUInt("min", d.m_Min);
      j.KeyUInt("p10", d.m_P10);
      j.KeyUInt("p25", d.m_P25);
      j.KeyUInt("p50", d.m_P50);
      j.KeyUInt("p75", d.m_P75);
      j.KeyUInt("p90", d.m_P90);
      j.KeyUInt("p99", d.m_P99);
      j.KeyUInt("max", d.m_Max);
      j.KeyUInt("mode", d.m_Mode);
      j.EndObject();
    }

    void WriteFill(JsonWriter& j, const FillCounters& f, const UsedBytesHistogram* histogram, bool include_bins)
    {
      j.BeginObject();
      j.KeyUInt("fills", f.m_Fills);
      j.KeyUInt("fetched_bytes", f.FetchedBytes());
      j.KeyUInt("used_bytes", f.m_UsedBytes);
      j.KeyNumber("utilization", f.Utilization());
      j.KeyUInt("wasted_bytes", f.WastedBytes());
      j.KeyUInt("written_bytes", f.m_WrittenBytes);
      j.KeyUInt("unused_prefetches", f.m_UnusedPrefetches);
      j.KeyUInt("stack_fills", f.m_StackFills);
      j.KeyUInt("invalidated_fills", f.m_Invalidated);
      if (histogram)
      {
        j.Key("used_bytes_per_fill");
        WriteDistribution(j, histogram->Summary());
        if (include_bins)
        {
          j.Key("used_bytes_histogram");
          j.BeginArray();
          for (uint64_t b : histogram->m_Bins)
            j.UInt(b);
          j.EndArray();
        }
      }
      j.EndObject();
    }

    /// Text for a capture without kCaptureSingleCount.
    constexpr const char* kOldCountText =
      "This capture comes from CacheSim 4423c3e or earlier. On Windows 11 build 26200 these versions count each "
      "instruction, read and write two times. The fill numbers are correct.";

    /// Code of one module in functions without source lines.
    struct CodeWithoutLines
    {
      std::string m_Module;
      uint32_t    m_Functions = 0;
      uint64_t    m_Instructions = 0;
      uint64_t    m_MemoryFills = 0;
    };

    /// Code without source lines above this share of the instructions or memory fills gives a warning.
    constexpr double kCodeWithoutLinesWarning = 0.05;

    /// The code without source lines, by module, most instructions first. For this code the PDB has
    /// no full debug information, so a function name can be the nearest public symbol before it.
    std::vector<CodeWithoutLines> FindCodeWithoutLines(const Model& m)
    {
      std::map<std::string, CodeWithoutLines> modules;
      for (const Function& f : m.Functions())
      {
        const uint64_t fills = f.m_Self.m_Fill[kLevelMemory].m_Fills;
        if (!f.m_File.empty() || (f.m_Self.m_Instructions == 0 && fills == 0))
          continue;
        CodeWithoutLines& c = modules[f.m_Module];
        c.m_Module = f.m_Module.empty() ? "(no module)" : f.m_Module;
        ++c.m_Functions;
        c.m_Instructions += f.m_Self.m_Instructions;
        c.m_MemoryFills += fills;
      }
      std::vector<CodeWithoutLines> result;
      for (const auto& entry : modules)
        result.push_back(entry.second);
      std::sort(result.begin(), result.end(),
                [](const CodeWithoutLines& a, const CodeWithoutLines& b) { return a.m_Instructions > b.m_Instructions; });
      return result;
    }

    double ShareOf(uint64_t part, uint64_t total)
    {
      return total ? double(part) / double(total) : 0.0;
    }

    /// "symbols" key of the capture: how much of the code has source lines.
    void WriteSymbolCoverage(JsonWriter& j, const Model& m)
    {
      const std::vector<CodeWithoutLines> code = FindCodeWithoutLines(m);
      uint64_t instructions = 0, fills = 0;
      for (const CodeWithoutLines& c : code)
      {
        instructions += c.m_Instructions;
        fills += c.m_MemoryFills;
      }
      j.Key("symbols");
      j.BeginObject();
      j.KeyNumber("instructions_with_lines", 1.0 - ShareOf(instructions, m.Totals().m_Instructions), 6);
      j.KeyNumber("memory_fills_with_lines", 1.0 - ShareOf(fills, m.Totals().m_Fill[kLevelMemory].m_Fills), 6);
      j.Key("without_lines");
      j.BeginArray();
      for (const CodeWithoutLines& c : code)
      {
        j.BeginObject();
        j.KeyString("module", c.m_Module);
        j.KeyUInt("functions", c.m_Functions);
        j.KeyUInt("instructions", c.m_Instructions);
        j.KeyUInt("memory_fills", c.m_MemoryFills);
        j.EndObject();
      }
      j.EndArray();
      j.EndObject();
    }

    void WriteCapture(JsonWriter& j, const Model& m)
    {
      const CaptureSummary& s = m.Summary();
      const SerializedCaptureInfo& info = s.m_Info;
      j.BeginObject();
      j.KeyString("file", s.m_Path);
      j.KeyUInt("format_version", s.m_Version);
      j.KeyBool("has_fill_data", s.m_HasFillData);
      j.KeyString("model", s.m_Model);
      j.KeyUInt("line_bytes", 64);
      if (s.m_HasFillData)
      {
        j.Key("cache");
        j.BeginObject();
        j.Key("l1d"); j.BeginObject(); j.KeyUInt("bytes", info.m_L1DSize); j.KeyUInt("ways", info.m_L1DWays); j.EndObject();
        j.Key("l2"); j.BeginObject(); j.KeyUInt("bytes", info.m_L2Size); j.KeyUInt("ways", info.m_L2Ways); j.KeyUInt("cores_per_cache", info.m_L2CoresPerCache); j.EndObject();
        j.Key("l3");
        if (info.m_L3Size)
        {
          j.BeginObject(); j.KeyUInt("bytes", info.m_L3Size); j.KeyUInt("ways", info.m_L3Ways); j.KeyUInt("cores_per_cache", info.m_L3CoresPerCache); j.EndObject();
        }
        else
        {
          j.Null();
        }
        j.EndObject();
        j.KeyString("start_time", FormatTime(info.m_StartTime));
        j.KeyNumber("duration_seconds", info.m_DurationMicroseconds / 1e6, 3);
      }
      j.KeyUInt("instructions", m.Totals().m_Instructions);
      j.KeyBool("instructions_counted_once", (s.m_Flags & kCaptureSingleCount) != 0);
      j.KeyUInt("nodes", s.m_NodeCount);
      j.Key("threads");
      j.BeginArray();
      for (const SerializedThread& t : s.m_Threads)
      {
        j.BeginObject();
        j.KeyUInt("id", t.m_ThreadId);
        j.KeyInt("core", t.m_Core);
        j.KeyUInt("instructions", t.m_Instructions);
        j.EndObject();
      }
      j.EndArray();
      if (s.m_HasFillData)
      {
        j.Key("decoder");
        j.BeginObject();
        j.KeyNumber("coverage", DecoderCoverage(info), 6);
        j.KeyUInt("unknown_instructions", info.m_InvalidInstructions);
        j.KeyUInt("operands_without_size", info.m_UnknownSizeOperands);
        j.KeyUInt("bad_addresses", info.m_BadAddresses);
        j.EndObject();
        j.Key("accesses");
        j.BeginObject();
        j.KeyUInt("reads", info.m_Reads);
        j.KeyUInt("writes", info.m_Writes);
        j.KeyUInt("stack_reads", info.m_StackReads);
        j.KeyUInt("stack_writes", info.m_StackWrites);
        j.KeyUInt("prefetches", info.m_Prefetches);
        j.EndObject();
      }
      WriteSymbolCoverage(j, m);
      j.EndObject();
    }

    /// "calls" key of the totals, when the capture has per-call data.
    void WriteCallTotals(JsonWriter& j, const Model& m)
    {
      if (!m.Summary().m_HasCallData)
        return;
      const SerializedCallInfo& ci = m.Summary().m_CallInfo;
      j.Key("calls");
      j.BeginObject();
      j.KeyUInt("complete", ci.m_Calls);
      j.KeyUInt("partial", ci.m_PartialCalls);
      j.KeyUInt("paths", ci.m_Paths);
      j.KeyUInt("max_depth", ci.m_MaxDepth);
      j.KeyUInt("return_mismatches", ci.m_Mismatches);
      j.KeyUInt("tail_calls", ci.m_TailCalls);
      j.KeyNumber("density", m.CallTotals().InclDensity());
      j.EndObject();
    }

    void WriteDefinitions(JsonWriter& j)
    {
      j.BeginObject();
      j.KeyString("fill", "One cache line (64 bytes) that the simulated cache loads. 'memory' fills come from DRAM; 'l1' fills go into the L1 data cache of one core. Stack lines and instruction fetch are not counted.");
      j.KeyString("used_bytes", "Bytes of the line that instructions read or wrote between the fill and the eviction (byte granularity: one used bit counts as one byte).");
      j.KeyString("utilization", "used_bytes / (fills * 64). 1.0 means every fetched byte was used.");
      j.KeyString("wasted_bytes", "fills * 64 - used_bytes: memory bandwidth and cache space spent on bytes that nobody used.");
      j.KeyString("used_bytes_per_fill", "Distribution over fills of the number of used bytes (0 to 64): percentiles, mode and mean.");
      j.KeyString("byte_use", "For each byte offset 0 to 63 in a line: the share of memory fills that used this byte. Shows the hot fields of 64-byte aligned data.");
      j.KeyString("attribution", "A fill counts for the instruction (and its call path) that caused the fill, also when other code uses the line later.");
      j.KeyString("self", "Counters of the instructions of the function itself. 'inclusive' adds the callees.");
      j.KeyString("l2_data_misses", "Legacy counter: data accesses that missed all simulated cache levels.");
      j.KeyString("invalidated_fills", "Fills that ended because another core wrote the line. With few used bytes per fill, the cores write different bytes of one line: false sharing. With many used bytes, they share the data: true sharing.");
      j.KeyString("calls", "Per-call data density. A call starts at the first instruction after a CALL or a tail call (JMP) and ends at its return. 'lines' are the distinct cache lines that the call touched (with callees), 'density' = used bytes / (lines * 64). Independent of the cache model. Stack lines are not counted.");
      j.KeyString("self_density", "Density of the lines that the instructions of the function itself touched, without callees.");
      j.KeyString("partial_calls", "Calls that started before the capture or ended after it. They are not in the per-call statistics.");
      j.KeyString("unused_bytes", "Bytes in the lines that the calls touched but did not use, summed over the calls.");
      j.KeyString("memory_regions", "Owners of the touched memory: tracked allocations by tag (CacheSimTrackAlloc), module images, thread stacks, and untracked memory.");
      j.KeyString("touched_share", "Touched bytes / allocated bytes: how much of the owned memory the capture used at all.");
      j.KeyString("region_density", "Touched bytes / (touched lines * 64) over the whole capture: how much of each touched line was used.");
      j.KeyString("shared_touched_bytes", "Touched bytes that count for more than one region: the program freed a tracked block and allocated a block with another tag at the same address during the capture.");
      j.KeyString("instructions_counted_once", "False for captures of CacheSim 4423c3e and earlier. On Windows 11 build 26200 these count each instruction, read and write two times. Their fill numbers are correct.");
      j.KeyString("symbols", "Share of the instructions and memory fills in code with source lines. Code without source lines has only public symbols or no symbols: a function name can be the nearest public symbol before the code, or only an address.");
      j.EndObject();
    }

    void WriteFraction(JsonWriter& j, const char* key, const Distribution& d, uint32_t which)
    {
      (void)which;
      j.Key(key);
      j.BeginObject();
      j.KeyUInt("count", d.m_Count);
      j.KeyNumber("mean", d.m_Mean / 64.0);
      j.KeyNumber("min", d.m_Min / 64.0);
      j.KeyNumber("p10", d.m_P10 / 64.0);
      j.KeyNumber("p25", d.m_P25 / 64.0);
      j.KeyNumber("p50", d.m_P50 / 64.0);
      j.KeyNumber("p75", d.m_P75 / 64.0);
      j.KeyNumber("p90", d.m_P90 / 64.0);
      j.KeyNumber("max", d.m_Max / 64.0);
      j.KeyNumber("mode", d.m_Mode / 64.0);
      j.EndObject();
    }

    void WriteCallData(JsonWriter& j, const CallCounters& c, bool detailed)
    {
      j.BeginObject();
      j.KeyUInt("calls", c.m_Calls);
      j.KeyUInt("partial_calls", c.m_PartialCalls);
      j.KeyNumber("instructions_per_call", c.m_Calls ? double(c.m_Instructions) / double(c.m_Calls) : 0.0, 1);
      j.KeyNumber("lines_per_call", c.MeanInclLines(), 1);
      j.KeyUInt("max_lines_per_call", c.m_MaxInclLines);
      j.KeyNumber("density", c.InclDensity());
      j.KeyNumber("self_density", c.SelfDensity());
      j.KeyUInt("unused_bytes", c.InclUnusedBytes());
      j.KeyNumber("unused_bytes_per_call", c.m_Calls ? double(c.InclUnusedBytes()) / double(c.m_Calls) : 0.0, 1);
      WriteFraction(j, "density_per_call", Summarize(c.m_InclUtil, 65), 0);
      if (detailed)
      {
        WriteFraction(j, "self_density_per_call", Summarize(c.m_SelfUtil, 65), 0);
        j.KeyUInt("self_lines", c.m_SelfLines);
        j.KeyUInt("self_used_bytes", c.m_SelfUsedBytes);
        j.KeyUInt("self_read_bytes", c.m_SelfReadBytes);
        j.KeyUInt("self_written_bytes", c.m_SelfWrittenBytes);
        j.KeyUInt("lines", c.m_InclLines);
        j.KeyUInt("used_bytes", c.m_InclUsedBytes);
        j.Key("density_histogram");
        j.BeginArray();
        for (uint64_t b : c.m_InclUtil)
          j.UInt(b);
        j.EndArray();
        j.Key("self_density_histogram");
        j.BeginArray();
        for (uint64_t b : c.m_SelfUtil)
          j.UInt(b);
        j.EndArray();
        j.Key("lines_log2_histogram");
        j.BeginArray();
        for (uint64_t b : c.m_InclLinesLog2)
          j.UInt(b);
        j.EndArray();
        j.Key("self_line_used_bytes");
        j.BeginArray();
        for (uint64_t b : c.m_SelfLineBytes)
          j.UInt(b);
        j.EndArray();
      }
      j.EndObject();
    }

    void WriteFunctionBrief(JsonWriter& j, const Model& m, const Function& f)
    {
      (void)m;
      j.KeyString("name", f.m_Name);
      j.KeyString("module", f.m_Module);
      j.KeyString("file", f.m_File);
      j.KeyUInt("line", f.m_FirstLine);
      j.KeyUInt("instructions", f.m_Self.m_Instructions);
      j.KeyUInt("l2_data_misses", f.m_Self.m_L2DMisses);
      j.Key("memory");
      WriteFill(j, f.m_Self.m_Fill[kLevelMemory], &f.m_UsedBytes[kLevelMemory], false);
      j.Key("l1");
      WriteFill(j, f.m_Self.m_Fill[kLevelL1], &f.m_UsedBytes[kLevelL1], false);
      if (f.m_CallData.m_Calls || f.m_CallData.m_PartialCalls)
      {
        j.Key("calls");
        WriteCallData(j, f.m_CallData, false);
      }
    }

    void WriteByteUse(JsonWriter& j, const Function& f)
    {
      const uint64_t fills = HistogramFills(f.m_UsedBytes[kLevelMemory]);
      j.BeginArray();
      for (int b = 0; b < 64; ++b)
        j.Number(fills ? double(f.m_ByteUse[b]) / double(fills) : 0.0, 3);
      j.EndArray();
    }

    std::vector<std::pair<uint32_t, const Counters*>> SortedLines(const Function& f, Level level)
    {
      std::vector<std::pair<uint32_t, const Counters*>> lines;
      for (const auto& entry : f.m_Lines)
        lines.emplace_back(entry.first, &entry.second);
      std::sort(lines.begin(), lines.end(), [&](const auto& a, const auto& b)
      {
        const uint64_t wa = a.second->m_Fill[level].WastedBytes();
        const uint64_t wb = b.second->m_Fill[level].WastedBytes();
        if (wa != wb)
          return wa > wb;
        return a.second->m_Instructions > b.second->m_Instructions;
      });
      return lines;
    }

    std::vector<uint32_t> SortedPaths(const Model& m, const Function& f, Level level)
    {
      std::vector<uint32_t> nodes = f.m_TreeNodes;
      std::sort(nodes.begin(), nodes.end(), [&](uint32_t a, uint32_t b)
      {
        const uint64_t wa = m.Tree()[a].m_Self.m_Fill[level].WastedBytes();
        const uint64_t wb = m.Tree()[b].m_Self.m_Fill[level].WastedBytes();
        if (wa != wb)
          return wa > wb;
        return m.Tree()[a].m_Self.m_Instructions > m.Tree()[b].m_Self.m_Instructions;
      });
      return nodes;
    }

    std::string JoinPath(const std::vector<std::string>& path)
    {
      std::string s;
      for (size_t i = 0; i < path.size(); ++i)
        s += (i ? " > " : "") + path[i];
      return s;
    }

    void WriteFunctionDetail(JsonWriter& j, const Model& m, const Function& f, const ReportOptions& o, size_t max_lines, size_t max_paths, bool with_source)
    {
      j.BeginObject();
      WriteFunctionBrief(j, m, f);
      j.KeyUInt("distinct_instructions", f.m_Rips);
      if (f.m_CallData.m_Calls || f.m_CallData.m_PartialCalls)
      {
        j.Key("calls_detail");
        WriteCallData(j, f.m_CallData, true);
      }
      j.Key("histogram_memory");
      j.BeginArray();
      for (uint64_t b : f.m_UsedBytes[kLevelMemory].m_Bins)
        j.UInt(b);
      j.EndArray();
      j.Key("histogram_l1");
      j.BeginArray();
      for (uint64_t b : f.m_UsedBytes[kLevelL1].m_Bins)
        j.UInt(b);
      j.EndArray();
      j.Key("byte_use");
      WriteByteUse(j, f);

      j.Key("lines");
      j.BeginArray();
      size_t emitted = 0;
      for (const auto& entry : SortedLines(f, o.m_Level))
      {
        if (emitted++ == max_lines)
          break;
        const Counters& c = *entry.second;
        j.BeginObject();
        j.KeyUInt("line", entry.first);
        j.KeyUInt("instructions", c.m_Instructions);
        j.KeyUInt("l2_data_misses", c.m_L2DMisses);
        j.KeyUInt("fills", c.m_Fill[o.m_Level].m_Fills);
        j.KeyNumber("utilization", c.m_Fill[o.m_Level].Utilization());
        j.KeyUInt("wasted_bytes", c.m_Fill[o.m_Level].WastedBytes());
        if (with_source)
          j.KeyString("source", Trim(SourceLine(f.m_File, entry.first)));
        j.EndObject();
      }
      j.EndArray();

      j.Key("call_paths");
      j.BeginArray();
      emitted = 0;
      for (uint32_t node : SortedPaths(m, f, o.m_Level))
      {
        if (emitted++ == max_paths)
          break;
        const TreeNode& n = m.Tree()[node];
        j.BeginObject();
        j.Key("path");
        j.BeginArray();
        for (const std::string& name : m.PathOf(node))
          j.String(name);
        j.EndArray();
        j.KeyUInt("instructions", n.m_Self.m_Instructions);
        j.KeyUInt("fills", n.m_Self.m_Fill[o.m_Level].m_Fills);
        j.KeyNumber("utilization", n.m_Self.m_Fill[o.m_Level].Utilization());
        j.KeyUInt("wasted_bytes", n.m_Self.m_Fill[o.m_Level].WastedBytes());
        j.EndObject();
      }
      j.EndArray();
      j.EndObject();
    }

    void WriteTreeNode(JsonWriter& j, const Model& m, uint32_t index, const ReportOptions& o, uint64_t min_fetched, uint32_t depth)
    {
      const TreeNode& n = m.Tree()[index];
      j.BeginObject();
      j.KeyString("name", index == 0 ? std::string("(all threads)") : m.Functions()[n.m_Function].m_Name);
      if (index)
        j.KeyUInt("function", n.m_Function);
      j.KeyUInt("instructions", n.m_Inclusive.m_Instructions);
      j.KeyUInt("self_instructions", n.m_Self.m_Instructions);
      for (uint32_t l = 0; l < kLevelCount; ++l)
      {
        const FillCounters& incl = n.m_Inclusive.m_Fill[l];
        const FillCounters& self = n.m_Self.m_Fill[l];
        j.Key(l == kLevelMemory ? "memory" : "l1");
        j.BeginArray();   // [fills, used_bytes, self_fills, self_used_bytes]
        j.UInt(incl.m_Fills);
        j.UInt(incl.m_UsedBytes);
        j.UInt(self.m_Fills);
        j.UInt(self.m_UsedBytes);
        j.EndArray();
      }

      if (n.m_Calls || n.m_PartialCalls)
      {
        j.Key("calls");
        j.BeginArray();   // [calls, partial calls, inclusive lines, inclusive used bytes]
        j.UInt(n.m_Calls);
        j.UInt(n.m_PartialCalls);
        j.UInt(n.m_CallInclLines);
        j.UInt(n.m_CallInclUsedBytes);
        j.EndArray();
      }

      std::vector<uint32_t> children = n.m_Children;
      std::sort(children.begin(), children.end(), [&](uint32_t a, uint32_t b)
      {
        return m.Tree()[a].m_Inclusive.m_Fill[o.m_Level].FetchedBytes() > m.Tree()[b].m_Inclusive.m_Fill[o.m_Level].FetchedBytes();
      });

      j.Key("children");
      j.BeginArray();
      if (depth < o.m_TreeDepth)
      {
        for (uint32_t c : children)
        {
          const TreeNode& child = m.Tree()[c];
          if (child.m_Inclusive.m_Fill[o.m_Level].FetchedBytes() < min_fetched && child.m_Inclusive.m_Instructions < min_fetched)
            continue;
          WriteTreeNode(j, m, c, o, min_fetched, depth + 1);
        }
      }
      j.EndArray();
      j.EndObject();
    }

    std::string Hex(uint64_t v)
    {
      char text[32];
      snprintf(text, sizeof text, "0x%llx", (unsigned long long)v);
      return text;
    }

    void WriteRegion(JsonWriter& j, const MemoryRegion& r)
    {
      j.BeginObject();
      j.KeyString("name", r.m_Name);
      j.KeyString("kind", RegionKindName(r.m_Kind));
      j.KeyUInt("allocations", r.m_Allocations);
      j.KeyUInt("allocated_bytes", r.m_AllocatedBytes);
      j.KeyUInt("pages", r.m_Pages);
      j.KeyUInt("lines", r.m_Lines);
      j.KeyUInt("touched_bytes", r.m_TouchedBytes);
      j.KeyNumber("touched_share", r.m_AllocatedBytes ? double(r.m_TouchedBytes) / double(r.m_AllocatedBytes) : 0.0);
      j.KeyNumber("density", r.Density());
      j.KeyUInt("reads", r.m_Reads);
      j.KeyUInt("writes", r.m_Writes);
      j.KeyUInt("memory_fills", r.m_MemoryFills);
      if (r.m_Kind == RegionKind::kStack)
        j.KeyInt("core", r.m_Core);
      j.EndObject();
    }

    std::vector<uint32_t> SortedRegions(const MemoryView& v)
    {
      std::vector<uint32_t> order(v.Regions().size());
      for (uint32_t i = 0; i < order.size(); ++i)
        order[i] = i;
      std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return v.Regions()[a].Accesses() > v.Regions()[b].Accesses(); });
      return order;
    }

    void WriteMemory(JsonWriter& j, const MemoryView& v, bool with_pages, size_t max_allocations)
    {
      j.BeginObject();
      j.KeyUInt("touched_pages", v.Pages().size());
      j.KeyUInt("touched_bytes", v.TouchedBytes());
      j.KeyUInt("shared_touched_bytes", v.SharedBytes());
      j.Key("regions");
      j.BeginArray();
      for (const MemoryRegion& r : v.Regions())
        WriteRegion(j, r);
      j.EndArray();

      std::vector<const AllocationView*> allocations;
      for (const AllocationView& a : v.Allocations())
        allocations.push_back(&a);
      std::sort(allocations.begin(), allocations.end(), [](const AllocationView* a, const AllocationView* b)
      {
        return a->m_Reads + a->m_Writes > b->m_Reads + b->m_Writes;
      });
      j.Key("allocations");
      j.BeginArray();
      for (size_t i = 0; i < allocations.size() && i < max_allocations; ++i)
      {
        const AllocationView& a = *allocations[i];
        j.BeginObject();
        j.KeyString("address", Hex(a.m_Address));
        j.KeyUInt("size", a.m_Size);
        j.KeyUInt("region", a.m_Region);
        j.KeyUInt("flags", a.m_Flags);
        j.KeyUInt("lines", a.m_Lines);
        j.KeyUInt("touched_bytes", a.m_TouchedBytes);
        j.KeyUInt("reads", a.m_Reads);
        j.KeyUInt("writes", a.m_Writes);
        j.KeyUInt("memory_fills", a.m_MemoryFills);
        j.EndObject();
      }
      j.EndArray();

      if (with_pages)
      {
        // The busiest pages, in address order. Each page: 64 access levels, 64 touched-byte
        // counts and 64 fill levels (one byte each, base64).
        const size_t kMaxPages = 30000;
        std::vector<const PageView*> pages;
        for (const PageView& p : v.Pages())
          pages.push_back(&p);
        if (pages.size() > kMaxPages)
        {
          std::nth_element(pages.begin(), pages.begin() + kMaxPages, pages.end(), [](const PageView* a, const PageView* b) { return a->m_Accesses > b->m_Accesses; });
          pages.resize(kMaxPages);
          std::sort(pages.begin(), pages.end(), [](const PageView* a, const PageView* b) { return a->m_Address < b->m_Address; });
        }
        j.KeyUInt("pages_in_report", pages.size());
        j.Key("pages");
        j.BeginArray();
        for (const PageView* p : pages)
        {
          uint8_t bytes[192];
          memcpy(bytes, p->m_AccessLevel, 64);
          memcpy(bytes + 64, p->m_UsedBytes, 64);
          memcpy(bytes + 128, p->m_FillLevel, 64);
          j.BeginArray();
          j.String(Hex(p->m_Address));
          j.UInt(p->m_Region);
          j.UInt(p->m_Accesses);
          j.String(Base64(bytes, sizeof bytes));
          j.EndArray();
        }
        j.EndArray();
      }
      j.EndObject();
    }

    // ---- Text pieces -----------------------------------------------------------------------------

    struct Out
    {
      const ReportOptions& m_Options;
      std::string          m_Text;

      bool Markdown() const { return m_Options.m_Format == OutputFormat::kMarkdown; }

      void Heading(const std::string& title, int level = 2)
      {
        if (Markdown())
          m_Text += std::string(size_t(level), '#') + " " + title + "\n\n";
        else
          m_Text += title + "\n";
      }

      void Line(const std::string& text)
      {
        m_Text += Markdown() ? text + "  \n" : "  " + text + "\n";
      }

      void Code(const std::string& text)
      {
        if (Markdown())
          m_Text += "```\n" + text + "```\n";
        else
          m_Text += text;
      }

      void TableOut(const Table& t)
      {
        m_Text += Markdown() ? t.Markdown() : t.Text();
      }

      void Blank()
      {
        m_Text += "\n";
      }
    };

    /// The share of the code with source lines, and a warning when much of the code has none.
    void SymbolCoverage(Out& out, const Model& m)
    {
      const uint64_t total_instructions = m.Totals().m_Instructions;
      const uint64_t total_fills = m.Totals().m_Fill[kLevelMemory].m_Fills;
      if (total_instructions == 0)
        return;
      const std::vector<CodeWithoutLines> code = FindCodeWithoutLines(m);
      uint64_t instructions = 0, fills = 0;
      for (const CodeWithoutLines& c : code)
      {
        instructions += c.m_Instructions;
        fills += c.m_MemoryFills;
      }
      const double instruction_share = ShareOf(instructions, total_instructions);
      const double fill_share = ShareOf(fills, total_fills);
      std::string line = "Symbols: " + FormatPercent(1.0 - instruction_share) + " of the instructions";
      if (total_fills)
        line += " and " + FormatPercent(1.0 - fill_share) + " of the memory fills";
      out.Line(line + " are in code with source lines");
      if (instruction_share < kCodeWithoutLinesWarning && fill_share < kCodeWithoutLinesWarning)
        return;

      std::string modules;
      for (size_t i = 0; i < code.size() && i < 3; ++i)
        modules += std::string(i ? ", " : "") + code[i].m_Module + " " + FormatPercent(ShareOf(code[i].m_Instructions, total_instructions));
      line = "Warning: code without source lines has " + FormatPercent(instruction_share) + " of the instructions";
      if (total_fills)
        line += " and " + FormatPercent(fill_share) + " of the memory fills";
      out.Line(line + " (" + modules + "). Its function names can be wrong: without full debug information, a name can belong to "
               "the nearest public symbol before the code.");
    }

    void CaptureHeader(Out& out, const Model& m)
    {
      const CaptureSummary& s = m.Summary();
      const SerializedCaptureInfo& info = s.m_Info;
      out.Heading("CacheSim capture " + BaseName(s.m_Path), 1);
      if (s.m_HasFillData)
      {
        out.Line("Model " + s.m_Model + " (" + CacheDescription(info) + ")");
        out.Line("Started " + FormatTime(info.m_StartTime) + "   Duration " + FormatDouble(info.m_DurationMicroseconds / 1e6, 1) + " s   Threads " +
                 std::to_string(s.m_Threads.size()) + "   Instructions " + FormatCount(m.Totals().m_Instructions));
        out.Line("Decoder: " + FormatPercent(DecoderCoverage(info), 3) + " of instructions known, " + std::to_string(info.m_UnknownSizeOperands) +
                 " operands without size, " + std::to_string(info.m_BadAddresses) + " bad addresses");
        if (info.m_InvalidInstructions)
          out.Line("Warning: " + std::to_string(info.m_InvalidInstructions) + " instructions were not decoded. Their memory accesses are missing.");
      }
      else
      {
        out.Line("Format version " + std::to_string(s.m_Version) + ": this capture has no fill data. Only the legacy hit and miss counters are available.");
        out.Line("Instructions " + FormatCount(m.Totals().m_Instructions));
      }
      if (!(s.m_Flags & kCaptureSingleCount))
        out.Line("Warning: " + std::string(kOldCountText));
      SymbolCoverage(out, m);
      out.Blank();
    }

    /// Rare fill events of a level, or "" when none occurred.
    std::string FillEventsText(const FillCounters& f)
    {
      std::string text;
      if (f.m_UnusedPrefetches || f.m_StackFills)
        text = "Unused prefetches " + FormatCount(f.m_UnusedPrefetches) + "   Stack fills " + FormatCount(f.m_StackFills);
      if (f.m_Invalidated)
      {
        text += std::string(text.empty() ? "" : "   ") + "Ended by a write of another core " + FormatCount(f.m_Invalidated) + " (" +
                FormatPercent(f.m_Fills ? double(f.m_Invalidated) / double(f.m_Fills) : 0.0) + " of the fills)";
      }
      return text;
    }

    void LevelSummary(Out& out, const Model& m, Level level)
    {
      const FillCounters& f = m.Totals().m_Fill[level];
      const Distribution d = m.TotalUsedBytes(level).Summary();
      out.Heading(level == kLevelMemory ? "Data fetched from memory (memory fills, stack lines not included)" : "L1 data fills");
      out.Line("Fills " + FormatCount(f.m_Fills) + "   Fetched " + FormatBytes(f.FetchedBytes()) + "   Used " + FormatBytes(f.m_UsedBytes) +
               "   Utilization " + FormatPercent(f.Utilization()) + "   Wasted " + FormatBytes(f.WastedBytes()));
      out.Line("Used bytes per fill: " + DistributionText(d));
      const std::string events = FillEventsText(f);
      if (!events.empty())
        out.Line(events);
      out.Blank();
    }

    void HistogramBars(Out& out, const UsedBytesHistogram& h)
    {
      const uint64_t total = HistogramFills(h);
      if (!total)
        return;
      // Buckets keep the chart short: 0, 1, 2, 3-4, 5-8, 9-16, 17-32, 33-63, 64.
      static const uint32_t kEdges[][2] = { { 0, 0 }, { 1, 1 }, { 2, 2 }, { 3, 4 }, { 5, 8 }, { 9, 16 }, { 17, 32 }, { 33, 63 }, { 64, 64 } };
      std::string text;
      for (const auto& edge : kEdges)
      {
        uint64_t n = 0;
        for (uint32_t b = edge[0]; b <= edge[1]; ++b)
          n += h.m_Bins[b];
        const double share = double(n) / double(total);
        char label[16];
        if (edge[0] == edge[1])
          snprintf(label, sizeof label, "%5u B", edge[0]);
        else
          snprintf(label, sizeof label, "%2u-%2u B", edge[0], edge[1]);
        const int bar = int(share * 40.0 + 0.5);
        char line[128];
        snprintf(line, sizeof line, "  %s |%-40s %5.1f %%\n", label, std::string(size_t(bar), '#').c_str(), share * 100.0);
        text += line;
      }
      out.Code(text);
    }

    Table FunctionTable(const Model& m, const std::vector<uint32_t>& ranked, const ReportOptions& o, size_t limit)
    {
      Table t;
      t.AddColumn("#", Table::kRight);
      t.AddColumn("Function", Table::kLeft, 56);
      t.AddColumn("Fills", Table::kRight);
      t.AddColumn("Util", Table::kRight);
      t.AddColumn("Wasted", Table::kRight);
      t.AddColumn("Used B p50/p90/mode", Table::kRight);
      t.AddColumn("Instr", Table::kRight);
      t.AddColumn("Bytes used in line (2 B per char)", Table::kLeft);
      for (size_t i = 0; i < ranked.size() && i < limit; ++i)
      {
        const Function& f = m.Functions()[ranked[i]];
        const FillCounters& fill = f.m_Self.m_Fill[o.m_Level];
        const std::string strip = o.m_Level == kLevelMemory ? ByteStrip(f.m_ByteUse, HistogramFills(f.m_UsedBytes[kLevelMemory])) : std::string("-");
        t.AddRow({ std::to_string(i + 1), f.m_Name, FormatCount(fill.m_Fills), FormatPercent(fill.Utilization()),
                   FormatBytes(fill.WastedBytes()), ShortDistribution(f.m_UsedBytes[o.m_Level].Summary()),
                   FormatCount(f.m_Self.m_Instructions), o.m_Format == OutputFormat::kMarkdown ? "`" + strip + "`" : strip });
      }
      return t;
    }

    std::string Legend()
    {
      return "Util = used bytes / fetched bytes. Wasted = fetched bytes that nobody used. Used B = used bytes per fill.\n"
             "Byte strip: '#' >= 50 % of fills use these bytes, '+' >= 10 %, '.' some, '_' none.\n";
    }
  }

  bool ParseSortKey(const std::string& text, SortKey* key)
  {
    static const std::pair<const char*, SortKey> kNames[] =
    {
      { "wasted", SortKey::kWasted }, { "fills", SortKey::kFills }, { "util", SortKey::kUtilization },
      { "utilization", SortKey::kUtilization }, { "fetched", SortKey::kFetched }, { "instructions", SortKey::kInstructions },
      { "misses", SortKey::kMisses }, { "prefetch", SortKey::kUnusedPrefetches },
      { "invalidated", SortKey::kInvalidated }, { "sharing", SortKey::kInvalidated },
    };
    for (const auto& n : kNames)
    {
      if (text == n.first)
      {
        *key = n.second;
        return true;
      }
    }
    return false;
  }

  const char* SortKeyName(SortKey key)
  {
    switch (key)
    {
    case SortKey::kWasted:            return "wasted";
    case SortKey::kFills:             return "fills";
    case SortKey::kUtilization:       return "util";
    case SortKey::kFetched:           return "fetched";
    case SortKey::kInstructions:      return "instructions";
    case SortKey::kMisses:            return "misses";
    case SortKey::kUnusedPrefetches:  return "prefetch";
    case SortKey::kInvalidated:       return "invalidated";
    }
    return "wasted";
  }

  std::string SourceLine(const std::string& file, uint32_t line)
  {
    if (file.empty() || line == 0)
      return std::string();
    const std::vector<std::string>* lines = s_Sources.Get(file);
    if (!lines || line > lines->size())
      return std::string();
    return (*lines)[line - 1];
  }

  std::vector<uint32_t> RankFunctions(const Model& m, const ReportOptions& o)
  {
    std::vector<uint32_t> ranked;
    for (const Function& f : m.Functions())
    {
      const FillCounters& fill = f.m_Self.m_Fill[o.m_Level];
      if (o.m_Sort == SortKey::kUtilization && fill.m_Fills < o.m_MinFills)
        continue;
      if (!f.m_Self.m_Instructions && !fill.m_Fills)
        continue;
      ranked.push_back(f.m_Index);
    }
    std::stable_sort(ranked.begin(), ranked.end(), [&](uint32_t a, uint32_t b)
    {
      return SortValue(m.Functions()[a], o) > SortValue(m.Functions()[b], o);
    });
    return ranked;
  }

  std::string ReportSummary(const Model& m, const ReportOptions& o, const MemoryView* memory)
  {
    if (o.m_Format == OutputFormat::kJson)
    {
      JsonWriter j;
      j.BeginObject();
      j.KeyString("schema", "cachesim-report/1");
      j.KeyString("view", "summary");
      j.Key("capture");
      WriteCapture(j, m);
      j.Key("totals");
      j.BeginObject();
      j.Key("memory");
      WriteFill(j, m.Totals().m_Fill[kLevelMemory], &m.TotalUsedBytes(kLevelMemory), true);
      j.Key("l1");
      WriteFill(j, m.Totals().m_Fill[kLevelL1], &m.TotalUsedBytes(kLevelL1), true);
      WriteCallTotals(j, m);
      j.EndObject();
      j.KeyString("sort", SortKeyName(o.m_Sort));
      j.KeyString("level", LevelName(o.m_Level));
      j.Key("functions");
      j.BeginArray();
      const std::vector<uint32_t> ranked = RankFunctions(m, o);
      for (size_t i = 0; i < ranked.size() && i < std::min<size_t>(o.m_Limit, 15); ++i)
      {
        j.BeginObject();
        j.KeyUInt("rank", i + 1);
        WriteFunctionBrief(j, m, m.Functions()[ranked[i]]);
        j.EndObject();
      }
      j.EndArray();
      j.Key("definitions");
      WriteDefinitions(j);
      j.EndObject();
      return j.Text() + "\n";
    }

    Out out{ o, std::string() };
    CaptureHeader(out, m);
    if (m.Summary().m_HasFillData)
    {
      LevelSummary(out, m, kLevelMemory);
      LevelSummary(out, m, kLevelL1);
      out.Heading("Used bytes per " + LevelTitle(o.m_Level).substr(0, LevelTitle(o.m_Level).size() - 1) + " (share of fills)");
      HistogramBars(out, m.TotalUsedBytes(o.m_Level));
      out.Blank();
    }

    if (const uint64_t lost = m.Totals().m_Fill[kLevelL1].m_Invalidated)
    {
      ReportOptions sharing = o;
      sharing.m_Sort = SortKey::kInvalidated;
      sharing.m_Level = kLevelL1;
      const std::vector<uint32_t> ranked = RankFunctions(m, sharing);
      Table t;
      t.AddColumn("Function", Table::kLeft, 56);
      t.AddColumn("Lost fills", Table::kRight);
      t.AddColumn("Of its L1 fills", Table::kRight);
      t.AddColumn("Used B p50", Table::kRight);
      for (size_t i = 0; i < ranked.size() && i < 5; ++i)
      {
        const Function& f = m.Functions()[ranked[i]];
        const FillCounters& fill = f.m_Self.m_Fill[kLevelL1];
        if (!fill.m_Invalidated)
          break;
        const Distribution d = f.m_UsedBytes[kLevelL1].Summary();
        t.AddRow({ f.m_Name, FormatCount(fill.m_Invalidated), FormatPercent(double(fill.m_Invalidated) / double(fill.m_Fills)),
                   d.m_Count ? std::to_string(d.m_P50) : std::string("-") });
      }
      out.Heading("Sharing between cores (L1 fills that a write of another core ended)");
      out.Line(FormatCount(lost) + " of " + FormatCount(m.Totals().m_Fill[kLevelL1].m_Fills) + " L1 data fills");
      out.TableOut(t);
      out.Line("Few used bytes per fill: the cores write different bytes of one line (false sharing). Many: they share the data.");
      out.Blank();
    }

    if (m.Summary().m_HasCallData)
    {
      const SerializedCallInfo& ci = m.Summary().m_CallInfo;
      out.Heading("Calls (data lines that each call touched)");
      out.Line("Complete calls " + FormatCount(ci.m_Calls) + "   Partial " + FormatCount(ci.m_PartialCalls) + "   Call paths " + FormatCount(ci.m_Paths) +
               "   Max depth " + std::to_string(ci.m_MaxDepth) + "   Return mismatches " + FormatCount(ci.m_Mismatches) +
               "   Tail calls " + FormatCount(ci.m_TailCalls));
      out.Line("Per-call view: CacheSimReport <capture> calls");
      out.Blank();
    }

    if (memory && memory->HasData())
    {
      out.Heading("Memory view");
      out.Line(FormatCount(memory->Pages().size()) + " pages touched, " + FormatBytes(memory->TouchedBytes()) + " of them used, " +
               FormatCount(memory->Allocations().size()) + " tracked allocations on these pages");
      out.Line("By owner: CacheSimReport <capture> memory");
      out.Blank();
    }

    out.Heading("Top functions by " + std::string(SortKeyName(o.m_Sort)) + " (" + LevelTitle(o.m_Level) + ")");
    out.TableOut(FunctionTable(m, RankFunctions(m, o), o, std::min<size_t>(o.m_Limit, 15)));
    out.Blank();
    out.Code(Legend());
    out.Line("Details: CacheSimReport <capture> function <name>   Call tree: CacheSimReport <capture> tree");
    return out.m_Text;
  }

  std::string ReportTop(const Model& m, const ReportOptions& o)
  {
    const std::vector<uint32_t> ranked = RankFunctions(m, o);
    if (o.m_Format == OutputFormat::kJson)
    {
      JsonWriter j;
      j.BeginObject();
      j.KeyString("schema", "cachesim-report/1");
      j.KeyString("view", "top");
      j.KeyString("capture", m.Summary().m_Path);
      j.KeyString("sort", SortKeyName(o.m_Sort));
      j.KeyString("level", LevelName(o.m_Level));
      j.KeyUInt("total_functions", ranked.size());
      j.Key("functions");
      j.BeginArray();
      for (size_t i = 0; i < ranked.size() && i < o.m_Limit; ++i)
      {
        j.BeginObject();
        j.KeyUInt("rank", i + 1);
        WriteFunctionBrief(j, m, m.Functions()[ranked[i]]);
        j.EndObject();
      }
      j.EndArray();
      j.EndObject();
      return j.Text() + "\n";
    }

    Out out{ o, std::string() };
    out.Heading("Top functions by " + std::string(SortKeyName(o.m_Sort)) + " (" + LevelTitle(o.m_Level) + "), " +
                std::to_string(std::min<size_t>(o.m_Limit, ranked.size())) + " of " + std::to_string(ranked.size()));
    out.TableOut(FunctionTable(m, ranked, o, o.m_Limit));
    out.Blank();
    out.Code(Legend());
    return out.m_Text;
  }

  std::string ReportFunction(const Model& m, uint32_t function, const ReportOptions& o)
  {
    const Function& f = m.Functions()[function];
    if (o.m_Format == OutputFormat::kJson)
    {
      JsonWriter j;
      j.BeginObject();
      j.KeyString("schema", "cachesim-report/1");
      j.KeyString("view", "function");
      j.KeyString("capture", m.Summary().m_Path);
      j.KeyString("level", LevelName(o.m_Level));
      j.Key("function");
      WriteFunctionDetail(j, m, f, o, 40, 20, o.m_ShowSource);
      j.EndObject();
      return j.Text() + "\n";
    }

    Out out{ o, std::string() };
    out.Heading("Function " + f.m_Name, 1);
    std::string where = f.m_Module;
    if (!f.m_File.empty())
      where += "   " + f.m_File + ":" + std::to_string(f.m_FirstLine);
    out.Line(where);
    out.Line("Instructions " + FormatCount(f.m_Self.m_Instructions) + "   Distinct instructions " + std::to_string(f.m_Rips) +
             "   L2 data misses " + FormatCount(f.m_Self.m_L2DMisses));
    out.Blank();

    for (Level level : { kLevelMemory, kLevelL1 })
    {
      const FillCounters& fill = f.m_Self.m_Fill[level];
      out.Heading(level == kLevelMemory ? "Memory fills" : "L1 data fills", 2);
      out.Line("Fills " + FormatCount(fill.m_Fills) + "   Fetched " + FormatBytes(fill.FetchedBytes()) + "   Used " + FormatBytes(fill.m_UsedBytes) +
               "   Utilization " + FormatPercent(fill.Utilization()) + "   Wasted " + FormatBytes(fill.WastedBytes()) +
               "   Written " + FormatBytes(fill.m_WrittenBytes));
      out.Line("Used bytes per fill: " + DistributionText(f.m_UsedBytes[level].Summary()));
      const std::string events = FillEventsText(fill);
      if (!events.empty())
        out.Line(events);
      out.Blank();
    }

    const CallCounters& calls = f.m_CallData;
    if (calls.m_Calls || calls.m_PartialCalls)
    {
      out.Heading("Per call (data lines that one call touched, with callees unless marked own)", 2);
      out.Line("Calls " + FormatCount(calls.m_Calls) + "   Partial " + FormatCount(calls.m_PartialCalls) + "   Instructions per call " +
               (calls.m_Calls ? FormatCount(calls.m_Instructions / calls.m_Calls) : std::string("-")));
      if (calls.m_Calls)
      {
        out.Line("Lines per call: mean " + FormatDouble(calls.MeanInclLines(), calls.MeanInclLines() >= 100 ? 0 : 1) + "   max " + std::to_string(calls.m_MaxInclLines) +
                 "   Unused bytes per call " + FormatBytes(calls.InclUnusedBytes() / calls.m_Calls));
        out.Line("Density per call: " + FractionDistributionText(Summarize(calls.m_InclUtil, 65)) + "   all calls " + FormatPercent(calls.InclDensity()));
        out.Line("Own density per call: " + FractionDistributionText(Summarize(calls.m_SelfUtil, 65)) + "   all calls " + FormatPercent(calls.SelfDensity()));
      }
      out.Blank();
    }

    out.Heading("Used bytes per " + LevelTitle(o.m_Level).substr(0, LevelTitle(o.m_Level).size() - 1));
    HistogramBars(out, f.m_UsedBytes[o.m_Level]);
    out.Blank();

    const uint64_t memory_fills = HistogramFills(f.m_UsedBytes[kLevelMemory]);
    if (memory_fills)
    {
      out.Heading("Bytes used in a fetched line (memory fills; offset 0 to 63, 2 bytes per char)");
      out.Code("  " + ByteStrip(f.m_ByteUse, memory_fills) + "\n");
      std::string ranges;
      int start = -1;
      for (int b = 0; b <= 64; ++b)
      {
        const bool hot = b < 64 && double(f.m_ByteUse[b]) / double(memory_fills) >= 0.10;
        if (hot && start < 0)
          start = b;
        if (!hot && start >= 0)
        {
          uint64_t peak = 0;
          for (int k = start; k < b; ++k)
            peak = std::max(peak, f.m_ByteUse[k]);
          ranges += (ranges.empty() ? "" : ", ") + std::string("bytes ") + std::to_string(start) + "-" + std::to_string(b - 1) + " (" +
                    FormatPercent(double(peak) / double(memory_fills), 0) + ")";
          start = -1;
        }
      }
      out.Line("Used by at least 10 % of fills: " + (ranges.empty() ? std::string("none") : ranges));
      out.Blank();
    }

    Table lines;
    lines.AddColumn("Line", Table::kRight);
    lines.AddColumn("Fills", Table::kRight);
    lines.AddColumn("Util", Table::kRight);
    lines.AddColumn("Wasted", Table::kRight);
    lines.AddColumn("Instr", Table::kRight);
    lines.AddColumn("Source", Table::kLeft, 80);
    size_t emitted = 0;
    for (const auto& entry : SortedLines(f, o.m_Level))
    {
      if (emitted++ == 15)
        break;
      const FillCounters& fill = entry.second->m_Fill[o.m_Level];
      lines.AddRow({ std::to_string(entry.first), FormatCount(fill.m_Fills), FormatPercent(fill.Utilization()), FormatBytes(fill.WastedBytes()),
                     FormatCount(entry.second->m_Instructions), o.m_ShowSource ? Trim(SourceLine(f.m_File, entry.first)) : std::string() });
    }
    out.Heading("Source lines by wasted bytes (" + LevelTitle(o.m_Level) + ")");
    out.TableOut(lines);
    out.Blank();

    Table paths;
    paths.AddColumn("Wasted", Table::kRight);
    paths.AddColumn("Util", Table::kRight);
    paths.AddColumn("Instr", Table::kRight);
    paths.AddColumn("Call path", Table::kLeft, 140);
    emitted = 0;
    for (uint32_t node : SortedPaths(m, f, o.m_Level))
    {
      if (emitted++ == 10)
        break;
      const TreeNode& n = m.Tree()[node];
      const FillCounters& fill = n.m_Self.m_Fill[o.m_Level];
      paths.AddRow({ FormatBytes(fill.WastedBytes()), FormatPercent(fill.Utilization()), FormatCount(n.m_Self.m_Instructions), JoinPath(m.PathOf(node)) });
    }
    out.Heading("Call paths of this function (self counters)");
    out.TableOut(paths);
    out.Blank();
    out.Code(Legend());
    return out.m_Text;
  }

  std::string ReportTree(const Model& m, const ReportOptions& o)
  {
    const uint64_t total = m.Tree()[0].m_Inclusive.m_Fill[o.m_Level].FetchedBytes();
    const uint64_t total_instructions = m.Tree()[0].m_Inclusive.m_Instructions;
    const uint64_t min_fetched = uint64_t(double(total) * o.m_MinShare);

    if (o.m_Format == OutputFormat::kJson)
    {
      JsonWriter j;
      j.BeginObject();
      j.KeyString("schema", "cachesim-report/1");
      j.KeyString("view", "tree");
      j.KeyString("capture", m.Summary().m_Path);
      j.KeyString("level", LevelName(o.m_Level));
      j.KeyNumber("min_share", o.m_MinShare);
      j.KeyString("fill_arrays", "[inclusive fills, inclusive used bytes, self fills, self used bytes]");
      j.Key("root");
      WriteTreeNode(j, m, 0, o, std::max<uint64_t>(min_fetched, 1), 0);
      j.EndObject();
      return j.Text() + "\n";
    }

    Table t;
    t.AddColumn("Wasted", Table::kRight);
    t.AddColumn("Util", Table::kRight);
    t.AddColumn("Fetched", Table::kRight);
    t.AddColumn("Self wasted", Table::kRight);
    t.AddColumn("Instr", Table::kRight);
    t.AddColumn("Function", Table::kLeft);

    struct Item { uint32_t m_Node; uint32_t m_Depth; };
    std::vector<Item> stack;
    stack.push_back({ 0, 0 });
    size_t rows = 0;
    const size_t max_rows = std::max<size_t>(o.m_Limit * 8, 200);
    while (!stack.empty() && rows < max_rows)
    {
      const Item item = stack.back();
      stack.pop_back();
      const TreeNode& n = m.Tree()[item.m_Node];
      const FillCounters& incl = n.m_Inclusive.m_Fill[o.m_Level];
      const FillCounters& self = n.m_Self.m_Fill[o.m_Level];
      const std::string name = item.m_Node == 0 ? std::string("(all threads)") : m.Functions()[n.m_Function].m_Name;
      t.AddRow({ FormatBytes(incl.WastedBytes()), FormatPercent(incl.Utilization()), FormatBytes(incl.FetchedBytes()), FormatBytes(self.WastedBytes()),
                 FormatCount(n.m_Inclusive.m_Instructions), std::string(item.m_Depth * 2, ' ') + Ellipsize(name, 90) });
      ++rows;

      if (item.m_Depth >= o.m_TreeDepth)
        continue;
      std::vector<uint32_t> children;
      for (uint32_t c : n.m_Children)
      {
        const TreeNode& child = m.Tree()[c];
        const bool big_fill = child.m_Inclusive.m_Fill[o.m_Level].FetchedBytes() >= std::max<uint64_t>(min_fetched, 1);
        const bool big_work = double(child.m_Inclusive.m_Instructions) >= double(total_instructions) * o.m_MinShare * 4;
        if (big_fill || big_work)
          children.push_back(c);
      }
      std::sort(children.begin(), children.end(), [&](uint32_t a, uint32_t b)
      {
        return m.Tree()[a].m_Inclusive.m_Fill[o.m_Level].FetchedBytes() < m.Tree()[b].m_Inclusive.m_Fill[o.m_Level].FetchedBytes();
      });
      for (uint32_t c : children)
        stack.push_back({ c, item.m_Depth + 1 });
    }

    Out out{ o, std::string() };
    out.Heading("Call tree (" + LevelTitle(o.m_Level) + ", inclusive). Hidden: nodes below " + FormatPercent(o.m_MinShare) + " of fetched bytes.");
    out.TableOut(t);
    out.Blank();
    out.Code(Legend());
    return out.m_Text;
  }

  std::string ReportLines(const Model& m, uint32_t function, const ReportOptions& o)
  {
    const Function& f = m.Functions()[function];
    uint32_t first = ~0u, last = 0;
    for (const auto& entry : f.m_Lines)
    {
      if (!entry.first)
        continue;
      first = std::min(first, entry.first);
      last = std::max(last, entry.first);
    }

    if (o.m_Format == OutputFormat::kJson)
    {
      JsonWriter j;
      j.BeginObject();
      j.KeyString("schema", "cachesim-report/1");
      j.KeyString("view", "lines");
      j.KeyString("function", f.m_Name);
      j.KeyString("file", f.m_File);
      j.KeyString("level", LevelName(o.m_Level));
      j.Key("lines");
      j.BeginArray();
      for (const auto& entry : f.m_Lines)
      {
        const FillCounters& fill = entry.second.m_Fill[o.m_Level];
        j.BeginObject();
        j.KeyUInt("line", entry.first);
        j.KeyUInt("instructions", entry.second.m_Instructions);
        j.KeyUInt("fills", fill.m_Fills);
        j.KeyNumber("utilization", fill.Utilization());
        j.KeyUInt("wasted_bytes", fill.WastedBytes());
        j.KeyUInt("l2_data_misses", entry.second.m_L2DMisses);
        j.KeyString("source", SourceLine(f.m_File, entry.first));
        j.EndObject();
      }
      j.EndArray();
      j.EndObject();
      return j.Text() + "\n";
    }

    Out out{ o, std::string() };
    out.Heading("Annotated source of " + f.m_Name + " (" + LevelTitle(o.m_Level) + ")", 1);
    out.Line(f.m_File.empty() ? std::string("No source file in the symbols.") : f.m_File);
    out.Blank();
    if (first == ~0u)
      return out.m_Text;

    std::string text;
    const uint32_t from = first > 3 ? first - 3 : 1;
    for (uint32_t line = from; line <= last + 2; ++line)
    {
      auto it = f.m_Lines.find(line);
      char metrics[96] = "";
      if (it != f.m_Lines.end())
      {
        const FillCounters& fill = it->second.m_Fill[o.m_Level];
        if (fill.m_Fills)
          snprintf(metrics, sizeof metrics, "%9s %6s %9s %8s", FormatCount(fill.m_Fills).c_str(), FormatPercent(fill.Utilization(), 0).c_str(),
                   FormatBytes(fill.WastedBytes()).c_str(), FormatCount(it->second.m_Instructions).c_str());
        else
          snprintf(metrics, sizeof metrics, "%9s %6s %9s %8s", "", "", "", FormatCount(it->second.m_Instructions).c_str());
      }
      else
      {
        snprintf(metrics, sizeof metrics, "%9s %6s %9s %8s", "", "", "", "");
      }
      char prefix[160];
      snprintf(prefix, sizeof prefix, "%s %5u | ", metrics, line);
      text += prefix + SourceLine(f.m_File, line) + "\n";
    }
    char header[160];
    snprintf(header, sizeof header, "%9s %6s %9s %8s %5s |\n", "Fills", "Util", "Wasted", "Instr", "Line");
    out.Code(header + text);
    return out.m_Text;
  }

  bool ParseCallSortKey(const std::string& text, CallSortKey* key)
  {
    if (text == "unused") { *key = CallSortKey::kUnused; return true; }
    if (text == "calls") { *key = CallSortKey::kCalls; return true; }
    if (text == "density") { *key = CallSortKey::kDensity; return true; }
    if (text == "lines") { *key = CallSortKey::kLines; return true; }
    return false;
  }

  const char* CallSortKeyName(CallSortKey key)
  {
    switch (key)
    {
    case CallSortKey::kUnused:  return "unused";
    case CallSortKey::kCalls:   return "calls";
    case CallSortKey::kDensity: return "density";
    case CallSortKey::kLines:   return "lines";
    }
    return "unused";
  }

  std::vector<uint32_t> RankFunctionsByCalls(const Model& m, const ReportOptions& o)
  {
    std::vector<uint32_t> ranked;
    for (const Function& f : m.Functions())
    {
      if (f.m_CallData.m_Calls >= std::max<uint64_t>(o.m_MinCalls, 1))
        ranked.push_back(f.m_Index);
    }
    auto value = [&](uint32_t i) -> double
    {
      const CallCounters& c = m.Functions()[i].m_CallData;
      switch (o.m_CallSort)
      {
      case CallSortKey::kUnused:  return double(c.InclUnusedBytes());
      case CallSortKey::kCalls:   return double(c.m_Calls);
      case CallSortKey::kDensity: return c.m_InclLines ? -c.InclDensity() : -2.0;
      case CallSortKey::kLines:   return c.MeanInclLines();
      }
      return 0;
    };
    std::stable_sort(ranked.begin(), ranked.end(), [&](uint32_t a, uint32_t b) { return value(a) > value(b); });
    return ranked;
  }

  std::string ReportCalls(const Model& m, const ReportOptions& o)
  {
    const std::vector<uint32_t> ranked = RankFunctionsByCalls(m, o);
    if (o.m_Format == OutputFormat::kJson)
    {
      JsonWriter j;
      j.BeginObject();
      j.KeyString("schema", "cachesim-report/1");
      j.KeyString("view", "calls");
      j.KeyString("capture", m.Summary().m_Path);
      j.KeyString("sort", CallSortKeyName(o.m_CallSort));
      j.KeyBool("has_call_data", m.Summary().m_HasCallData);
      j.KeyUInt("total_functions", ranked.size());
      j.Key("functions");
      j.BeginArray();
      for (size_t i = 0; i < ranked.size() && i < o.m_Limit; ++i)
      {
        const Function& f = m.Functions()[ranked[i]];
        j.BeginObject();
        j.KeyUInt("rank", i + 1);
        j.KeyString("name", f.m_Name);
        j.KeyString("module", f.m_Module);
        j.KeyString("file", f.m_File);
        j.KeyUInt("line", f.m_FirstLine);
        j.Key("calls");
        WriteCallData(j, f.m_CallData, false);
        j.EndObject();
      }
      j.EndArray();
      j.EndObject();
      return j.Text() + "\n";
    }

    Out out{ o, std::string() };
    if (!m.Summary().m_HasCallData)
    {
      out.Line("This capture has no per-call data. Captures from this version of CacheSim have it.");
      return out.m_Text;
    }
    out.Heading("Functions by " + std::string(CallSortKeyName(o.m_CallSort)) + " (per call, " + std::to_string(std::min<size_t>(o.m_Limit, ranked.size())) +
                " of " + std::to_string(ranked.size()) + ")");
    Table t;
    t.AddColumn("#", Table::kRight);
    t.AddColumn("Function", Table::kLeft, 56);
    t.AddColumn("Calls", Table::kRight);
    t.AddColumn("Lines/call", Table::kRight);
    t.AddColumn("Density", Table::kRight);
    t.AddColumn("Per call p10/p50/p90", Table::kRight);
    t.AddColumn("Own density", Table::kRight);
    t.AddColumn("Unused/call", Table::kRight);
    t.AddColumn("Unused total", Table::kRight);
    for (size_t i = 0; i < ranked.size() && i < o.m_Limit; ++i)
    {
      const Function& f = m.Functions()[ranked[i]];
      const CallCounters& c = f.m_CallData;
      const Distribution d = Summarize(c.m_InclUtil, 65);
      char spread[64];
      if (d.m_Count)
        snprintf(spread, sizeof spread, "%.0f / %.0f / %.0f %%", d.m_P10 * 100.0 / 64, d.m_P50 * 100.0 / 64, d.m_P90 * 100.0 / 64);
      else
        snprintf(spread, sizeof spread, "-");
      t.AddRow({ std::to_string(i + 1), f.m_Name, FormatCount(c.m_Calls), FormatDouble(c.MeanInclLines(), c.MeanInclLines() >= 100 ? 0 : 1), c.m_InclLines ? FormatPercent(c.InclDensity()) : "-",
                 spread, c.m_SelfLines ? FormatPercent(c.SelfDensity()) : "-", FormatBytes(c.m_Calls ? c.InclUnusedBytes() / c.m_Calls : 0),
                 FormatBytes(c.InclUnusedBytes()) });
    }
    out.TableOut(t);
    out.Blank();
    out.Code("Lines/call = distinct data lines that one call touched, with callees. Density = used bytes / (lines * 64).\n"
             "Own density = the same for the instructions of the function itself. Unused = bytes in touched lines that the call did not use.\n");
    return out.m_Text;
  }

  std::string ReportMemory(const Model& m, const MemoryView& v, const ReportOptions& o)
  {
    if (o.m_Format == OutputFormat::kJson)
    {
      JsonWriter j;
      j.BeginObject();
      j.KeyString("schema", "cachesim-report/1");
      j.KeyString("view", "memory");
      j.KeyString("capture", m.Summary().m_Path);
      j.KeyBool("has_memory_data", v.HasData());
      if (v.HasData())
      {
        j.Key("memory");
        WriteMemory(j, v, false, o.m_Limit);
      }
      j.EndObject();
      return j.Text() + "\n";
    }

    Out out{ o, std::string() };
    if (!v.HasData())
    {
      out.Line("This capture has no memory view. Captures from this version of CacheSim have it, unless CACHESIM_HEATMAP=0.");
      return out.m_Text;
    }

    out.Heading("Memory view: " + FormatCount(v.Pages().size()) + " pages touched, " + FormatCount(v.Allocations().size()) + " tracked allocations on them");
    Table t;
    t.AddColumn("Owner", Table::kLeft, 48);
    t.AddColumn("Kind", Table::kLeft);
    t.AddColumn("Owned", Table::kRight);
    t.AddColumn("Touched", Table::kRight);
    t.AddColumn("Touched %", Table::kRight);
    t.AddColumn("Lines", Table::kRight);
    t.AddColumn("Density", Table::kRight);
    t.AddColumn("Reads", Table::kRight);
    t.AddColumn("Writes", Table::kRight);
    t.AddColumn("Mem fills", Table::kRight);
    for (uint32_t i : SortedRegions(v))
    {
      const MemoryRegion& r = v.Regions()[i];
      std::string owned = r.m_AllocatedBytes ? FormatBytes(r.m_AllocatedBytes) : std::string("-");
      if (r.m_Kind == RegionKind::kAllocation)
        owned += " in " + FormatCount(r.m_Allocations);
      t.AddRow({ r.m_Name, RegionKindName(r.m_Kind), owned, FormatBytes(r.m_TouchedBytes),
                 r.m_AllocatedBytes ? FormatPercent(double(r.m_TouchedBytes) / double(r.m_AllocatedBytes)) : std::string("-"),
                 FormatCount(r.m_Lines), FormatPercent(r.Density()), FormatCount(r.m_Reads), FormatCount(r.m_Writes), FormatCount(r.m_MemoryFills) });
    }
    out.TableOut(t);
    if (v.SharedBytes())
    {
      out.Line("Address reuse: " + FormatBytes(v.SharedBytes()) + " of touched bytes count for more than one tag. The program freed tracked blocks");
      out.Line("and allocated blocks with another tag at the same addresses. The capture has no time, so these bytes count for each tag.");
    }
    out.Blank();

    std::vector<const AllocationView*> allocations;
    for (const AllocationView& a : v.Allocations())
      allocations.push_back(&a);
    std::sort(allocations.begin(), allocations.end(), [](const AllocationView* a, const AllocationView* b)
    {
      return a->m_Reads + a->m_Writes > b->m_Reads + b->m_Writes;
    });
    Table at;
    at.AddColumn("Address", Table::kLeft);
    at.AddColumn("Size", Table::kRight);
    at.AddColumn("Tag", Table::kLeft, 40);
    at.AddColumn("Lines", Table::kRight);
    at.AddColumn("Touched", Table::kRight);
    at.AddColumn("Density", Table::kRight);
    at.AddColumn("Accesses", Table::kRight);
    at.AddColumn("Mem fills", Table::kRight);
    for (size_t i = 0; i < allocations.size() && i < o.m_Limit; ++i)
    {
      const AllocationView& a = *allocations[i];
      at.AddRow({ Hex(a.m_Address), FormatBytes(a.m_Size), v.Regions()[a.m_Region].m_Name, FormatCount(a.m_Lines), FormatBytes(a.m_TouchedBytes),
                  a.m_Lines ? FormatPercent(double(a.m_TouchedBytes) / double(a.m_Lines * 64)) : std::string("-"),
                  FormatCount(a.m_Reads + a.m_Writes), FormatCount(a.m_MemoryFills) });
    }
    out.Heading("Tracked allocations by accesses");
    out.TableOut(at);
    out.Blank();
    out.Code("Owned = allocated bytes (allocations), image size (modules) or stack size. Touched = bytes that any access used.\n"
             "Density = touched bytes / (touched lines * 64) over the whole capture. Mem fills = lines fetched from memory.\n");
    return out.m_Text;
  }

  void WriteReportJson(JsonWriter& j, const Model& m, const MemoryView* memory, const ReportOptions& o, bool for_html)
  {
    j.BeginObject();
    j.KeyString("schema", "cachesim-report/1");
    j.KeyString("view", "full");
    j.Key("capture");
    WriteCapture(j, m);
    j.Key("definitions");
    WriteDefinitions(j);
    j.Key("totals");
    j.BeginObject();
    j.Key("memory");
    WriteFill(j, m.Totals().m_Fill[kLevelMemory], &m.TotalUsedBytes(kLevelMemory), true);
    j.Key("l1");
    WriteFill(j, m.Totals().m_Fill[kLevelL1], &m.TotalUsedBytes(kLevelL1), true);
    j.KeyUInt("instructions", m.Totals().m_Instructions);
    j.KeyUInt("l2_data_misses", m.Totals().m_L2DMisses);
    WriteCallTotals(j, m);
    j.EndObject();

    // Functions: all with fills or work, detailed for the top ones.
    ReportOptions rank_options = o;
    rank_options.m_Sort = SortKey::kWasted;
    const std::vector<uint32_t> ranked = RankFunctions(m, rank_options);
    const size_t max_functions = for_html ? 3000 : 1000;
    const size_t detailed = for_html ? 300 : 100;
    j.Key("functions");
    j.BeginArray();
    for (size_t i = 0; i < ranked.size() && i < max_functions; ++i)
    {
      const Function& f = m.Functions()[ranked[i]];
      if (i < detailed)
      {
        WriteFunctionDetail(j, m, f, o, 30, 12, true);
      }
      else
      {
        j.BeginObject();
        WriteFunctionBrief(j, m, f);
        j.EndObject();
      }
    }
    j.EndArray();

    const uint64_t total = m.Tree()[0].m_Inclusive.m_Fill[o.m_Level].FetchedBytes();
    ReportOptions tree_options = o;
    tree_options.m_TreeDepth = 40;
    j.Key("tree");
    WriteTreeNode(j, m, 0, tree_options, std::max<uint64_t>(uint64_t(double(total) * (for_html ? 0.001 : 0.005)), 1), 0);
    if (memory && memory->HasData())
    {
      j.Key("memory");
      WriteMemory(j, *memory, for_html, for_html ? 5000 : 1000);
    }
    j.EndObject();
  }

  // ---- Compare view ------------------------------------------------------------------------------

  namespace
  {
    /// A function of the compare view. A null side means that the capture does not have it.
    struct FunctionPair
    {
      const Function* m_Base = nullptr;
      const Function* m_Current = nullptr;
      double          m_Change = 0.0;   ///< Current minus base value of the sort key.
    };

    struct RegionPair
    {
      const MemoryRegion* m_Base = nullptr;
      const MemoryRegion* m_Current = nullptr;
    };

    const char* PairStatus(const void* base, const void* current)
    {
      return !base ? "new" : !current ? "gone" : "both";
    }

    int64_t Difference(uint64_t base, uint64_t current)
    {
      return int64_t(current) - int64_t(base);
    }

    uint64_t Magnitude(int64_t v)
    {
      return v < 0 ? uint64_t(-v) : uint64_t(v);
    }

    std::string SignedCount(int64_t v)
    {
      return v ? std::string(v < 0 ? "-" : "+") + FormatCount(Magnitude(v)) : std::string("0");
    }

    std::string SignedBytes(int64_t v)
    {
      return v ? std::string(v < 0 ? "-" : "+") + FormatBytes(Magnitude(v)) : std::string("0 B");
    }

    /// A change of a fraction, in percentage points.
    std::string SignedPoints(double v)
    {
      char text[32];
      snprintf(text, sizeof text, "%+.1f pts", v * 100.0);
      return text;
    }

    std::string RelativeChange(uint64_t base, uint64_t current)
    {
      if (!base)
        return current ? " (new)" : "";
      char text[32];
      snprintf(text, sizeof text, " (%+.1f %%)", (double(current) - double(base)) * 100.0 / double(base));
      return text;
    }

    std::string CountChange(uint64_t base, uint64_t current)
    {
      return SignedCount(Difference(base, current)) + (base == current ? "" : RelativeChange(base, current));
    }

    std::string BytesChange(uint64_t base, uint64_t current)
    {
      return SignedBytes(Difference(base, current)) + (base == current ? "" : RelativeChange(base, current));
    }

    /// Value of the sort key for one side. Utilization has no value below options.m_MinFills fills.
    bool CompareValue(const Function* f, const ReportOptions& o, double* value)
    {
      *value = 0.0;
      if (!f)
        return o.m_Sort != SortKey::kUtilization;
      if (o.m_Sort == SortKey::kUtilization)
      {
        const FillCounters& fill = f->m_Self.m_Fill[o.m_Level];
        *value = fill.Utilization();
        return fill.m_Fills >= o.m_MinFills;
      }
      *value = SortValue(*f, o);
      return true;
    }

    bool HasActivity(const Function& f)
    {
      return f.m_Self.m_Instructions || f.m_Self.m_Fill[kLevelMemory].m_Fills || f.m_Self.m_Fill[kLevelL1].m_Fills;
    }

    /// Functions of both captures, matched by name, with the largest changes first.
    std::vector<FunctionPair> PairFunctions(const Model& base, const Model& current, const ReportOptions& o)
    {
      std::vector<FunctionPair> pairs;
      std::unordered_map<std::string, size_t> by_name;
      for (const Function& f : base.Functions())
      {
        if (!HasActivity(f))
          continue;
        by_name.emplace(f.m_Name, pairs.size());
        pairs.push_back({ &f, nullptr, 0.0 });
      }
      for (const Function& f : current.Functions())
      {
        if (!HasActivity(f))
          continue;
        auto it = by_name.find(f.m_Name);
        if (it != by_name.end())
          pairs[it->second].m_Current = &f;
        else
          pairs.push_back({ nullptr, &f, 0.0 });
      }
      for (FunctionPair& p : pairs)
      {
        double b = 0.0, c = 0.0;
        const bool has_base = CompareValue(p.m_Base, o, &b);
        const bool has_current = CompareValue(p.m_Current, o, &c);
        p.m_Change = has_base && has_current ? c - b : 0.0;
      }
      std::stable_sort(pairs.begin(), pairs.end(), [](const FunctionPair& a, const FunctionPair& b)
      {
        return fabs(a.m_Change) > fabs(b.m_Change);
      });
      return pairs;
    }

    /// Thread IDs change from run to run, so stacks match by the simulated core.
    std::string RegionKey(const MemoryRegion& r)
    {
      if (r.m_Kind == RegionKind::kStack)
        return "stack:" + std::to_string(r.m_Core);
      return std::string(RegionKindName(r.m_Kind)) + ":" + r.m_Name;
    }

    int64_t TouchedChange(const RegionPair& p)
    {
      return Difference(p.m_Base ? p.m_Base->m_TouchedBytes : 0, p.m_Current ? p.m_Current->m_TouchedBytes : 0);
    }

    std::vector<RegionPair> PairRegions(const MemoryView& base, const MemoryView& current)
    {
      std::vector<RegionPair> pairs;
      std::unordered_map<std::string, size_t> by_key;
      for (const MemoryRegion& r : base.Regions())
      {
        by_key.emplace(RegionKey(r), pairs.size());
        pairs.push_back({ &r, nullptr });
      }
      for (const MemoryRegion& r : current.Regions())
      {
        auto it = by_key.find(RegionKey(r));
        if (it != by_key.end() && !pairs[it->second].m_Current)
          pairs[it->second].m_Current = &r;
        else
          pairs.push_back({ nullptr, &r });
      }
      std::stable_sort(pairs.begin(), pairs.end(), [](const RegionPair& a, const RegionPair& b)
      {
        return Magnitude(TouchedChange(a)) > Magnitude(TouchedChange(b));
      });
      return pairs;
    }

    /// Conditions that make the numbers of the two captures less comparable.
    std::vector<std::string> CompareWarnings(const Model& base, const Model& current)
    {
      std::vector<std::string> warnings;
      const CaptureSummary& b = base.Summary();
      const CaptureSummary& c = current.Summary();
      if (!b.m_HasFillData || !c.m_HasFillData)
        warnings.push_back("A capture has no fill data (format version 2). Only the instruction counts are comparable.");
      if (b.m_Model != c.m_Model)
        warnings.push_back("The captures use different CPU models (" + b.m_Model + ", " + c.m_Model + "). The fill numbers are not comparable.");
      const double bi = double(base.Totals().m_Instructions);
      const double ci = double(current.Totals().m_Instructions);
      bool same_work_after_halving = false;
      if ((b.m_Flags ^ c.m_Flags) & kCaptureSingleCount)
      {
        const bool base_is_old = !(b.m_Flags & kCaptureSingleCount);
        warnings.push_back(std::string(base_is_old ? "The base" : "The current") +
                           " capture comes from CacheSim 4423c3e or earlier. On Windows 11 build 26200 its instruction, read and write "
                           "counts are two times too high, so their changes are not correct. The fill numbers are comparable.");
        const double old_half = (base_is_old ? bi : ci) / 2.0;
        const double other = base_is_old ? ci : bi;
        same_work_after_halving = old_half > 0.0 && fabs(other - old_half) / old_half <= 0.1;
      }
      if (bi > 0.0 && fabs(ci - bi) / bi > 0.1 && !same_work_after_halving)
      {
        warnings.push_back("The instruction counts differ by " + FormatPercent((ci - bi) / bi) + ", so the captures did different work. "
                           "Compare utilization, density and per-call numbers. Counts change with the work.");
      }
      if ((b.m_HasFillData && DecoderCoverage(b.m_Info) < 0.999) || (c.m_HasFillData && DecoderCoverage(c.m_Info) < 0.999))
        warnings.push_back("The decoder coverage of a capture is below 99.9 %. The memory accesses of the unknown instructions are missing.");
      if (b.m_Threads.size() != c.m_Threads.size())
        warnings.push_back("The captures traced different numbers of threads (" + std::to_string(b.m_Threads.size()) + ", " + std::to_string(c.m_Threads.size()) + ").");
      if (b.m_HasCallData != c.m_HasCallData)
        warnings.push_back("Only one capture has per-call data.");
      return warnings;
    }

    void WriteFillChange(JsonWriter& j, const FillCounters& b, const FillCounters& c)
    {
      j.BeginObject();
      j.KeyInt("fills", Difference(b.m_Fills, c.m_Fills));
      j.KeyInt("fetched_bytes", Difference(b.FetchedBytes(), c.FetchedBytes()));
      j.KeyInt("used_bytes", Difference(b.m_UsedBytes, c.m_UsedBytes));
      j.KeyInt("wasted_bytes", Difference(b.WastedBytes(), c.WastedBytes()));
      j.Key("utilization");
      if (b.m_Fills && c.m_Fills)
        j.Number(c.Utilization() - b.Utilization());
      else
        j.Null();
      j.KeyInt("invalidated_fills", Difference(b.m_Invalidated, c.m_Invalidated));
      j.KeyInt("unused_prefetches", Difference(b.m_UnusedPrefetches, c.m_UnusedPrefetches));
      j.EndObject();
    }

    void WriteFunctionSide(JsonWriter& j, const Function* f)
    {
      if (!f)
      {
        j.Null();
        return;
      }
      j.BeginObject();
      j.KeyUInt("instructions", f->m_Self.m_Instructions);
      j.Key("memory");
      WriteFill(j, f->m_Self.m_Fill[kLevelMemory], &f->m_UsedBytes[kLevelMemory], false);
      j.Key("l1");
      WriteFill(j, f->m_Self.m_Fill[kLevelL1], &f->m_UsedBytes[kLevelL1], false);
      if (f->m_CallData.m_Calls || f->m_CallData.m_PartialCalls)
      {
        j.Key("calls");
        WriteCallData(j, f->m_CallData, false);
      }
      j.EndObject();
    }

    void WriteFunctionChange(JsonWriter& j, const Function* base, const Function* current)
    {
      static const Function kNone;
      const Function& b = base ? *base : kNone;
      const Function& c = current ? *current : kNone;
      j.BeginObject();
      j.KeyInt("instructions", Difference(b.m_Self.m_Instructions, c.m_Self.m_Instructions));
      j.Key("memory");
      WriteFillChange(j, b.m_Self.m_Fill[kLevelMemory], c.m_Self.m_Fill[kLevelMemory]);
      j.Key("l1");
      WriteFillChange(j, b.m_Self.m_Fill[kLevelL1], c.m_Self.m_Fill[kLevelL1]);
      j.KeyInt("calls", Difference(b.m_CallData.m_Calls, c.m_CallData.m_Calls));
      j.Key("call_density");
      if (b.m_CallData.m_InclLines && c.m_CallData.m_InclLines)
        j.Number(c.m_CallData.InclDensity() - b.m_CallData.InclDensity());
      else
        j.Null();
      j.Key("lines_per_call");
      if (b.m_CallData.m_Calls && c.m_CallData.m_Calls)
        j.Number(c.m_CallData.MeanInclLines() - b.m_CallData.MeanInclLines(), 1);
      else
        j.Null();
      j.EndObject();
    }

    void WriteTotalsSide(JsonWriter& j, const Model& m)
    {
      j.BeginObject();
      j.KeyUInt("instructions", m.Totals().m_Instructions);
      j.Key("memory");
      WriteFill(j, m.Totals().m_Fill[kLevelMemory], &m.TotalUsedBytes(kLevelMemory), false);
      j.Key("l1");
      WriteFill(j, m.Totals().m_Fill[kLevelL1], &m.TotalUsedBytes(kLevelL1), false);
      WriteCallTotals(j, m);
      j.EndObject();
    }

    void WriteTotalsChange(JsonWriter& j, const Model& base, const Model& current)
    {
      j.BeginObject();
      j.KeyInt("instructions", Difference(base.Totals().m_Instructions, current.Totals().m_Instructions));
      j.Key("memory");
      WriteFillChange(j, base.Totals().m_Fill[kLevelMemory], current.Totals().m_Fill[kLevelMemory]);
      j.Key("l1");
      WriteFillChange(j, base.Totals().m_Fill[kLevelL1], current.Totals().m_Fill[kLevelL1]);
      j.Key("call_density");
      if (base.CallTotals().m_InclLines && current.CallTotals().m_InclLines)
        j.Number(current.CallTotals().InclDensity() - base.CallTotals().InclDensity());
      else
        j.Null();
      j.EndObject();
    }

    void WriteRegionChange(JsonWriter& j, const RegionPair& p)
    {
      static const MemoryRegion kNone;
      const MemoryRegion& b = p.m_Base ? *p.m_Base : kNone;
      const MemoryRegion& c = p.m_Current ? *p.m_Current : kNone;
      j.BeginObject();
      j.KeyInt("touched_bytes", Difference(b.m_TouchedBytes, c.m_TouchedBytes));
      j.KeyInt("lines", Difference(b.m_Lines, c.m_Lines));
      j.KeyInt("reads", Difference(b.m_Reads, c.m_Reads));
      j.KeyInt("writes", Difference(b.m_Writes, c.m_Writes));
      j.KeyInt("memory_fills", Difference(b.m_MemoryFills, c.m_MemoryFills));
      j.Key("density");
      if (b.m_Lines && c.m_Lines)
        j.Number(c.Density() - b.Density());
      else
        j.Null();
      j.EndObject();
    }

    /// The sort key change of a pair, with the unit of the key.
    std::string SortChangeText(const FunctionPair& p, const ReportOptions& o)
    {
      switch (o.m_Sort)
      {
      case SortKey::kWasted:
      case SortKey::kFetched:
        return SignedBytes(int64_t(p.m_Change));
      case SortKey::kUtilization:
        return SignedPoints(p.m_Change);
      default:
        return SignedCount(int64_t(p.m_Change));
      }
    }

    std::string CaptureLabel(const Model& m)
    {
      return BaseName(m.Summary().m_Path);
    }
  }

  std::string ReportCompare(const Model& base, const MemoryView* base_memory, const Model& current,
                            const MemoryView* current_memory, const ReportOptions& o)
  {
    const std::vector<std::string> warnings = CompareWarnings(base, current);
    const std::vector<FunctionPair> pairs = PairFunctions(base, current, o);
    size_t in_both = 0, added = 0, removed = 0;
    for (const FunctionPair& p : pairs)
    {
      if (p.m_Base && p.m_Current)
        ++in_both;
      else if (p.m_Current)
        ++added;
      else
        ++removed;
    }
    const bool with_memory = base_memory && current_memory && base_memory->HasData() && current_memory->HasData();
    std::vector<RegionPair> regions;
    if (with_memory)
      regions = PairRegions(*base_memory, *current_memory);

    if (o.m_Format == OutputFormat::kJson)
    {
      JsonWriter j;
      j.BeginObject();
      j.KeyString("schema", "cachesim-report/1");
      j.KeyString("view", "compare");
      j.KeyString("level", LevelName(o.m_Level));
      j.KeyString("sort", SortKeyName(o.m_Sort));
      j.Key("base");
      WriteCapture(j, base);
      j.Key("current");
      WriteCapture(j, current);
      j.Key("warnings");
      j.BeginArray();
      for (const std::string& w : warnings)
        j.String(w);
      j.EndArray();
      j.Key("totals");
      j.BeginObject();
      j.Key("base");
      WriteTotalsSide(j, base);
      j.Key("current");
      WriteTotalsSide(j, current);
      j.Key("change");
      WriteTotalsChange(j, base, current);
      j.EndObject();
      j.Key("function_counts");
      j.BeginObject();
      j.KeyUInt("both", in_both);
      j.KeyUInt("new", added);
      j.KeyUInt("gone", removed);
      j.EndObject();
      j.KeyUInt("total_functions", pairs.size());
      j.Key("functions");
      j.BeginArray();
      for (size_t i = 0; i < pairs.size() && i < o.m_Limit; ++i)
      {
        const FunctionPair& p = pairs[i];
        const Function& f = p.m_Current ? *p.m_Current : *p.m_Base;
        j.BeginObject();
        j.KeyUInt("rank", i + 1);
        j.KeyString("name", f.m_Name);
        j.KeyString("module", f.m_Module);
        j.KeyString("file", f.m_File);
        j.KeyUInt("line", f.m_FirstLine);
        j.KeyString("status", PairStatus(p.m_Base, p.m_Current));
        j.Key("base");
        WriteFunctionSide(j, p.m_Base);
        j.Key("current");
        WriteFunctionSide(j, p.m_Current);
        j.Key("change");
        WriteFunctionChange(j, p.m_Base, p.m_Current);
        j.EndObject();
      }
      j.EndArray();
      j.KeyBool("has_memory_data", with_memory);
      if (with_memory)
      {
        j.Key("memory");
        j.BeginObject();
        j.KeyUInt("base_touched_bytes", base_memory->TouchedBytes());
        j.KeyUInt("current_touched_bytes", current_memory->TouchedBytes());
        j.KeyInt("touched_bytes_change", Difference(base_memory->TouchedBytes(), current_memory->TouchedBytes()));
        j.Key("regions");
        j.BeginArray();
        for (size_t i = 0; i < regions.size() && i < o.m_Limit; ++i)
        {
          const RegionPair& p = regions[i];
          const MemoryRegion& r = p.m_Current ? *p.m_Current : *p.m_Base;
          j.BeginObject();
          j.KeyString("name", r.m_Name);
          j.KeyString("kind", RegionKindName(r.m_Kind));
          j.KeyString("status", PairStatus(p.m_Base, p.m_Current));
          j.Key("base");
          if (p.m_Base)
            WriteRegion(j, *p.m_Base);
          else
            j.Null();
          j.Key("current");
          if (p.m_Current)
            WriteRegion(j, *p.m_Current);
          else
            j.Null();
          j.Key("change");
          WriteRegionChange(j, p);
          j.EndObject();
        }
        j.EndArray();
        j.EndObject();
      }
      j.EndObject();
      return j.Text() + "\n";
    }

    Out out{ o, std::string() };
    out.Heading("CacheSim compare: " + CaptureLabel(base) + " (base) and " + CaptureLabel(current) + " (current)", 1);
    Table captures;
    captures.AddColumn("", Table::kLeft);
    captures.AddColumn("Capture", Table::kLeft, 56);
    captures.AddColumn("Model", Table::kLeft);
    captures.AddColumn("Instructions", Table::kRight);
    captures.AddColumn("Threads", Table::kRight);
    captures.AddColumn("Decoder", Table::kRight);
    for (const Model* m : { &base, &current })
    {
      const CaptureSummary& s = m->Summary();
      captures.AddRow({ m == &base ? "Base" : "Current", CaptureLabel(*m), s.m_Model, FormatCount(m->Totals().m_Instructions),
                        std::to_string(s.m_Threads.size()), s.m_HasFillData ? FormatPercent(DecoderCoverage(s.m_Info), 3) : std::string("-") });
    }
    out.TableOut(captures);
    for (const std::string& w : warnings)
      out.Line("Warning: " + w);
    out.Blank();

    out.Heading("Totals");
    Table totals;
    totals.AddColumn("Number", Table::kLeft);
    totals.AddColumn("Base", Table::kRight);
    totals.AddColumn("Current", Table::kRight);
    totals.AddColumn("Change", Table::kRight);
    for (Level level : { kLevelMemory, kLevelL1 })
    {
      const FillCounters& b = base.Totals().m_Fill[level];
      const FillCounters& c = current.Totals().m_Fill[level];
      const std::string prefix = level == kLevelMemory ? "Memory" : "L1";
      totals.AddRow({ prefix + " fills", FormatCount(b.m_Fills), FormatCount(c.m_Fills), CountChange(b.m_Fills, c.m_Fills) });
      totals.AddRow({ prefix + " utilization", FormatPercent(b.Utilization()), FormatPercent(c.Utilization()), SignedPoints(c.Utilization() - b.Utilization()) });
      totals.AddRow({ prefix + " wasted", FormatBytes(b.WastedBytes()), FormatBytes(c.WastedBytes()), BytesChange(b.WastedBytes(), c.WastedBytes()) });
    }
    {
      const FillCounters& b = base.Totals().m_Fill[kLevelL1];
      const FillCounters& c = current.Totals().m_Fill[kLevelL1];
      totals.AddRow({ "L1 fills ended by another core", FormatCount(b.m_Invalidated), FormatCount(c.m_Invalidated), CountChange(b.m_Invalidated, c.m_Invalidated) });
    }
    totals.AddRow({ "Instructions", FormatCount(base.Totals().m_Instructions), FormatCount(current.Totals().m_Instructions),
                    CountChange(base.Totals().m_Instructions, current.Totals().m_Instructions) });
    if (base.CallTotals().m_InclLines && current.CallTotals().m_InclLines)
    {
      const double b = base.CallTotals().InclDensity();
      const double c = current.CallTotals().InclDensity();
      totals.AddRow({ "Per-call density", FormatPercent(b), FormatPercent(c), SignedPoints(c - b) });
    }
    out.TableOut(totals);
    out.Blank();

    out.Heading("Functions by change of " + std::string(SortKeyName(o.m_Sort)) + " (" + LevelTitle(o.m_Level) + "), " +
                std::to_string(std::min<size_t>(o.m_Limit, pairs.size())) + " of " + std::to_string(pairs.size()) + ": " +
                std::to_string(in_both) + " in both, " + std::to_string(added) + " new, " + std::to_string(removed) + " gone");
    Table functions;
    functions.AddColumn("#", Table::kRight);
    functions.AddColumn("Function", Table::kLeft, 48);
    functions.AddColumn("Status", Table::kLeft);
    functions.AddColumn("Change", Table::kRight);
    functions.AddColumn("Wasted base", Table::kRight);
    functions.AddColumn("Wasted now", Table::kRight);
    functions.AddColumn("Util base", Table::kRight);
    functions.AddColumn("Util now", Table::kRight);
    functions.AddColumn("Fills base", Table::kRight);
    functions.AddColumn("Fills now", Table::kRight);
    functions.AddColumn("Density base", Table::kRight);
    functions.AddColumn("Density now", Table::kRight);
    auto wasted = [&](const Function* f) { return f ? FormatBytes(f->m_Self.m_Fill[o.m_Level].WastedBytes()) : std::string("-"); };
    auto util = [&](const Function* f) { return f && f->m_Self.m_Fill[o.m_Level].m_Fills ? FormatPercent(f->m_Self.m_Fill[o.m_Level].Utilization()) : std::string("-"); };
    auto fills = [&](const Function* f) { return f ? FormatCount(f->m_Self.m_Fill[o.m_Level].m_Fills) : std::string("-"); };
    auto density = [](const Function* f) { return f && f->m_CallData.m_InclLines ? FormatPercent(f->m_CallData.InclDensity()) : std::string("-"); };
    for (size_t i = 0; i < pairs.size() && i < o.m_Limit; ++i)
    {
      const FunctionPair& p = pairs[i];
      const Function& f = p.m_Current ? *p.m_Current : *p.m_Base;
      functions.AddRow({ std::to_string(i + 1), f.m_Name, PairStatus(p.m_Base, p.m_Current), SortChangeText(p, o),
                         wasted(p.m_Base), wasted(p.m_Current), util(p.m_Base), util(p.m_Current),
                         fills(p.m_Base), fills(p.m_Current), density(p.m_Base), density(p.m_Current) });
    }
    out.TableOut(functions);
    out.Blank();

    if (with_memory)
    {
      out.Heading("Memory owners by change of touched bytes");
      Table owners;
      owners.AddColumn("Owner", Table::kLeft, 48);
      owners.AddColumn("Kind", Table::kLeft);
      owners.AddColumn("Status", Table::kLeft);
      owners.AddColumn("Touched base", Table::kRight);
      owners.AddColumn("Touched now", Table::kRight);
      owners.AddColumn("Change", Table::kRight);
      owners.AddColumn("Density base", Table::kRight);
      owners.AddColumn("Density now", Table::kRight);
      owners.AddColumn("Mem fills base", Table::kRight);
      owners.AddColumn("Mem fills now", Table::kRight);
      auto touched = [](const MemoryRegion* r) { return r ? FormatBytes(r->m_TouchedBytes) : std::string("-"); };
      auto region_density = [](const MemoryRegion* r) { return r && r->m_Lines ? FormatPercent(r->Density()) : std::string("-"); };
      auto memory_fills = [](const MemoryRegion* r) { return r ? FormatCount(r->m_MemoryFills) : std::string("-"); };
      for (size_t i = 0; i < regions.size() && i < o.m_Limit; ++i)
      {
        const RegionPair& p = regions[i];
        const MemoryRegion& r = p.m_Current ? *p.m_Current : *p.m_Base;
        owners.AddRow({ r.m_Name, RegionKindName(r.m_Kind), PairStatus(p.m_Base, p.m_Current), touched(p.m_Base), touched(p.m_Current),
                        SignedBytes(TouchedChange(p)), region_density(p.m_Base), region_density(p.m_Current),
                        memory_fills(p.m_Base), memory_fills(p.m_Current) });
      }
      out.TableOut(owners);
      out.Blank();
    }

    out.Code("Change = current minus base. pts = percentage points. Status: both, new (only in the current capture), gone (only in the base).\n"
             "Functions match by name. Memory owners match by kind and name, and stacks match by the simulated core.\n");
    return out.m_Text;
  }
}

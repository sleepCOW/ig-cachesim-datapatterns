// CacheSimReport - command line reports for CacheSim captures, for people and for AI agents.
//
// CacheSimReport <capture.csim> [command] [argument] [options]
// Run without arguments for the full usage text.

#include "Analysis/CaptureFile.h"
#include "Analysis/Model.h"
#include "Analysis/Report.h"
#include "Analysis/Symbols.h"

#include <algorithm>
#include <set>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

using namespace CacheSimAnalysis;

namespace
{
  const char* kUsage =
    "CacheSimReport - reports for CacheSim captures\n"
    "\n"
    "Usage: CacheSimReport <capture.csim> [command] [argument] [options]\n"
    "\n"
    "Commands:\n"
    "  summary              Capture totals and the top functions (default).\n"
    "  top                  Ranked list of functions.\n"
    "  function <name>      Details of one function: fill statistics, used-bytes histogram,\n"
    "                       bytes used in a line, source lines and call paths.\n"
    "                       <name> is the exact name or a unique part of it.\n"
    "  lines <name>         Annotated source of one function.\n"
    "  tree                 Call tree with inclusive fill statistics.\n"
    "  calls                Per-call data density: lines that each call touched and the used share.\n"
    "  memory               Touched memory by owner: allocation tags, modules, stacks.\n"
    "  compare <other.csim> Compare with another capture, for example after a data layout change:\n"
    "                       totals, functions and memory owners with the change of each number.\n"
    "                       This capture is the base. --sort selects the change that ranks functions.\n"
    "  export               Write full reports: --html <file>, --json <file>, --md <file>.\n"
    "  resolve              Resolve symbols and store them in the capture.\n"
    "\n"
    "Options:\n"
    "  --format text|md|json   Output format (default text). json is for scripts and AI agents.\n"
    "  --level memory|l1       Fill level of the utilization numbers (default memory).\n"
    "  --sort <key>            wasted (default), fills, util, fetched, instructions, misses, prefetch,\n"
    "                          invalidated (fills that a write of another core ended).\n"
    "  --limit <n>             Rows in rankings (default 25).\n"
    "  --depth <n>             Call tree depth (default 14).\n"
    "  --min-share <percent>   Call tree: hide nodes below this share of fetched bytes (default 0.5).\n"
    "  --min-fills <n>         Utilization sort: ignore functions with fewer fills (default 16).\n"
    "  --call-sort <key>       calls view: unused (default), calls, density, lines.\n"
    "  --min-calls <n>         calls view: ignore functions with fewer complete calls (default 1).\n"
    "  --out <file>            Write the output to a file, not to stdout.\n"
    "  --no-source             Do not read source files.\n"
    "  --symbols <dir>         Extra directory with PDB files (repeatable).\n"
    "  --symbol-server         Also download PDBs from the Microsoft symbol server.\n"
    "  --resolve               Resolve symbols again, also when the capture has stored symbols.\n"
    "  --no-write              Do not store resolved symbols in the capture.\n";

  struct Arguments
  {
    std::string m_Capture;
    std::string m_Command = "summary";
    std::string m_Argument;
    std::string m_Out;
    std::string m_Html;
    std::string m_Json;
    std::string m_Markdown;
    ReportOptions m_Report;
    SymbolOptions m_Symbols;
    bool m_Resolve = false;
    bool m_NoWrite = false;
  };

  bool ParseArguments(int argc, char** argv, Arguments* a, std::string* error)
  {
    std::vector<std::string> positional;
    for (int i = 1; i < argc; ++i)
    {
      const std::string arg = argv[i];
      auto value = [&](std::string* out) -> bool
      {
        if (i + 1 >= argc)
        {
          *error = arg + " needs a value";
          return false;
        }
        *out = argv[++i];
        return true;
      };

      std::string v;
      if (arg == "--format")
      {
        if (!value(&v)) return false;
        if (v == "text") a->m_Report.m_Format = OutputFormat::kText;
        else if (v == "md" || v == "markdown") a->m_Report.m_Format = OutputFormat::kMarkdown;
        else if (v == "json") a->m_Report.m_Format = OutputFormat::kJson;
        else { *error = "unknown format " + v; return false; }
      }
      else if (arg == "--level")
      {
        if (!value(&v)) return false;
        if (v == "memory" || v == "mem") a->m_Report.m_Level = kLevelMemory;
        else if (v == "l1") a->m_Report.m_Level = kLevelL1;
        else { *error = "unknown level " + v; return false; }
      }
      else if (arg == "--sort")
      {
        if (!value(&v)) return false;
        if (!ParseSortKey(v, &a->m_Report.m_Sort)) { *error = "unknown sort key " + v; return false; }
      }
      else if (arg == "--limit")       { if (!value(&v)) return false; a->m_Report.m_Limit = uint32_t(atoi(v.c_str())); }
      else if (arg == "--depth")       { if (!value(&v)) return false; a->m_Report.m_TreeDepth = uint32_t(atoi(v.c_str())); }
      else if (arg == "--min-share")   { if (!value(&v)) return false; a->m_Report.m_MinShare = atof(v.c_str()) / 100.0; }
      else if (arg == "--min-fills")   { if (!value(&v)) return false; a->m_Report.m_MinFills = uint64_t(atoll(v.c_str())); }
      else if (arg == "--min-calls")   { if (!value(&v)) return false; a->m_Report.m_MinCalls = uint64_t(atoll(v.c_str())); }
      else if (arg == "--call-sort")
      {
        if (!value(&v)) return false;
        if (!ParseCallSortKey(v, &a->m_Report.m_CallSort)) { *error = "unknown call sort key " + v; return false; }
      }
      else if (arg == "--out")         { if (!value(&a->m_Out)) return false; }
      else if (arg == "--html")        { if (!value(&a->m_Html)) return false; }
      else if (arg == "--json")        { if (!value(&a->m_Json)) return false; }
      else if (arg == "--md")          { if (!value(&a->m_Markdown)) return false; }
      else if (arg == "--symbols")     { if (!value(&v)) return false; a->m_Symbols.m_SearchPaths.push_back(v); }
      else if (arg == "--symbol-server") a->m_Symbols.m_SymbolServer = true;
      else if (arg == "--no-source")   a->m_Report.m_ShowSource = false;
      else if (arg == "--resolve")     a->m_Resolve = true;
      else if (arg == "--no-write")    a->m_NoWrite = true;
      else if (arg == "--help" || arg == "-h") { *error = ""; return false; }
      else if (arg.size() > 2 && arg[0] == '-' && arg[1] == '-') { *error = "unknown option " + arg; return false; }
      else positional.push_back(arg);
    }

    if (positional.empty())
    {
      *error = "";
      return false;
    }
    a->m_Capture = positional[0];
    if (positional.size() > 1)
      a->m_Command = positional[1];
    if (positional.size() > 2)
      a->m_Argument = positional[2];
    return true;
  }

  std::vector<SymbolInfo> LoadSymbols(CaptureFile& file, const Arguments& a)
  {
    if (file.HasStoredSymbols() && !a.m_Resolve)
      return file.ReadStoredSymbols();

    // Node addresses are instructions. Stack entries are return addresses.
    std::set<uint64_t> instructions;
    std::set<uint64_t> returns;
    const CacheSim::SerializedNode* nodes = file.GetNodes();
    for (uint32_t i = 0; i < file.GetNodeCount(); ++i)
      instructions.insert(nodes[i].m_Rip);
    const uint64_t* frames = file.GetStackData();
    for (uint32_t i = 0; i < file.GetStackDataCount(); ++i)
    {
      if (frames[i])
        returns.insert(frames[i]);
    }
    uint64_t count = 0;
    if (const CacheSim::SerializedRipFillHistogram* h = file.GetSection<CacheSim::SerializedRipFillHistogram>(CacheSim::kSectionRipFillHistograms, &count))
    {
      for (uint64_t i = 0; i < count; ++i)
        instructions.insert(h[i].m_Rip);
    }
    if (const CacheSim::SerializedCallFunction* calls = file.GetSection<CacheSim::SerializedCallFunction>(CacheSim::kSectionCallFunctions, &count))
    {
      for (uint64_t i = 0; i < count; ++i)
        instructions.insert(calls[i].m_Rip);
    }
    if (const CacheSim::SerializedCallPath* paths = file.GetSection<CacheSim::SerializedCallPath>(CacheSim::kSectionCallPaths, &count))
    {
      for (uint64_t i = 0; i < count; ++i)
        instructions.insert(paths[i].m_Rip);
    }

    std::vector<AddressToResolve> addresses;
    for (uint64_t rip : instructions)
      addresses.push_back({ rip, false });
    for (uint64_t ret : returns)
    {
      if (!instructions.count(ret))
        addresses.push_back({ ret, true });
    }

    fprintf(stderr, "Resolving %zu addresses in %zu modules...\n", addresses.size(), file.GetModules().size());
    std::vector<SymbolInfo> symbols;
    std::string error;
    if (!ResolveSymbols(file.GetModules(), addresses, a.m_Symbols, &symbols, &error))
    {
      fprintf(stderr, "Symbol resolution failed: %s\n", error.c_str());
      return symbols;
    }

    if (!a.m_NoWrite && file.GetVersion() >= 3)
    {
      if (!file.WriteSymbols(symbols, &error))
        fprintf(stderr, "Could not store the symbols in the capture: %s\n", error.c_str());
      else if (!error.empty())
        fprintf(stderr, "%s\n", error.c_str());
    }
    return symbols;
  }

  bool WriteText(const std::string& path, const std::string& text)
  {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f)
    {
      fprintf(stderr, "Cannot write %s\n", path.c_str());
      return false;
    }
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
    return true;
  }

  bool LoadCapture(const std::string& path, CaptureFile* file)
  {
    std::string error;
    if (file->Load(path, &error))
      return true;
    fprintf(stderr, "Error: %s\n", error.c_str());
    if (error.find("does not exist") != std::string::npos)
    {
      fprintf(stderr,
        "A capture comes from a program that calls CacheSimStartCapture and CacheSimEndCapture.\n"
        "For example, run the LayoutPatterns example first:\n"
        "  LayoutPatterns.exe --output %s\n", path.c_str());
    }
    return false;
  }

  int FunctionArgument(const Model& model, const std::string& query, uint32_t* index)
  {
    if (query.empty())
    {
      fprintf(stderr, "This command needs a function name.\n");
      return 1;
    }
    std::vector<uint32_t> candidates;
    const int found = model.FindFunction(query, &candidates);
    if (found >= 0)
    {
      *index = uint32_t(found);
      return 0;
    }
    if (candidates.empty())
    {
      fprintf(stderr, "No function matches '%s'.\n", query.c_str());
      return 1;
    }
    std::sort(candidates.begin(), candidates.end(), [&](uint32_t a, uint32_t b)
    {
      return model.Functions()[a].m_Self.m_Instructions > model.Functions()[b].m_Self.m_Instructions;
    });
    fprintf(stderr, "'%s' matches %zu functions. Use a longer name:\n", query.c_str(), candidates.size());
    for (size_t i = 0; i < candidates.size() && i < 20; ++i)
      fprintf(stderr, "  %s\n", model.Functions()[candidates[i]].m_Name.c_str());
    return 1;
  }
}

int main(int argc, char** argv)
{
  Arguments a;
  std::string error;
  if (!ParseArguments(argc, argv, &a, &error))
  {
    if (!error.empty())
      fprintf(stderr, "Error: %s\n\n", error.c_str());
    fputs(kUsage, error.empty() ? stdout : stderr);
    return error.empty() ? 0 : 2;
  }

  CaptureFile file;
  if (!LoadCapture(a.m_Capture, &file))
    return 1;

  const std::vector<SymbolInfo> symbols = LoadSymbols(file, a);
  if (a.m_Command == "resolve")
  {
    printf("%zu symbols in %s\n", symbols.size(), a.m_Capture.c_str());
    return 0;
  }

  Model model;
  if (!model.Build(file, symbols, &error))
  {
    fprintf(stderr, "Error: %s\n", error.c_str());
    return 1;
  }

  MemoryView memory;
  memory.Build(file);

  std::string output;
  if (a.m_Command == "summary")
  {
    output = ReportSummary(model, a.m_Report, &memory);
  }
  else if (a.m_Command == "top")
  {
    output = ReportTop(model, a.m_Report);
  }
  else if (a.m_Command == "function" || a.m_Command == "lines")
  {
    uint32_t index = 0;
    if (int rc = FunctionArgument(model, a.m_Argument, &index))
      return rc;
    output = a.m_Command == "function" ? ReportFunction(model, index, a.m_Report) : ReportLines(model, index, a.m_Report);
  }
  else if (a.m_Command == "tree")
  {
    output = ReportTree(model, a.m_Report);
  }
  else if (a.m_Command == "calls")
  {
    output = ReportCalls(model, a.m_Report);
  }
  else if (a.m_Command == "memory")
  {
    output = ReportMemory(model, memory, a.m_Report);
  }
  else if (a.m_Command == "compare")
  {
    if (a.m_Argument.empty())
    {
      fprintf(stderr, "compare needs a second capture: CacheSimReport <base.csim> compare <current.csim>\n");
      return 2;
    }
    CaptureFile other_file;
    if (!LoadCapture(a.m_Argument, &other_file))
      return 1;
    const std::vector<SymbolInfo> other_symbols = LoadSymbols(other_file, a);
    Model other;
    if (!other.Build(other_file, other_symbols, &error))
    {
      fprintf(stderr, "Error: %s\n", error.c_str());
      return 1;
    }
    MemoryView other_memory;
    other_memory.Build(other_file);
    output = ReportCompare(model, &memory, other, &other_memory, a.m_Report);
  }
  else if (a.m_Command == "export")
  {
    if (a.m_Html.empty() && a.m_Json.empty() && a.m_Markdown.empty())
    {
      fprintf(stderr, "export needs --html, --json or --md.\n");
      return 2;
    }
    int rc = 0;
    if (!a.m_Json.empty())
    {
      JsonWriter json;
      WriteReportJson(json, model, &memory, a.m_Report, false);
      rc |= WriteText(a.m_Json, json.Text() + "\n") ? 0 : 1;
      fprintf(stderr, "Wrote %s\n", a.m_Json.c_str());
    }
    if (!a.m_Html.empty())
    {
      rc |= WriteText(a.m_Html, ReportHtml(model, &memory, a.m_Report)) ? 0 : 1;
      fprintf(stderr, "Wrote %s\n", a.m_Html.c_str());
    }
    if (!a.m_Markdown.empty())
    {
      ReportOptions md = a.m_Report;
      md.m_Format = OutputFormat::kMarkdown;
      std::string text = ReportSummary(model, md, &memory) + "\n" + ReportTop(model, md) + "\n";
      const std::vector<uint32_t> ranked = RankFunctions(model, md);
      for (size_t i = 0; i < ranked.size() && i < 10; ++i)
        text += ReportFunction(model, ranked[i], md) + "\n";
      text += ReportCalls(model, md) + "\n";
      text += ReportMemory(model, memory, md) + "\n";
      text += ReportTree(model, md);
      rc |= WriteText(a.m_Markdown, text) ? 0 : 1;
      fprintf(stderr, "Wrote %s\n", a.m_Markdown.c_str());
    }
    return rc;
  }
  else
  {
    fprintf(stderr, "Unknown command '%s'.\n\n%s", a.m_Command.c_str(), kUsage);
    return 2;
  }

  if (!a.m_Out.empty())
    return WriteText(a.m_Out, output) ? 0 : 1;
  fwrite(output.data(), 1, output.size(), stdout);
  return 0;
}

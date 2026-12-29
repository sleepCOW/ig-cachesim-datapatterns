#include "Analysis/Model.h"
#include "Analysis/Symbols.h"
#include "CacheSim/CacheProfiles.h"

#include <algorithm>
#include <ctype.h>
#include <stdio.h>

using namespace CacheSim;

namespace CacheSimAnalysis
{
  const char* LevelName(Level level)
  {
    return level == kLevelL1 ? "l1" : "memory";
  }

  void FillCounters::Add(const FillCounters& o)
  {
    m_Fills += o.m_Fills;
    m_UsedBytes += o.m_UsedBytes;
    m_WrittenBytes += o.m_WrittenBytes;
    m_UnusedPrefetches += o.m_UnusedPrefetches;
    m_StackFills += o.m_StackFills;
    m_Invalidated += o.m_Invalidated;
  }

  void Counters::AddNode(const SerializedNode& node, const SerializedNodeFill* fill, const SerializedNodeInvalidation* invalidation)
  {
    m_Instructions += node.m_Stats[kInstructionsExecuted];
    m_D1Hits += node.m_Stats[kD1Hit];
    m_I1Hits += node.m_Stats[kI1Hit];
    m_L2Hits += node.m_Stats[kL2Hit];
    m_L2IMisses += node.m_Stats[kL2IMiss];
    m_L2DMisses += node.m_Stats[kL2DMiss];
    m_PrefetchHitD1 += node.m_Stats[kPrefetchHitD1];
    m_PrefetchHitL2 += node.m_Stats[kPrefetchHitL2];
    if (fill)
    {
      m_L3Hits += fill->m_L3Hits;
      for (uint32_t l = 0; l < kLevelCount; ++l)
      {
        m_Fill[l].m_Fills += fill->m_Fills[l];
        m_Fill[l].m_UsedBytes += fill->m_UsedBytes[l];
        m_Fill[l].m_WrittenBytes += fill->m_WrittenBytes[l];
        m_Fill[l].m_UnusedPrefetches += fill->m_UnusedPrefetches[l];
        m_Fill[l].m_StackFills += fill->m_StackFills[l];
      }
    }
    if (invalidation)
    {
      for (uint32_t l = 0; l < kLevelCount; ++l)
        m_Fill[l].m_Invalidated += invalidation->m_Fills[l];
    }
  }

  void Counters::Add(const Counters& o)
  {
    m_Instructions += o.m_Instructions;
    m_D1Hits += o.m_D1Hits;
    m_I1Hits += o.m_I1Hits;
    m_L2Hits += o.m_L2Hits;
    m_L3Hits += o.m_L3Hits;
    m_L2IMisses += o.m_L2IMisses;
    m_L2DMisses += o.m_L2DMisses;
    m_PrefetchHitD1 += o.m_PrefetchHitD1;
    m_PrefetchHitL2 += o.m_PrefetchHitL2;
    for (uint32_t l = 0; l < kLevelCount; ++l)
      m_Fill[l].Add(o.m_Fill[l]);
  }

  void CallCounters::Add(const SerializedCallFunction& f)
  {
    m_Calls += f.m_Calls;
    m_PartialCalls += f.m_PartialCalls;
    m_Instructions += f.m_Instructions;
    m_SelfLines += f.m_SelfLines;
    m_SelfUsedBytes += f.m_SelfUsedBytes;
    m_SelfReadBytes += f.m_SelfReadBytes;
    m_SelfWrittenBytes += f.m_SelfWrittenBytes;
    m_InclLines += f.m_InclLines;
    m_InclUsedBytes += f.m_InclUsedBytes;
    m_InclWrittenBytes += f.m_InclWrittenBytes;
    for (int b = 0; b < 65; ++b)
    {
      m_SelfUtil[b] += f.m_SelfUtil[b];
      m_InclUtil[b] += f.m_InclUtil[b];
      m_SelfLineBytes[b] += f.m_SelfLineBytes[b];
    }
    for (int b = 0; b < 32; ++b)
      m_InclLinesLog2[b] += f.m_InclLinesLog2[b];
    m_MaxInclLines = std::max(m_MaxInclLines, f.m_MaxInclLines);
    m_MaxSelfLines = std::max(m_MaxSelfLines, f.m_MaxSelfLines);
  }

  void UsedBytesHistogram::Add(const UsedBytesHistogram& o)
  {
    for (int i = 0; i < 65; ++i)
      m_Bins[i] += o.m_Bins[i];
  }

  Distribution Summarize(const uint64_t* bins, uint32_t bin_count)
  {
    Distribution d;
    double sum = 0;
    uint64_t best = 0;
    bool any = false;
    for (uint32_t i = 0; i < bin_count; ++i)
    {
      if (!bins[i])
        continue;
      if (!any)
        d.m_Min = i;
      any = true;
      d.m_Max = i;
      d.m_Count += bins[i];
      sum += double(bins[i]) * i;
      if (bins[i] > best)
      {
        best = bins[i];
        d.m_Mode = i;
      }
    }
    if (!d.m_Count)
      return d;
    d.m_Mean = sum / double(d.m_Count);

    auto percentile = [&](double p) -> uint32_t
    {
      const double target = p * double(d.m_Count);
      uint64_t cumulative = 0;
      for (uint32_t i = 0; i < bin_count; ++i)
      {
        cumulative += bins[i];
        if (double(cumulative) >= target && bins[i])
          return i;
      }
      return d.m_Max;
    };
    d.m_P10 = percentile(0.10);
    d.m_P25 = percentile(0.25);
    d.m_P50 = percentile(0.50);
    d.m_P75 = percentile(0.75);
    d.m_P90 = percentile(0.90);
    d.m_P99 = percentile(0.99);
    return d;
  }

  const SymbolInfo* Model::FindSymbol(uint64_t address) const
  {
    auto it = m_SymbolByAddress.find(address);
    return it == m_SymbolByAddress.end() ? nullptr : &m_Symbols[it->second];
  }

  uint32_t Model::FunctionFor(const SymbolInfo* symbol, uint64_t address, const std::vector<ModuleInfo>& modules)
  {
    std::string name;
    if (symbol)
    {
      name = symbol->m_Function;
    }
    else
    {
      char text[32];
      snprintf(text, sizeof text, "[0x%016llx]", (unsigned long long)address);
      name = text;
    }

    auto it = m_FunctionByName.find(name);
    if (it != m_FunctionByName.end())
      return it->second;

    Function f;
    f.m_Index = uint32_t(m_Functions.size());
    f.m_Name = name;
    if (symbol)
    {
      if (symbol->m_Module < modules.size())
        f.m_Module = BaseName(modules[symbol->m_Module].m_Path);
      f.m_Start = symbol->m_FunctionStart;
    }
    m_FunctionByName.emplace(name, f.m_Index);
    m_Functions.push_back(std::move(f));
    return uint32_t(m_Functions.size() - 1);
  }

  uint32_t Model::TreeChild(uint32_t parent, uint32_t function)
  {
    const uint64_t key = (uint64_t(parent) << 32) | function;
    auto it = m_TreeChildren.find(key);
    if (it != m_TreeChildren.end())
      return it->second;

    TreeNode node;
    node.m_Function = function;
    node.m_Parent = parent;
    node.m_Depth = m_Tree[parent].m_Depth + 1;
    const uint32_t index = uint32_t(m_Tree.size());
    m_Tree.push_back(std::move(node));
    m_Tree[parent].m_Children.push_back(index);
    m_Functions[function].m_TreeNodes.push_back(index);
    m_TreeChildren.emplace(key, index);
    return index;
  }

  uint32_t Model::ChainNode(const CaptureFile& file, uint32_t stack_index, const std::vector<ModuleInfo>& modules)
  {
    auto chain = m_ChainNodes.find(stack_index);
    if (chain != m_ChainNodes.end())
      return chain->second;

    // The stack holds return addresses, innermost first.
    const std::vector<uint64_t> frames = file.GetStack(stack_index);
    uint32_t parent = 0;
    for (size_t k = frames.size(); k-- > 0;)
      parent = TreeChild(parent, FunctionFor(FindSymbol(frames[k]), frames[k], modules));
    m_ChainNodes.emplace(stack_index, parent);
    return parent;
  }

  bool Model::Build(const CaptureFile& file, const std::vector<SymbolInfo>& symbols, std::string* error)
  {
    (void)error;
    m_Symbols = symbols;
    m_SymbolByAddress.clear();
    for (uint32_t i = 0; i < m_Symbols.size(); ++i)
      m_SymbolByAddress.emplace(m_Symbols[i].m_Address, i);

    const std::vector<ModuleInfo>& modules = file.GetModules();
    const SerializedNode* nodes = file.GetNodes();
    const uint32_t node_count = file.GetNodeCount();

    // Capture summary.
    m_Summary.m_Path = file.GetPath();
    m_Summary.m_Version = file.GetVersion();
    m_Summary.m_NodeCount = node_count;
    m_Summary.m_ModuleCount = uint32_t(modules.size());
    if (const SerializedCaptureInfo* info = file.GetCaptureInfo())
    {
      m_Summary.m_Info = *info;
      m_Summary.m_HasFillData = true;
      m_Summary.m_Model = GetCachePresetName(CachePreset(info->m_CachePreset));
    }
    else
    {
      m_Summary.m_Model = "jaguar";
    }
    uint64_t count = 0;
    if (const SerializedCaptureFlags* flags = file.GetSection<SerializedCaptureFlags>(kSectionCaptureFlags, &count))
    {
      if (count)
        m_Summary.m_Flags = flags->m_Flags;
    }
    if (const SerializedThread* threads = file.GetSection<SerializedThread>(kSectionThreads, &count))
      m_Summary.m_Threads.assign(threads, threads + count);
    if (const SerializedInvalidInstruction* invalid = file.GetSection<SerializedInvalidInstruction>(kSectionInvalidInstructions, &count))
      m_Summary.m_InvalidInstructions.assign(invalid, invalid + count);

    // Fill data by node index.
    std::vector<const SerializedNodeFill*> node_fill(node_count, nullptr);
    if (const SerializedNodeFill* fills = file.GetSection<SerializedNodeFill>(kSectionNodeFills, &count))
    {
      for (uint64_t i = 0; i < count; ++i)
      {
        if (fills[i].m_NodeIndex < node_count)
          node_fill[fills[i].m_NodeIndex] = &fills[i];
      }
    }
    std::vector<const SerializedNodeInvalidation*> node_invalidation(node_count, nullptr);
    if (const SerializedNodeInvalidation* invalidations = file.GetSection<SerializedNodeInvalidation>(kSectionNodeInvalidations, &count))
    {
      for (uint64_t i = 0; i < count; ++i)
      {
        if (invalidations[i].m_NodeIndex < node_count)
          node_invalidation[invalidations[i].m_NodeIndex] = &invalidations[i];
      }
    }

    m_Tree.clear();
    m_Tree.emplace_back();   // Root.
    m_ChainNodes.clear();

    std::unordered_map<uint64_t, uint32_t> rips_per_function;

    for (uint32_t i = 0; i < node_count; ++i)
    {
      const SerializedNode& node = nodes[i];
      const SymbolInfo* symbol = FindSymbol(node.m_Rip);
      const uint32_t function = FunctionFor(symbol, node.m_Rip, modules);
      Function& f = m_Functions[function];

      f.m_Self.AddNode(node, node_fill[i], node_invalidation[i]);
      m_Totals.AddNode(node, node_fill[i], node_invalidation[i]);
      if (symbol)
      {
        if (!symbol->m_File.empty() && f.m_File.empty())
          f.m_File = symbol->m_File;
        if (symbol->m_Line && (!f.m_FirstLine || symbol->m_Line < f.m_FirstLine))
          f.m_FirstLine = symbol->m_Line;
        f.m_Lines[symbol->m_Line].AddNode(node, node_fill[i], node_invalidation[i]);
      }
      rips_per_function.emplace(node.m_Rip, function);

      const uint32_t parent = ChainNode(file, node.m_StackIndex, modules);
      const uint32_t leaf = TreeChild(parent, function);
      m_Tree[leaf].m_Self.AddNode(node, node_fill[i], node_invalidation[i]);
    }

    for (const auto& entry : rips_per_function)
      ++m_Functions[entry.second].m_Rips;

    // Per-call data. The entry address of a function resolves to the function.
    if (const SerializedCallInfo* info = file.GetSection<SerializedCallInfo>(kSectionCallInfo, &count))
    {
      if (count)
      {
        m_Summary.m_HasCallData = true;
        m_Summary.m_CallInfo = *info;
      }
    }
    if (const SerializedCallFunction* calls = file.GetSection<SerializedCallFunction>(kSectionCallFunctions, &count))
    {
      for (uint64_t i = 0; i < count; ++i)
      {
        const uint32_t function = FunctionFor(FindSymbol(calls[i].m_Rip), calls[i].m_Rip, modules);
        m_Functions[function].m_CallData.Add(calls[i]);
        m_CallTotals.Add(calls[i]);
      }
    }
    if (const SerializedCallPath* paths = file.GetSection<SerializedCallPath>(kSectionCallPaths, &count))
    {
      for (uint64_t i = 0; i < count; ++i)
      {
        const SerializedCallPath& p = paths[i];
        const uint32_t function = FunctionFor(FindSymbol(p.m_Rip), p.m_Rip, modules);
        const uint32_t node = TreeChild(ChainNode(file, p.m_StackIndex, modules), function);
        TreeNode& n = m_Tree[node];
        n.m_Calls += p.m_Calls;
        n.m_PartialCalls += p.m_PartialCalls;
        n.m_CallInclLines += p.m_InclLines;
        n.m_CallInclUsedBytes += p.m_InclUsedBytes;
        n.m_CallSelfLines += p.m_SelfLines;
        n.m_CallSelfUsedBytes += p.m_SelfUsedBytes;
      }
    }

    // Inclusive counters: children come after their parents in m_Tree.
    for (TreeNode& n : m_Tree)
      n.m_Inclusive = n.m_Self;
    for (size_t i = m_Tree.size(); i-- > 1;)
      m_Tree[m_Tree[i].m_Parent].m_Inclusive.Add(m_Tree[i].m_Inclusive);

    // Used-bytes histograms are stored by instruction address.
    if (const SerializedRipFillHistogram* histograms = file.GetSection<SerializedRipFillHistogram>(kSectionRipFillHistograms, &count))
    {
      for (uint64_t i = 0; i < count; ++i)
      {
        const SerializedRipFillHistogram& h = histograms[i];
        const uint32_t function = FunctionFor(FindSymbol(h.m_Rip), h.m_Rip, modules);
        Function& f = m_Functions[function];
        for (uint32_t l = 0; l < kLevelCount; ++l)
        {
          for (uint32_t b = 0; b < 65; ++b)
          {
            f.m_UsedBytes[l].m_Bins[b] += h.m_UsedBytes[l][b];
            m_TotalUsedBytes[l].m_Bins[b] += h.m_UsedBytes[l][b];
          }
        }
        for (uint32_t b = 0; b < 64; ++b)
          f.m_ByteUse[b] += h.m_ByteUse[b];
      }
    }

    return true;
  }

  int Model::FindFunction(const std::string& query, std::vector<uint32_t>* candidates) const
  {
    candidates->clear();
    auto it = m_FunctionByName.find(query);
    if (it != m_FunctionByName.end())
      return int(it->second);

    std::string lower_query = query;
    for (char& c : lower_query)
      c = char(tolower(uint8_t(c)));

    for (const Function& f : m_Functions)
    {
      std::string lower = f.m_Name;
      for (char& c : lower)
        c = char(tolower(uint8_t(c)));
      if (lower.find(lower_query) != std::string::npos)
        candidates->push_back(f.m_Index);
    }

    // Prefer a candidate whose name ends with the query ("Update" matches "Foo::Update").
    if (candidates->size() > 1)
    {
      std::vector<uint32_t> suffix;
      for (uint32_t c : *candidates)
      {
        const std::string& name = m_Functions[c].m_Name;
        if (name.size() >= query.size() && 0 == name.compare(name.size() - query.size(), query.size(), query))
          suffix.push_back(c);
      }
      if (suffix.size() == 1)
        return int(suffix[0]);
    }

    return candidates->size() == 1 ? int((*candidates)[0]) : -1;
  }

  std::vector<std::string> Model::PathOf(uint32_t tree_node) const
  {
    std::vector<std::string> path;
    for (uint32_t n = tree_node; n != 0 && n != ~0u; n = m_Tree[n].m_Parent)
      path.push_back(m_Functions[m_Tree[n].m_Function].m_Name);
    std::reverse(path.begin(), path.end());
    return path;
  }
}

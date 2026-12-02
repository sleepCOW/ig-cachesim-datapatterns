#include "Analysis/Symbols.h"

#include <stdio.h>

// Linux has no symbol reader yet: functions get module-relative names, which tools such as
// addr2line can resolve.
namespace CacheSimAnalysis
{
  std::string BaseName(const std::string& path)
  {
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
  }

  bool ResolveSymbols(const std::vector<ModuleInfo>& modules, const std::vector<AddressToResolve>& addresses,
                      const SymbolOptions& options, std::vector<SymbolInfo>* symbols, std::string* error)
  {
    (void)options;
    (void)error;
    symbols->clear();
    for (const AddressToResolve& a : addresses)
    {
      SymbolInfo s;
      s.m_Address = a.m_Address;
      char name[64];
      snprintf(name, sizeof name, "[0x%016llx]", (unsigned long long)a.m_Address);
      s.m_Function = name;
      for (uint32_t i = 0; i < modules.size(); ++i)
      {
        if (a.m_Address >= modules[i].m_Base && a.m_Address < modules[i].m_Base + modules[i].m_Size)
        {
          snprintf(name, sizeof name, "+0x%llx", (unsigned long long)(a.m_Address - modules[i].m_Base));
          s.m_Function = BaseName(modules[i].m_Path) + name;
          s.m_Module = i;
          break;
        }
      }
      symbols->push_back(s);
    }
    return true;
  }
}

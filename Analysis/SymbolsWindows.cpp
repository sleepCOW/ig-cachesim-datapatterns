#include "Analysis/Symbols.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <dbghelp.h>

#include <stdio.h>
#include <stdlib.h>

namespace CacheSimAnalysis
{
  std::string BaseName(const std::string& path)
  {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
  }

  namespace
  {
    std::string DirectoryOf(const std::string& path)
    {
      const size_t slash = path.find_last_of("/\\");
      return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
    }

    uint32_t FindModule(const std::vector<ModuleInfo>& modules, uint64_t address)
    {
      for (uint32_t i = 0; i < modules.size(); ++i)
      {
        const ModuleInfo& m = modules[i];
        if (address >= m.m_Base && address < m.m_Base + m.m_Size)
          return i;
      }
      return ~0u;
    }
  }

  bool ResolveSymbols(const std::vector<ModuleInfo>& modules, const std::vector<AddressToResolve>& addresses,
                      const SymbolOptions& options, std::vector<SymbolInfo>* symbols, std::string* error)
  {
    // DbgHelp needs a process handle only as a key: any unique value works for offline use.
    const HANDLE process = reinterpret_cast<HANDLE>(uintptr_t(0xCAC5E51A));

    DWORD sym_options = SymGetOptions();
    sym_options |= SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS | SYMOPT_DEFERRED_LOADS;
    SymSetOptions(sym_options);

    std::string search_path;
    for (const std::string& p : options.m_SearchPaths)
      search_path += p + ";";
    for (const ModuleInfo& m : modules)
    {
      const std::string dir = DirectoryOf(m.m_Path);
      if (search_path.find(dir + ";") == std::string::npos)
        search_path += dir + ";";
    }
    if (const char* nt_path = getenv("_NT_SYMBOL_PATH"))
      search_path += std::string(nt_path) + ";";
    if (options.m_SymbolServer)
    {
      char temp[MAX_PATH];
      GetTempPathA(MAX_PATH, temp);
      search_path += std::string("srv*") + temp + "CacheSimSymbols*https://msdl.microsoft.com/download/symbols;";
    }

    if (!SymInitialize(process, search_path.c_str(), FALSE))
    {
      *error = "SymInitialize failed, error " + std::to_string(GetLastError());
      return false;
    }

    for (const ModuleInfo& m : modules)
    {
      SymLoadModuleEx(process, nullptr, m.m_Path.c_str(), nullptr, m.m_Base, m.m_Size, nullptr, 0);
    }

    alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 1024];
    SYMBOL_INFO* sym = reinterpret_cast<SYMBOL_INFO*>(buffer);

    symbols->clear();
    symbols->reserve(addresses.size());

    for (const AddressToResolve& a : addresses)
    {
      const uint64_t lookup = a.m_IsReturnAddress ? a.m_Address - 1 : a.m_Address;

      SymbolInfo out;
      out.m_Address = a.m_Address;
      out.m_Module = FindModule(modules, a.m_Address);

      memset(sym, 0, sizeof(SYMBOL_INFO));
      sym->SizeOfStruct = sizeof(SYMBOL_INFO);
      sym->MaxNameLen = 1024;
      DWORD64 displacement = 0;
      if (SymFromAddr(process, lookup, &displacement, sym))
      {
        out.m_Function = sym->Name;
        out.m_FunctionStart = sym->Address;
      }

      IMAGEHLP_LINE64 line;
      memset(&line, 0, sizeof line);
      line.SizeOfStruct = sizeof line;
      DWORD line_displacement = 0;
      if (SymGetLineFromAddr64(process, lookup, &line_displacement, &line))
      {
        out.m_File = line.FileName ? line.FileName : "";
        out.m_Line = line.LineNumber;
      }

      if (out.m_Function.empty())
      {
        char name[64];
        if (out.m_Module != ~0u)
        {
          const ModuleInfo& m = modules[out.m_Module];
          snprintf(name, sizeof name, "+0x%llx", (unsigned long long)(a.m_Address - m.m_Base));
          out.m_Function = BaseName(m.m_Path) + name;
        }
        else
        {
          snprintf(name, sizeof name, "[0x%016llx]", (unsigned long long)a.m_Address);
          out.m_Function = name;
        }
      }

      symbols->push_back(std::move(out));
    }

    SymCleanup(process);
    return true;
  }
}

#endif

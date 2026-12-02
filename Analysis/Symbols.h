#pragma once

#include "Analysis/CaptureFile.h"

#include <string>
#include <vector>

namespace CacheSimAnalysis
{
  struct SymbolOptions
  {
    std::vector<std::string> m_SearchPaths;    ///< Extra directories with PDB files.
    bool                     m_SymbolServer = false;   ///< Also use the Microsoft symbol server (downloads PDBs).
  };

  struct AddressToResolve
  {
    uint64_t m_Address;
    bool     m_IsReturnAddress;   ///< Resolve m_Address - 1: the call instruction, not the next one.
  };

  /// Resolves code addresses to function, file and line. Unknown addresses get the name
  /// "module+0xOFFSET" or "[0xADDRESS]". Returns false only when the resolver cannot start.
  bool ResolveSymbols(const std::vector<ModuleInfo>& modules, const std::vector<AddressToResolve>& addresses,
                      const SymbolOptions& options, std::vector<SymbolInfo>* symbols, std::string* error);

  /// File name of a path, without the directories.
  std::string BaseName(const std::string& path);
}

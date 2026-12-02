#pragma once

#include "CacheSim/CacheSimData.h"

#include <stdint.h>
#include <string>
#include <vector>

/// Read access to a capture file (format version 2 or 3) without Qt.
namespace CacheSimAnalysis
{
  struct ModuleInfo
  {
    std::string m_Path;
    uint64_t    m_Base = 0;
    uint64_t    m_SegmentOffset = 0;
    uint32_t    m_Size = 0;
  };

  /// A resolved code address. Stored in the capture by WriteSymbols.
  struct SymbolInfo
  {
    uint64_t    m_Address = 0;
    uint64_t    m_FunctionStart = 0;   ///< 0 when not known.
    std::string m_Function;
    std::string m_File;
    uint32_t    m_Line = 0;
    uint32_t    m_Module = ~0u;
  };

  class CaptureFile
  {
  public:
    /// Loads the whole file. On failure returns false and sets `error`.
    bool Load(const std::string& path, std::string* error);

    const std::string& GetPath() const { return m_Path; }
    const CacheSim::SerializedHeader& GetHeader() const;
    uint32_t GetVersion() const { return GetHeader().m_Version; }

    const std::vector<ModuleInfo>& GetModules() const { return m_Modules; }

    /// Return addresses of the stack that starts at `offset`, innermost first (version 2 layout).
    std::vector<uint64_t> GetStack(uint32_t offset) const;
    const uint64_t* GetStackData() const;
    uint32_t GetStackDataCount() const;

    const CacheSim::SerializedNode* GetNodes() const;
    uint32_t GetNodeCount() const;

    /// Null when the file has no such section.
    const CacheSim::SerializedSection* FindSection(uint32_t type) const;

    template <typename T>
    const T* GetSection(uint32_t type, uint64_t* count) const
    {
      const CacheSim::SerializedSection* s = FindSection(type);
      if (!s || s->m_ElementSize != sizeof(T))
      {
        *count = 0;
        return nullptr;
      }
      *count = s->m_Count;
      return reinterpret_cast<const T*>(m_Data.data() + s->m_Offset);
    }

    const CacheSim::SerializedCaptureInfo* GetCaptureInfo() const;

    /// Symbols stored in the file by WriteSymbols. Empty when the file has none.
    bool HasStoredSymbols() const;
    std::vector<SymbolInfo> ReadStoredSymbols() const;

    /// Appends the symbols as a new section and also writes the version 2 symbol table,
    /// so that CacheSimUI shows them. Reloads the file.
    bool WriteSymbols(const std::vector<SymbolInfo>& symbols, std::string* error);

    /// Appends sections to the file and rewrites the section table at the end. Reloads the file.
    struct NewSection
    {
      uint32_t             m_Type;
      uint32_t             m_ElementSize;
      uint64_t             m_Count;
      std::vector<uint8_t> m_Bytes;
    };
    bool AppendSections(const std::vector<NewSection>& sections, std::string* error);

  private:
    std::string           m_Path;
    std::vector<uint8_t>  m_Data;
    std::vector<ModuleInfo> m_Modules;
  };

  /// Section types that only the analysis tools write.
  enum AnalysisSection : uint32_t
  {
    kSectionSymbols       = 100,   ///< SerializedResolvedSymbol entries.
    kSectionSymbolStrings = 101,   ///< UTF-8 strings, zero terminated, for kSectionSymbols.
  };

  struct SerializedResolvedSymbol
  {
    uint64_t m_Address;
    uint64_t m_FunctionStart;
    uint32_t m_FunctionOffset;   ///< Offset of the function name in the string section.
    uint32_t m_FileOffset;       ///< Offset of the file name in the string section.
    uint32_t m_Line;
    uint32_t m_Module;
  };
  static_assert(sizeof(SerializedResolvedSymbol) == 32, "file format");
}

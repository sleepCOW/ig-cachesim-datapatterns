#include "Analysis/CaptureFile.h"

#include <algorithm>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unordered_map>

using namespace CacheSim;

namespace CacheSimAnalysis
{
  namespace
  {
    std::string Utf16ToUtf8(const uint16_t* s)
    {
      std::string out;
      for (; *s; ++s)
      {
        uint32_t c = *s;
        if (c >= 0xD800 && c <= 0xDBFF && s[1] >= 0xDC00 && s[1] <= 0xDFFF)
        {
          c = 0x10000 + ((c - 0xD800) << 10) + (s[1] - 0xDC00);
          ++s;
        }
        if (c < 0x80)
          out += char(c);
        else if (c < 0x800)
        {
          out += char(0xC0 | (c >> 6));
          out += char(0x80 | (c & 0x3F));
        }
        else if (c < 0x10000)
        {
          out += char(0xE0 | (c >> 12));
          out += char(0x80 | ((c >> 6) & 0x3F));
          out += char(0x80 | (c & 0x3F));
        }
        else
        {
          out += char(0xF0 | (c >> 18));
          out += char(0x80 | ((c >> 12) & 0x3F));
          out += char(0x80 | ((c >> 6) & 0x3F));
          out += char(0x80 | (c & 0x3F));
        }
      }
      return out;
    }

    void AppendUtf16(std::vector<uint16_t>& out, const std::string& s)
    {
      for (size_t i = 0; i < s.size();)
      {
        uint32_t c = uint8_t(s[i]);
        int extra = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : 3;
        if (extra == 1) c &= 0x1F;
        else if (extra == 2) c &= 0x0F;
        else if (extra == 3) c &= 0x07;
        ++i;
        for (int k = 0; k < extra && i < s.size(); ++k, ++i)
          c = (c << 6) | (uint8_t(s[i]) & 0x3F);
        if (c >= 0x10000)
        {
          c -= 0x10000;
          out.push_back(uint16_t(0xD800 + (c >> 10)));
          out.push_back(uint16_t(0xDC00 + (c & 0x3FF)));
        }
        else
        {
          out.push_back(uint16_t(c));
        }
      }
      out.push_back(0);
    }

    template <typename T>
    void AppendPod(std::vector<uint8_t>& bytes, const T& value)
    {
      const uint8_t* p = reinterpret_cast<const uint8_t*>(&value);
      bytes.insert(bytes.end(), p, p + sizeof value);
    }
  }

  bool CaptureFile::Load(const std::string& path, std::string* error)
  {
    m_Path = path;
    m_Data.clear();
    m_Modules.clear();

    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
    {
      *error = errno == ENOENT ? path + " does not exist" : "cannot open " + path;
      return false;
    }
    fseek(f, 0, SEEK_END);
#if defined(_MSC_VER)
    const int64_t size = _ftelli64(f);
#else
    const int64_t size = ftello(f);
#endif
    fseek(f, 0, SEEK_SET);
    if (size < int64_t(sizeof(SerializedHeader)))
    {
      fclose(f);
      *error = path + " is too small to be a capture";
      return false;
    }
    m_Data.resize(size_t(size));
    const size_t read = fread(m_Data.data(), 1, m_Data.size(), f);
    fclose(f);
    if (read != m_Data.size())
    {
      *error = "cannot read " + path;
      return false;
    }

    const SerializedHeader& h = GetHeader();
    if (h.m_Magic != kFileMagic)
    {
      *error = path + " is not a CacheSim capture";
      return false;
    }
    if (h.m_Version < 2 || h.m_Version > kCurrentVersion)
    {
      *error = path + ": unsupported format version " + std::to_string(h.m_Version);
      return false;
    }

    auto in_range = [&](uint64_t offset, uint64_t bytes) { return offset + bytes <= m_Data.size(); };
    if (!in_range(h.m_FrameOffset, uint64_t(h.m_FrameCount) * 8) || !in_range(h.m_StatsOffset, uint64_t(h.m_StatsCount) * sizeof(SerializedNode)) ||
        !in_range(h.m_ModuleOffset, uint64_t(h.m_ModuleCount) * sizeof(SerializedModuleEntry)))
    {
      *error = path + " is truncated or damaged";
      return false;
    }

    if (const SerializedExtensionHeader* ext = h.GetExtension())
    {
      if (!in_range(ext->m_SectionTableOffset, uint64_t(ext->m_SectionCount) * sizeof(SerializedSection)))
      {
        *error = path + ": section table is damaged";
        return false;
      }
      const SerializedSection* table = reinterpret_cast<const SerializedSection*>(m_Data.data() + ext->m_SectionTableOffset);
      for (uint32_t i = 0; i < ext->m_SectionCount; ++i)
      {
        if (!in_range(table[i].m_Offset, table[i].m_Count * table[i].m_ElementSize))
        {
          *error = path + ": section " + std::to_string(table[i].m_Type) + " is damaged";
          return false;
        }
      }
    }

    const SerializedModuleEntry* modules = h.GetModules();
    for (uint32_t i = 0; i < h.m_ModuleCount; ++i)
    {
      ModuleInfo m;
      m.m_Path = h.GetModuleName(modules[i]);
      m.m_Base = modules[i].m_ImageBase;
      m.m_SegmentOffset = modules[i].m_ImageSegmentOffset;
      m.m_Size = modules[i].m_SizeBytes;
      m_Modules.push_back(m);
    }
    return true;
  }

  const SerializedHeader& CaptureFile::GetHeader() const
  {
    return *reinterpret_cast<const SerializedHeader*>(m_Data.data());
  }

  std::vector<uint64_t> CaptureFile::GetStack(uint32_t offset) const
  {
    std::vector<uint64_t> frames;
    const uint64_t* data = GetStackData();
    const uint32_t count = GetStackDataCount();
    for (uint32_t i = offset; i < count && data[i]; ++i)
      frames.push_back(data[i]);
    return frames;
  }

  const uint64_t* CaptureFile::GetStackData() const
  {
    return reinterpret_cast<const uint64_t*>(m_Data.data() + GetHeader().m_FrameOffset);
  }

  uint32_t CaptureFile::GetStackDataCount() const
  {
    return GetHeader().m_FrameCount;
  }

  const SerializedNode* CaptureFile::GetNodes() const
  {
    return GetHeader().GetStats();
  }

  uint32_t CaptureFile::GetNodeCount() const
  {
    return GetHeader().GetStatCount();
  }

  const SerializedSection* CaptureFile::FindSection(uint32_t type) const
  {
    return GetHeader().FindSection(type);
  }

  const SerializedCaptureInfo* CaptureFile::GetCaptureInfo() const
  {
    uint64_t count = 0;
    const SerializedCaptureInfo* info = GetSection<SerializedCaptureInfo>(kSectionCaptureInfo, &count);
    return count ? info : nullptr;
  }

  bool CaptureFile::HasStoredSymbols() const
  {
    return FindSection(kSectionSymbols) != nullptr || GetHeader().m_SymbolCount > 0;
  }

  std::vector<SymbolInfo> CaptureFile::ReadStoredSymbols() const
  {
    std::vector<SymbolInfo> result;

    uint64_t count = 0;
    const SerializedResolvedSymbol* symbols = GetSection<SerializedResolvedSymbol>(kSectionSymbols, &count);
    const SerializedSection* strings = FindSection(kSectionSymbolStrings);
    if (symbols && strings)
    {
      const char* text = reinterpret_cast<const char*>(m_Data.data() + strings->m_Offset);
      result.reserve(size_t(count));
      for (uint64_t i = 0; i < count; ++i)
      {
        SymbolInfo s;
        s.m_Address = symbols[i].m_Address;
        s.m_FunctionStart = symbols[i].m_FunctionStart;
        s.m_Function = text + symbols[i].m_FunctionOffset;
        s.m_File = text + symbols[i].m_FileOffset;
        s.m_Line = symbols[i].m_Line;
        s.m_Module = symbols[i].m_Module;
        result.push_back(std::move(s));
      }
      return result;
    }

    // Symbols that CacheSimUI stored: UTF-16 strings, no function start.
    const SerializedHeader& h = GetHeader();
    if (h.m_SymbolCount)
    {
      const SerializedSymbol* v2 = h.GetSymbols();
      const uint16_t* text = reinterpret_cast<const uint16_t*>(m_Data.data() + h.m_SymbolTextOffset);
      for (uint32_t i = 0; i < h.m_SymbolCount; ++i)
      {
        SymbolInfo s;
        s.m_Address = v2[i].m_Rip;
        s.m_Function = Utf16ToUtf8(text + v2[i].m_SymbolName);
        s.m_File = Utf16ToUtf8(text + v2[i].m_FileName);
        s.m_Line = v2[i].m_LineNumber;
        s.m_Module = v2[i].m_ModuleIndex;
        result.push_back(std::move(s));
      }
    }
    return result;
  }

  bool CaptureFile::AppendSections(const std::vector<NewSection>& sections, std::string* error)
  {
    const SerializedExtensionHeader* ext = GetHeader().GetExtension();
    if (!ext)
    {
      *error = "only format version 3 files can store new sections";
      return false;
    }

    // Keep the old entries whose type is not replaced.
    std::vector<SerializedSection> table;
    const SerializedSection* old_table = reinterpret_cast<const SerializedSection*>(m_Data.data() + ext->m_SectionTableOffset);
    for (uint32_t i = 0; i < ext->m_SectionCount; ++i)
    {
      bool replaced = false;
      for (const NewSection& s : sections)
        replaced |= s.m_Type == old_table[i].m_Type;
      if (!replaced)
        table.push_back(old_table[i]);
    }

    std::vector<uint8_t> tail;
    uint64_t end = m_Data.size();
    auto align = [&]()
    {
      while ((end + tail.size()) & 7)
        tail.push_back(0);
    };

    for (const NewSection& s : sections)
    {
      align();
      SerializedSection entry;
      entry.m_Type = s.m_Type;
      entry.m_ElementSize = s.m_ElementSize;
      entry.m_Offset = end + tail.size();
      entry.m_Count = s.m_Count;
      table.push_back(entry);
      tail.insert(tail.end(), s.m_Bytes.begin(), s.m_Bytes.end());
    }
    align();
    const uint64_t table_offset = end + tail.size();
    for (const SerializedSection& s : table)
      AppendPod(tail, s);

    FILE* f = fopen(m_Path.c_str(), "r+b");
    if (!f)
    {
      *error = "cannot write " + m_Path;
      return false;
    }
#if defined(_MSC_VER)
    _fseeki64(f, int64_t(end), SEEK_SET);
#else
    fseeko(f, off_t(end), SEEK_SET);
#endif
    fwrite(tail.data(), 1, tail.size(), f);

    SerializedExtensionHeader new_ext;
    new_ext.m_Magic = kExtensionMagic;
    new_ext.m_SectionCount = uint32_t(table.size());
    new_ext.m_SectionTableOffset = table_offset;
    fseek(f, long(sizeof(SerializedHeader)), SEEK_SET);
    fwrite(&new_ext, 1, sizeof new_ext, f);
    fclose(f);

    std::string reload_error;
    return Load(m_Path, error);
  }

  bool CaptureFile::WriteSymbols(const std::vector<SymbolInfo>& symbols, std::string* error)
  {
    // Format version 3 section: UTF-8 strings and the function start.
    NewSection entries{ kSectionSymbols, sizeof(SerializedResolvedSymbol), symbols.size(), {} };
    NewSection strings{ kSectionSymbolStrings, 1, 0, {} };
    std::unordered_map<std::string, uint32_t> string_offsets;
    auto intern = [&](const std::string& s) -> uint32_t
    {
      auto it = string_offsets.find(s);
      if (it != string_offsets.end())
        return it->second;
      const uint32_t offset = uint32_t(strings.m_Bytes.size());
      strings.m_Bytes.insert(strings.m_Bytes.end(), s.begin(), s.end());
      strings.m_Bytes.push_back(0);
      string_offsets.emplace(s, offset);
      return offset;
    };
    intern(std::string());

    for (const SymbolInfo& s : symbols)
    {
      SerializedResolvedSymbol e;
      e.m_Address = s.m_Address;
      e.m_FunctionStart = s.m_FunctionStart;
      e.m_FunctionOffset = intern(s.m_Function);
      e.m_FileOffset = intern(s.m_File);
      e.m_Line = s.m_Line;
      e.m_Module = s.m_Module;
      AppendPod(entries.m_Bytes, e);
    }
    strings.m_Count = strings.m_Bytes.size();

    if (!AppendSections({ entries, strings }, error))
      return false;

    // Version 2 symbol table for CacheSimUI: sorted by address, UTF-16 strings.
    std::vector<SymbolInfo> sorted = symbols;
    std::sort(sorted.begin(), sorted.end(), [](const SymbolInfo& a, const SymbolInfo& b) { return a.m_Address < b.m_Address; });

    std::vector<uint16_t> text;
    text.push_back(0);
    std::unordered_map<std::string, uint32_t> text_offsets;
    auto intern16 = [&](const std::string& s) -> uint32_t
    {
      if (s.empty())
        return 0;
      auto it = text_offsets.find(s);
      if (it != text_offsets.end())
        return it->second;
      const uint32_t offset = uint32_t(text.size());
      AppendUtf16(text, s);
      text_offsets.emplace(s, offset);
      return offset;
    };

    std::vector<uint8_t> tail;
    uint64_t end = m_Data.size();
    while ((end + tail.size()) & 7)
      tail.push_back(0);
    const uint64_t symbol_offset = end + tail.size();
    for (const SymbolInfo& s : sorted)
    {
      SerializedSymbol v2;
      memset(&v2, 0, sizeof v2);
      v2.m_Rip = uintptr_t(s.m_Address);
      v2.m_SymbolName = intern16(s.m_Function);
      v2.m_FileName = intern16(s.m_File);
      v2.m_ModuleIndex = s.m_Module;
      v2.m_LineNumber = s.m_Line;
      AppendPod(tail, v2);
    }
    const uint64_t text_offset = end + tail.size();
    const uint8_t* text_bytes = reinterpret_cast<const uint8_t*>(text.data());
    tail.insert(tail.end(), text_bytes, text_bytes + text.size() * sizeof(uint16_t));

    if (end + tail.size() > 0xFFFFFFFFull)
    {
      *error = "capture is larger than 4 GB: no symbol table for CacheSimUI";
      return true;
    }

    FILE* f = fopen(m_Path.c_str(), "r+b");
    if (!f)
    {
      *error = "cannot write " + m_Path;
      return false;
    }
#if defined(_MSC_VER)
    _fseeki64(f, int64_t(end), SEEK_SET);
#else
    fseeko(f, off_t(end), SEEK_SET);
#endif
    fwrite(tail.data(), 1, tail.size(), f);

    SerializedHeader header = GetHeader();
    header.m_SymbolOffset = uint32_t(symbol_offset);
    header.m_SymbolCount = uint32_t(sorted.size());
    header.m_SymbolTextOffset = uint32_t(text_offset);
    fseek(f, 0, SEEK_SET);
    fwrite(&header, 1, sizeof header, f);
    fclose(f);

    return Load(m_Path, error);
  }
}

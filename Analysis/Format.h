#pragma once

#include <stdint.h>
#include <stdio.h>
#include <string>
#include <vector>

/// Number formatting and plain-text tables for the reports.
namespace CacheSimAnalysis
{
  /// 1234 -> "1.2 K", 1234567 -> "1.2 M".
  inline std::string FormatCount(uint64_t v)
  {
    char text[32];
    if (v < 10000)
      snprintf(text, sizeof text, "%llu", (unsigned long long)v);
    else if (v < 1000000)
      snprintf(text, sizeof text, "%.1f K", v / 1e3);
    else if (v < 1000000000ull)
      snprintf(text, sizeof text, "%.1f M", v / 1e6);
    else
      snprintf(text, sizeof text, "%.1f G", v / 1e9);
    return text;
  }

  /// Decimal units: 1 MB = 1 000 000 bytes.
  inline std::string FormatBytes(uint64_t v)
  {
    char text[32];
    if (v < 10000)
      snprintf(text, sizeof text, "%llu B", (unsigned long long)v);
    else if (v < 1000000)
      snprintf(text, sizeof text, "%.1f KB", v / 1e3);
    else if (v < 1000000000ull)
      snprintf(text, sizeof text, "%.1f MB", v / 1e6);
    else
      snprintf(text, sizeof text, "%.2f GB", v / 1e9);
    return text;
  }

  inline std::string FormatPercent(double fraction, int digits = 1)
  {
    char text[32];
    snprintf(text, sizeof text, "%.*f %%", digits, fraction * 100.0);
    return text;
  }

  inline std::string FormatDouble(double v, int digits = 1)
  {
    char text[32];
    snprintf(text, sizeof text, "%.*f", digits, v);
    return text;
  }

  /// Shortens long C++ names in the middle: "Namespace::Cl...::Function".
  inline std::string Ellipsize(const std::string& s, size_t width)
  {
    if (s.size() <= width || width < 8)
      return s;
    const size_t tail = width / 2;
    const size_t head = width - tail - 3;
    return s.substr(0, head) + "..." + s.substr(s.size() - tail);
  }

  /// A table that renders as aligned plain text or as a Markdown table.
  class Table
  {
  public:
    enum Align { kLeft, kRight };

    void AddColumn(const std::string& title, Align align, size_t max_width = 0)
    {
      m_Columns.push_back({ title, align, max_width });
    }

    void AddRow(std::vector<std::string> cells)
    {
      cells.resize(m_Columns.size());
      for (size_t i = 0; i < cells.size(); ++i)
      {
        if (m_Columns[i].m_MaxWidth)
          cells[i] = Ellipsize(cells[i], m_Columns[i].m_MaxWidth);
      }
      m_Rows.push_back(std::move(cells));
    }

    bool Empty() const { return m_Rows.empty(); }

    std::string Text(const std::string& indent = "  ") const
    {
      std::vector<size_t> width(m_Columns.size());
      for (size_t c = 0; c < m_Columns.size(); ++c)
      {
        width[c] = m_Columns[c].m_Title.size();
        for (const auto& row : m_Rows)
          width[c] = row[c].size() > width[c] ? row[c].size() : width[c];
      }
      std::string out;
      auto emit = [&](const std::vector<std::string>& cells)
      {
        std::string line = indent;
        for (size_t c = 0; c < cells.size(); ++c)
        {
          const size_t pad = width[c] - cells[c].size();
          if (c)
            line += "  ";
          if (m_Columns[c].m_Align == kRight)
            line += std::string(pad, ' ') + cells[c];
          else if (c + 1 < cells.size())
            line += cells[c] + std::string(pad, ' ');
          else
            line += cells[c];
        }
        out += line + "\n";
      };
      std::vector<std::string> titles;
      for (const auto& col : m_Columns)
        titles.push_back(col.m_Title);
      emit(titles);
      for (const auto& row : m_Rows)
        emit(row);
      return out;
    }

    std::string Markdown() const
    {
      std::string out = "|";
      for (const auto& col : m_Columns)
        out += " " + col.m_Title + " |";
      out += "\n|";
      for (const auto& col : m_Columns)
        out += col.m_Align == kRight ? " ---: |" : " --- |";
      out += "\n";
      for (const auto& row : m_Rows)
      {
        out += "|";
        for (const auto& cell : row)
        {
          std::string escaped;
          for (char ch : cell)
          {
            if (ch == '|')
              escaped += "\\|";
            else
              escaped += ch;
          }
          out += " " + escaped + " |";
        }
        out += "\n";
      }
      return out;
    }

  private:
    struct Column
    {
      std::string m_Title;
      Align       m_Align;
      size_t      m_MaxWidth;
    };

    std::vector<Column>                   m_Columns;
    std::vector<std::vector<std::string>> m_Rows;
  };
}

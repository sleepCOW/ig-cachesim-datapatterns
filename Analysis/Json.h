#pragma once

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string>
#include <vector>

namespace CacheSimAnalysis
{
  /// Streaming JSON writer. Keys and values are written in call order; commas are automatic.
  class JsonWriter
  {
  public:
    explicit JsonWriter(bool pretty = true) : m_Pretty(pretty) {}

    const std::string& Text() const { return m_Out; }

    void BeginObject() { Value(); m_Out += '{'; m_Stack.push_back(true); }
    void EndObject()   { Close('}'); }
    void BeginArray()  { Value(); m_Out += '['; m_Stack.push_back(true); }
    void EndArray()    { Close(']'); }

    void Key(const char* key)
    {
      Separator();
      AppendString(key);
      m_Out += m_Pretty ? ": " : ":";
      m_AfterKey = true;
    }

    void String(const std::string& s) { Value(); AppendString(s.c_str()); }
    void Bool(bool b)                  { Value(); m_Out += b ? "true" : "false"; }
    void Null()                        { Value(); m_Out += "null"; }

    void UInt(uint64_t v)
    {
      Value();
      char text[32];
      snprintf(text, sizeof text, "%llu", (unsigned long long)v);
      m_Out += text;
    }

    void Int(int64_t v)
    {
      Value();
      char text[32];
      snprintf(text, sizeof text, "%lld", (long long)v);
      m_Out += text;
    }

    /// Writes a number with up to `digits` decimals and no trailing zeros.
    void Number(double v, int digits = 4)
    {
      Value();
      if (!isfinite(v))
      {
        m_Out += "null";
        return;
      }
      char text[64];
      snprintf(text, sizeof text, "%.*f", digits, v);
      std::string s = text;
      if (s.find('.') != std::string::npos)
      {
        while (!s.empty() && s.back() == '0')
          s.pop_back();
        if (!s.empty() && s.back() == '.')
          s.pop_back();
      }
      if (s == "-0")
        s = "0";
      m_Out += s;
    }

    // Key and value in one call.
    void KeyString(const char* k, const std::string& v) { Key(k); String(v); }
    void KeyUInt(const char* k, uint64_t v)              { Key(k); UInt(v); }
    void KeyInt(const char* k, int64_t v)                { Key(k); Int(v); }
    void KeyNumber(const char* k, double v, int digits = 4) { Key(k); Number(v, digits); }
    void KeyBool(const char* k, bool v)                  { Key(k); Bool(v); }

  private:
    void Separator()
    {
      if (m_Stack.empty())
        return;
      if (!m_Stack.back())
        m_Out += ',';
      m_Stack.back() = false;
      if (m_Pretty)
      {
        m_Out += '\n';
        m_Out.append(m_Stack.size() * 2, ' ');
      }
    }

    void Value()
    {
      if (m_AfterKey)
      {
        m_AfterKey = false;
        return;
      }
      Separator();
    }

    void Close(char c)
    {
      const bool empty = m_Stack.back();
      m_Stack.pop_back();
      if (m_Pretty && !empty)
      {
        m_Out += '\n';
        m_Out.append(m_Stack.size() * 2, ' ');
      }
      m_Out += c;
    }

    void AppendString(const char* s)
    {
      m_Out += '"';
      for (; *s; ++s)
      {
        const unsigned char c = (unsigned char)*s;
        switch (c)
        {
        case '"':  m_Out += "\\\""; break;
        case '\\': m_Out += "\\\\"; break;
        case '\n': m_Out += "\\n"; break;
        case '\r': m_Out += "\\r"; break;
        case '\t': m_Out += "\\t"; break;
        case '<':  m_Out += "\\u003c"; break;   // Safe inside an HTML <script> element.
        default:
          if (c < 0x20)
          {
            char esc[8];
            snprintf(esc, sizeof esc, "\\u%04x", c);
            m_Out += esc;
          }
          else
          {
            m_Out += char(c);
          }
        }
      }
      m_Out += '"';
    }

    std::string       m_Out;
    std::vector<bool> m_Stack;      ///< true while the container has no element yet.
    bool              m_Pretty;
    bool              m_AfterKey = false;
  };
}

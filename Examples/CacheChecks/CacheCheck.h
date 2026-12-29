// CacheCheck.h - shared code of the cache check programs.
//
// Each check program runs functions whose memory accesses are known exactly, in one capture. It
// writes the expected values next to the capture as <capture>.expected.json, and
// Tools/check_expected.py compares the reports of the capture with them.
//
// The functions use memory that only they touch: blocks of whole pages from the OS. So the fills,
// used bytes and per-call lines of each function do not depend on the other functions.

#pragma once

#include "CacheSim/CacheProfiles.h"
#include "CacheSim/CacheSim.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#define NOINLINE __declspec(noinline)
#else
#include <sys/mman.h>
#include <x86intrin.h>
#define NOINLINE __attribute__((noinline))
#endif

namespace CacheCheck
{
  constexpr size_t kLineBytes = 64;
  constexpr size_t kPageBytes = 4096;

  struct Options
  {
    std::string m_Model = CacheSim::GetCacheProfile(CacheSim::kDefaultCachePreset).m_Name;
    std::string m_Output;
  };

  /// Reads --model and --output. Returns false for an unknown argument.
  inline bool ParseOptions(int argc, char* argv[], Options* options)
  {
    for (int i = 1; i < argc; ++i)
    {
      const bool has_value = i + 1 < argc;
      if (0 == strcmp(argv[i], "--model") && has_value)
        options->m_Model = argv[++i];
      else if (0 == strcmp(argv[i], "--output") && has_value)
        options->m_Output = argv[++i];
      else
      {
        fprintf(stderr, "Unknown argument %s\nUsage: %s [--model <name>] [--output <file.csim>]\nModels:\n", argv[i], argv[0]);
        CacheSim::PrintCacheProfiles(stderr);
        return false;
      }
    }
    return true;
  }

  /// Zeroed pages from the OS. No other data shares their lines, and the first page starts a
  /// line and an L1 set.
  inline void* AllocatePages(size_t bytes)
  {
#if defined(_MSC_VER)
    return VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
#endif
  }

  inline void FreePages(void* p, size_t bytes)
  {
#if defined(_MSC_VER)
    (void)bytes;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, bytes);
#endif
  }

  /// The expected values of one capture. A path selects one number in the reports: see
  /// Tools/check_expected.py.
  class Expectations
  {
  public:
    void Exact(const std::string& path, double value, const std::string& why)
    {
      Range(path, value, value, why);
    }

    /// The reports round ratios to 4 digits.
    void Ratio(const std::string& path, double value, const std::string& why)
    {
      Range(path, value - 0.00006, value + 0.00006, why);
    }

    void Range(const std::string& path, double low, double high, const std::string& why)
    {
      m_Checks.push_back({ path, low, high, why });
    }

    /// Writes <capture>.expected.json. Returns false when the file cannot be written.
    bool Write(const char* capture_file) const
    {
      const std::string path = std::string(capture_file) + ".expected.json";
      FILE* f = fopen(path.c_str(), "w");
      if (!f)
        return false;
      fprintf(f, "{\n  \"checks\": [\n");
      for (size_t i = 0; i < m_Checks.size(); ++i)
      {
        const Check& c = m_Checks[i];
        fprintf(f, "    { \"path\": \"%s\", \"range\": [%.17g, %.17g], \"why\": \"%s\" }%s\n", c.m_Path.c_str(), c.m_Low, c.m_High,
                c.m_Why.c_str(), i + 1 < m_Checks.size() ? "," : "");
      }
      fprintf(f, "  ]\n}\n");
      fclose(f);
      printf("Expected values: %s\n", path.c_str());
      return true;
    }

  private:
    struct Check
    {
      std::string m_Path;
      double      m_Low;
      double      m_High;
      std::string m_Why;
    };

    std::vector<Check> m_Checks;
  };

  /// Loads CacheSim, selects the model and the output file, and maps this thread to core 0.
  inline bool StartCacheSim(CacheSim::DynamicLoader& cs, const Options& options)
  {
    if (!cs.Init())
      return false;
    if (!cs.SetCacheModel(options.m_Model.c_str()))
    {
      fprintf(stderr, "Unknown model %s. The models are:\n", options.m_Model.c_str());
      CacheSim::PrintCacheProfiles(stderr);
      return false;
    }
    if (!options.m_Output.empty())
      cs.SetOutputFile(options.m_Output.c_str());
    cs.SetThreadCoreMapping(cs.GetCurrentThreadId(), 0);
    return true;
  }
}

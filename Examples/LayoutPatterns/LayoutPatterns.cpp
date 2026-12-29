// LayoutPatterns.cpp - data layouts with known cache line utilization.
//
// Each pattern is one function. The comment above it gives the expected share of fetched bytes
// that the function uses. The program captures all patterns in one capture and writes the
// expected ranges next to the capture as <capture>.expected.json, so a test can compare.
//
// Usage: LayoutPatterns [--model <name>] [--output <file.csim>]
//        LayoutPatterns --counters <N> [--counters-out <folder>] [--vtune <CacheSimVTune.dll>] [--uprof <CacheSimUProf.dll>]
//
// --counters measures N executions of the same range on the real CPU, without a capture (Docs/Counters.md, Windows only).

#include "CacheSim/CacheProfiles.h"
#include "CacheSim/CacheSim.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <xmmintrin.h>

#if defined(_WIN32)
#include "Tools/Counters/CounterSession.h"
#endif

#if defined(_MSC_VER)
#define NOINLINE __declspec(noinline)
#else
#define NOINLINE __attribute__((noinline))
#endif

namespace
{
  volatile int64_t g_Sink;

  struct alignas(64) Particle
  {
    float m_Position[3];
    float m_Velocity[3];
    float m_Color[4];
    float m_Life;
    float m_Padding[5];
  };
  static_assert(sizeof(Particle) == 64, "one particle per line");

  struct HotParticle
  {
    float m_Position[3];
    float m_Life;
  };
  static_assert(sizeof(HotParticle) == 16, "four hot particles per line");

  struct alignas(64) ListNode
  {
    ListNode* m_Next;
    int32_t   m_Value;
    uint8_t   m_Payload[52];
  };
  static_assert(sizeof(ListNode) == 64, "one node per line");

  struct alignas(64) Entity
  {
    uint32_t m_Flags;
    uint8_t  m_Other[60];
  };

  struct Padded      // 24 bytes: 14 of them are padding.
  {
    bool   m_A;
    double m_B;
    bool   m_C;
  };
  static_assert(sizeof(Padded) == 24, "padded layout");

  struct Packed      // 16 bytes: 6 of them are padding.
  {
    double m_B;
    bool   m_A;
    bool   m_C;
  };
  static_assert(sizeof(Packed) == 16, "packed layout");

  uint32_t Random(uint32_t& state)
  {
    state = state * 1664525u + 1013904223u;
    return state >> 8;
  }

  // Each pattern has its own data. With a large last-level cache, a pattern that reads
  // lines another pattern loaded adds its bytes to the fills of the other pattern.
  struct Data
  {
    std::vector<Particle>    m_Particles;
    std::vector<Particle>    m_ParticlesForPosition;
    std::vector<float>       m_Life;
    std::vector<HotParticle> m_Hot;
    std::vector<ListNode>    m_Nodes;
    ListNode*                m_ListHead = nullptr;
    std::vector<int32_t>     m_Table;
    std::vector<uint8_t>     m_StrideBytes;
    std::vector<Entity>      m_Entities;
    std::vector<uint64_t>    m_CopySource;
    std::vector<uint64_t>    m_CopyDest;
    std::vector<int32_t>     m_PrefetchData;
    std::vector<uint8_t>     m_PrefetchTarget;
    std::vector<Padded>      m_Padded;
    std::vector<Packed>      m_Packed;
  };

  constexpr int kParticles = 32768;

  // Reads 4 of 64 bytes in each line: about 6.25 %.
  NOINLINE void AosReadOneField(const Data& d)
  {
    float sum = 0;
    for (const Particle& p : d.m_Particles)
      sum += p.m_Life;
    g_Sink = int64_t(sum);
  }

  // Reads all bytes of each line: about 100 %.
  NOINLINE void SoaReadOneField(const Data& d)
  {
    float sum = 0;
    for (float life : d.m_Life)
      sum += life;
    g_Sink = int64_t(sum);
  }

  // Reads 12 of 64 bytes in each line: about 18.75 %.
  NOINLINE void AosReadPosition(const Data& d)
  {
    float sum = 0;
    for (const Particle& p : d.m_ParticlesForPosition)
      sum += p.m_Position[0] + p.m_Position[1] + p.m_Position[2];
    g_Sink = int64_t(sum);
  }

  // Hot fields split into their own 16-byte struct: about 100 %.
  NOINLINE void HotColdSplit(const Data& d)
  {
    float sum = 0;
    for (const HotParticle& p : d.m_Hot)
      sum += p.m_Position[0] + p.m_Position[1] + p.m_Position[2] + p.m_Life;
    g_Sink = int64_t(sum);
  }

  // Follows m_Next and reads m_Value: 12 of 64 bytes, about 18.75 %.
  NOINLINE void LinkedListChase(const Data& d)
  {
    int64_t sum = 0;
    for (const ListNode* n = d.m_ListHead; n; n = n->m_Next)
      sum += n->m_Value;
    g_Sink = sum;
  }

  // Random 4-byte reads in a 16 MB table: about 6.25 %.
  NOINLINE void RandomGather(const Data& d)
  {
    uint32_t state = 12345;
    int64_t sum = 0;
    const uint32_t mask = uint32_t(d.m_Table.size() - 1);
    for (int i = 0; i < 65536; ++i)
      sum += d.m_Table[Random(state) & mask];
    g_Sink = sum;
  }

  // Writes 1 byte in each line: about 1.6 %.
  NOINLINE void StridedWrite(Data& d)
  {
    uint8_t* bytes = d.m_StrideBytes.data();
    const size_t size = d.m_StrideBytes.size();
    for (size_t i = 0; i < size; i += 64)
      bytes[i] = uint8_t(i);
  }

  // Tests one bit of a flag word in each line. Byte granularity: 1 to 4 of 64 bytes.
  NOINLINE void BitFlagTest(const Data& d)
  {
    int64_t count = 0;
    for (const Entity& e : d.m_Entities)
      count += (e.m_Flags & 8) ? 1 : 0;
    g_Sink = count;
  }

  // Reads and writes every byte: about 100 %.
  NOINLINE void FullCopy(Data& d)
  {
    const uint64_t* src = d.m_CopySource.data();
    uint64_t* dst = d.m_CopyDest.data();
    const size_t count = d.m_CopySource.size();
    for (size_t i = 0; i < count; ++i)
      dst[i] = src[i] + 1;
  }

  // Prefetches lines that nothing reads: unused prefetches. The data reads are about 100 %.
  NOINLINE void UselessPrefetch(const Data& d)
  {
    int64_t sum = 0;
    const char* target = reinterpret_cast<const char*>(d.m_PrefetchTarget.data());
    const size_t count = d.m_PrefetchData.size();
    for (size_t i = 0; i < count; ++i)
    {
      if ((i & 15) == 0)
        _mm_prefetch(target + i * 4, _MM_HINT_T0);
      sum += d.m_PrefetchData[i];
    }
    g_Sink = sum;
  }

  // Reads 10 of each 24 bytes: about 41.7 %.
  NOINLINE void PaddedStruct(const Data& d)
  {
    double sum = 0;
    for (const Padded& p : d.m_Padded)
      sum += p.m_B + (p.m_A ? 1 : 0) + (p.m_C ? 2 : 0);
    g_Sink = int64_t(sum);
  }

  // The same fields reordered: 10 of each 16 bytes, about 62.5 %.
  NOINLINE void PackedStruct(const Data& d)
  {
    double sum = 0;
    for (const Packed& p : d.m_Packed)
      sum += p.m_B + (p.m_A ? 1 : 0) + (p.m_C ? 2 : 0);
    g_Sink = int64_t(sum);
  }

  // Works on a local array: stack fills, which the utilization numbers keep apart.
  NOINLINE void StackHeavy()
  {
    volatile int32_t local[4096];
    for (int pass = 0; pass < 4; ++pass)
      for (int i = 0; i < 4096; ++i)
        local[i] = local[i] + i;
    g_Sink = local[17];
  }

  void Prepare(Data& d)
  {
    d.m_Particles.resize(kParticles);
    d.m_Life.resize(kParticles * 4);
    d.m_Hot.resize(kParticles);
    for (int i = 0; i < kParticles; ++i)
    {
      Particle& p = d.m_Particles[i];
      memset(&p, 0, sizeof p);
      p.m_Position[0] = float(i);
      p.m_Life = float(i & 7);
      d.m_Hot[i] = { { float(i), 1.0f, 2.0f }, float(i & 7) };
    }
    for (size_t i = 0; i < d.m_Life.size(); ++i)
      d.m_Life[i] = float(i & 15);
    d.m_ParticlesForPosition = d.m_Particles;

    // Linked list in a shuffled order, so that each step loads a new line.
    d.m_Nodes.resize(kParticles);
    std::vector<int> order(kParticles);
    for (int i = 0; i < kParticles; ++i)
      order[i] = i;
    uint32_t state = 7;
    for (int i = kParticles - 1; i > 0; --i)
      std::swap(order[i], order[Random(state) % uint32_t(i + 1)]);
    for (int i = 0; i < kParticles; ++i)
    {
      ListNode& n = d.m_Nodes[order[i]];
      n.m_Next = i + 1 < kParticles ? &d.m_Nodes[order[i + 1]] : nullptr;
      n.m_Value = i;
    }
    d.m_ListHead = &d.m_Nodes[order[0]];

    d.m_Table.resize(4 * 1024 * 1024);
    for (size_t i = 0; i < d.m_Table.size(); ++i)
      d.m_Table[i] = int32_t(i);

    d.m_StrideBytes.resize(2 * 1024 * 1024);
    d.m_Entities.resize(kParticles);
    for (int i = 0; i < kParticles; ++i)
      d.m_Entities[i].m_Flags = uint32_t(i);

    d.m_CopySource.resize(128 * 1024);
    d.m_CopyDest.resize(128 * 1024);
    for (size_t i = 0; i < d.m_CopySource.size(); ++i)
      d.m_CopySource[i] = i;

    d.m_PrefetchData.resize(kParticles * 4);
    d.m_PrefetchTarget.resize(kParticles * 16);

    d.m_Padded.resize(kParticles);
    d.m_Packed.resize(kParticles);
    for (int i = 0; i < kParticles; ++i)
    {
      d.m_Padded[i] = { (i & 1) != 0, double(i), (i & 2) != 0 };
      d.m_Packed[i] = { double(i), (i & 1) != 0, (i & 2) != 0 };
    }
  }

  // The range of the capture and of the counter session.
  NOINLINE void RunPatterns(Data& data)
  {
    AosReadOneField(data);
    SoaReadOneField(data);
    AosReadPosition(data);
    HotColdSplit(data);
    LinkedListChase(data);
    RandomGather(data);
    StridedWrite(data);
    BitFlagTest(data);
    FullCopy(data);
    UselessPrefetch(data);
    PaddedStruct(data);
    PackedStruct(data);
    StackHeavy();
  }

#if defined(_WIN32)
  // Measures the range on the real CPU. Returns the exit code of the program.
  int RunCounters(Data& data, const CacheSim::CounterSession::Options& options, const char* folder)
  {
    // Warm up: the first execution has costs that the later executions do not have, for example TLB misses.
    RunPatterns(data);
    CacheSim::CounterSession session;
    if (!session.Begin("LayoutPatterns", options))
    {
      fprintf(stderr, "No counter session: %s\n", session.GetError());
      return 1;
    }
    while (session.IsActive())
    {
      session.BeginScope();
      RunPatterns(data);
      session.EndScope();
    }
    const std::string path = session.End(folder);
    printf("Counters: %s\n", path.c_str());
    return path.empty() ? 1 : 0;
  }
#endif

  struct Expectation
  {
    const char* m_Function;
    double      m_Min;        ///< Memory fill utilization, 0 ... 1.
    double      m_Max;
  };

  const Expectation kExpectations[] =
  {
    { "AosReadOneField",  0.055, 0.075 },
    { "SoaReadOneField",  0.97,  1.00 },
    { "AosReadPosition",  0.17,  0.20 },
    { "HotColdSplit",     0.97,  1.00 },
    { "LinkedListChase",  0.17,  0.20 },
    { "RandomGather",     0.055, 0.085 },
    { "StridedWrite",     0.014, 0.020 },
    { "BitFlagTest",      0.014, 0.070 },
    { "FullCopy",         0.97,  1.00 },
    { "PaddedStruct",     0.40,  0.43 },
    { "PackedStruct",     0.61,  0.64 },
  };

  void WriteExpectations(const char* capture_file)
  {
    std::string path = std::string(capture_file) + ".expected.json";
    FILE* f = fopen(path.c_str(), "w");
    if (!f)
      return;
    fprintf(f, "{\n  \"metric\": \"memory_fill_utilization\",\n  \"functions\": {\n");
    const size_t count = sizeof kExpectations / sizeof kExpectations[0];
    for (size_t i = 0; i < count; ++i)
    {
      fprintf(f, "    \"%s\": [%.3f, %.3f]%s\n", kExpectations[i].m_Function, kExpectations[i].m_Min, kExpectations[i].m_Max,
              i + 1 < count ? "," : "");
    }
    fprintf(f, "  }\n}\n");
    fclose(f);
    printf("Expected ranges: %s\n", path.c_str());
  }
}

int main(int argc, char* argv[])
{
  const char* model = CacheSim::GetCacheProfile(CacheSim::kDefaultCachePreset).m_Name;
  const char* output = nullptr;
#if defined(_WIN32)
  CacheSim::CounterSession::Options counters;
  counters.Executions = 0;
  const char* counters_out = ".";
#endif
  for (int i = 1; i + 1 < argc; ++i)
  {
    if (0 == strcmp(argv[i], "--model"))
      model = argv[++i];
    else if (0 == strcmp(argv[i], "--output"))
      output = argv[++i];
#if defined(_WIN32)
    else if (0 == strcmp(argv[i], "--counters"))
      counters.Executions = atoi(argv[++i]);
    else if (0 == strcmp(argv[i], "--counters-out"))
      counters_out = argv[++i];
    else if (0 == strcmp(argv[i], "--vtune"))
      counters.VTuneDll = argv[++i];
    else if (0 == strcmp(argv[i], "--uprof"))
      counters.UProfDll = argv[++i];
#endif
  }

#if defined(_WIN32)
  if (counters.Executions > 0)
  {
    Data data;
    Prepare(data);
    return RunCounters(data, counters, counters_out);
  }
#endif

  CacheSim::DynamicLoader cachesim;
  if (!cachesim.Init())
    return 1;

  if (!cachesim.SetCacheModel(model))
  {
    fprintf(stderr, "Unknown model %s. The models are:\n", model);
    CacheSim::PrintCacheProfiles(stderr);
    return 1;
  }
  if (output)
    cachesim.SetOutputFile(output);

  Data data;
  Prepare(data);

  // Tags for the memory view of the reports. A real program calls this from its allocator.
  auto track = [&](const auto& v, const char* tag) { cachesim.TrackAlloc(v.data(), v.size() * sizeof(v[0]), tag); };
  track(data.m_Particles, "Particles (AoS)");
  track(data.m_ParticlesForPosition, "Particles (AoS, position pass)");
  track(data.m_Life, "Life (SoA)");
  track(data.m_Hot, "Hot particle data");
  track(data.m_Nodes, "List nodes");
  track(data.m_Table, "Random table");
  track(data.m_StrideBytes, "Stride bytes");
  track(data.m_Entities, "Entities");
  track(data.m_CopySource, "Copy source");
  track(data.m_CopyDest, "Copy destination");
  track(data.m_PrefetchData, "Prefetch data");
  track(data.m_PrefetchTarget, "Prefetch target");
  track(data.m_Padded, "Padded structs");
  track(data.m_Packed, "Packed structs");

  cachesim.SetThreadCoreMapping(cachesim.GetCurrentThreadId(), 0);
  cachesim.Start();

  RunPatterns(data);

  cachesim.End();

  const char* capture = cachesim.GetLastCaptureFile();
  printf("Capture: %s\n", capture);
  if (capture[0])
    WriteExpectations(capture);
  return 0;
}

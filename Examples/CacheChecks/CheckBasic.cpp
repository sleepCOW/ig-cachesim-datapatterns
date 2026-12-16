// CheckBasic.cpp - the simple cache check: one function for each access pattern, with exact counts.
//
// Each function reads or writes its own block of pages. The capture must give the exact number of
// fills, used bytes and written bytes for each function, the exact per-call lines and density, and
// the exact touched bytes of each block in the memory view.
//
// Usage: CheckBasic [--model jaguar|zen2] [--output <file.csim>]
//
//   ReadAll             reads all bytes of 128 lines.
//   ReadOneBytePerLine  reads 1 byte of each of 256 lines.
//   WriteHalfLines      writes the first 32 bytes of each of 128 lines.
//   IncrementAll        reads and writes all bytes of 64 lines.
//   ReadIds             reads the 4-byte ID of each 32-byte particle: 8 bytes of each line.
//   SumRangeTwice       calls SumRange two times for the same 64 lines.
//   StackOnly           uses only its stack: no data fills, no per-call lines.

#include "CacheCheck.h"

using namespace CacheCheck;

namespace
{
  CacheSim::DynamicLoader g_Cs;
  volatile uint64_t g_Sink;

  constexpr size_t kReadAllLines = 128;
  constexpr size_t kOneByteLines = 256;
  constexpr size_t kHalfLines = 128;
  constexpr size_t kIncrementLines = 64;
  constexpr size_t kParticles = 512;
  constexpr size_t kSumRangeLines = 64;
  constexpr size_t kStackBytes = 2048;   // Below 4 KB: the function needs no stack probe call.

  struct Particle
  {
    uint32_t m_Id;
    uint32_t m_Other[7];
  };
  static_assert(sizeof(Particle) == 32, "two particles in each line");

  NOINLINE uint64_t ReadAll(const uint32_t* words, size_t count)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i)
      sum += words[i];
    return sum;
  }

  NOINLINE uint64_t ReadOneBytePerLine(const uint8_t* bytes, size_t lines)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < lines; ++i)
      sum += bytes[i * kLineBytes];
    return sum;
  }

  // Volatile stores: four 8-byte writes for each line, which the compiler cannot change into a
  // call to memset.
  NOINLINE void WriteHalfLines(uint8_t* bytes, size_t lines)
  {
    for (size_t i = 0; i < lines; ++i)
    {
      volatile uint64_t* line = reinterpret_cast<volatile uint64_t*>(bytes + i * kLineBytes);
      line[0] = i;
      line[1] = i + 1;
      line[2] = i + 2;
      line[3] = i + 3;
    }
  }

  // The values that the loops add come from parameters. A constant would be a vector in the
  // read-only data of the program: one more line for the function.
  NOINLINE void IncrementAll(uint32_t* words, size_t count, uint32_t delta)
  {
    for (size_t i = 0; i < count; ++i)
      words[i] += delta;
  }

  NOINLINE uint64_t ReadIds(const Particle* particles, size_t count)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i)
      sum ^= particles[i].m_Id;
    return sum;
  }

  NOINLINE uint64_t SumRange(const uint64_t* words, size_t count, uint64_t key)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i)
      sum += words[i] ^ key;
    return sum;
  }

  // The second call finds the lines in the cache: SumRange gets the fills of the first call only.
  // The two calls touch the same lines, so this call touches 64 lines, not 128.
  NOINLINE uint64_t SumRangeTwice(const uint64_t* words, size_t count, uint64_t key)
  {
    const uint64_t first = SumRange(words, count, key);
    return first + SumRange(words, count, key + 1);
  }

  // Stack lines are not data fills, and the per-call lines do not include them.
  NOINLINE uint64_t StackOnly()
  {
    volatile uint8_t buffer[kStackBytes];
    for (size_t i = 0; i < kStackBytes; ++i)
      buffer[i] = uint8_t(i);
    uint64_t sum = 0;
    for (size_t i = 0; i < kStackBytes; i += 64)
      sum += buffer[i];
    return sum;
  }

  /// One block of pages with a tag in the memory view.
  struct Block
  {
    uint8_t* m_Bytes = nullptr;
    size_t   m_Size = 0;
    const char* m_Tag = nullptr;

    void Allocate(size_t size, const char* tag)
    {
      m_Size = size;
      m_Tag = tag;
      m_Bytes = static_cast<uint8_t*>(AllocatePages(size));
      for (size_t i = 0; i < size; ++i)
        m_Bytes[i] = uint8_t(i * 7);
      g_Cs.TrackAlloc(m_Bytes, size, tag);
    }

    void Free()
    {
      g_Cs.TrackFree(m_Bytes);
      FreePages(m_Bytes, m_Size);
    }
  };

  const char* kReadAllTag = "Basic: read all";
  const char* kOneByteTag = "Basic: one byte per line";
  const char* kHalfTag = "Basic: half lines written";
  const char* kIncrementTag = "Basic: read and write";
  const char* kParticleTag = "Basic: particles";
  const char* kSumRangeTag = "Basic: read by two calls";

  /// Checks of one function that reads or writes `lines` lines of its own block.
  /// `used` and `written` are the bytes of each line.
  void ExpectFunction(Expectations& e, const char* function, const char* tag, size_t lines, uint32_t used, uint32_t written,
                      const char* why)
  {
    const std::string f = std::string("functions[") + function + "].";
    const std::string m = std::string("memory.regions[") + tag + "].";
    const double utilization = double(used) / 64.0;
    e.Exact(f + "memory.fills", double(lines), why);
    e.Exact(f + "memory.used_bytes", double(lines * used), why);
    e.Exact(f + "memory.written_bytes", double(lines * written), why);
    e.Ratio(f + "memory.utilization", utilization, why);
    e.Exact(f + "memory.unused_prefetches", 0, "no prefetch instructions");
    e.Exact(f + "memory.invalidated_fills", 0, "one core");
    // The prologue can save registers in the home space of the caller: up to two new stack lines.
    e.Range(f + "memory.stack_fills", 0, 2, "only the stack lines of the prologue");
    e.Exact(f + "l1.fills", double(lines), "the lines of one function fit in the L1");
    e.Exact(f + "l1.used_bytes", double(lines * used), why);
    e.Range(f + "l2_data_misses", double(lines), double(lines) + 2, "one access for each line misses all levels");
    e.Exact(f + "calls.calls", 1, "one complete call");
    e.Exact(f + "calls.partial_calls", 0, "the call starts and ends in the capture");
    e.Exact(f + "calls.max_lines_per_call", double(lines), "per-call lines");
    e.Exact(f + "calls.unused_bytes", double(lines * (64 - used)), "per-call unused bytes");
    e.Ratio(f + "calls.density", utilization, why);
    e.Exact(m + "touched_bytes", double(lines * used), "memory view");
    e.Exact(m + "lines", double(lines), "memory view");
    e.Exact(m + "memory_fills", double(lines), "memory view");
  }

  void WriteExpectations(const char* capture)
  {
    Expectations e;
    ExpectFunction(e, "ReadAll", kReadAllTag, kReadAllLines, 64, 0, "all bytes read");
    ExpectFunction(e, "ReadOneBytePerLine", kOneByteTag, kOneByteLines, 1, 0, "1 of 64 bytes");
    ExpectFunction(e, "WriteHalfLines", kHalfTag, kHalfLines, 32, 32, "32 of 64 bytes written");
    e.Exact(std::string("memory.regions[") + kHalfTag + "].writes", kHalfLines * 4, "four 8-byte stores for each line");
    e.Exact(std::string("memory.regions[") + kHalfTag + "].reads", 0, "no reads");
    ExpectFunction(e, "IncrementAll", kIncrementTag, kIncrementLines, 64, 64, "all bytes read and written");
    ExpectFunction(e, "ReadIds", kParticleTag, kParticles * sizeof(Particle) / kLineBytes, 8, 0, "4 of 32 bytes");

    // SumRange: two calls, only the first one fills.
    e.Exact("functions[SumRange].memory.fills", kSumRangeLines, "the second call finds the lines in the cache");
    e.Exact("functions[SumRange].memory.used_bytes", kSumRangeLines * 64, "all bytes");
    e.Exact("functions[SumRange].l1.fills", kSumRangeLines, "the second call hits the L1");
    e.Exact("functions[SumRange].calls.calls", 2, "two complete calls");
    e.Exact("functions[SumRange].calls.max_lines_per_call", kSumRangeLines, "each call touches all lines");
    e.Ratio("functions[SumRange].calls.lines_per_call", double(kSumRangeLines), "each call touches all lines");
    e.Ratio("functions[SumRange].calls.density", 1.0, "all bytes");
    e.Exact("functions[SumRangeTwice].memory.fills", 0, "the callee causes the fills");
    e.Exact("functions[SumRangeTwice].calls.max_lines_per_call", kSumRangeLines, "the two calls touch the same lines");
    e.Ratio("functions[SumRangeTwice].calls.density", 1.0, "inclusive density");
    e.Ratio("functions[SumRangeTwice].calls.self_density", 0.0, "no own data lines");
    e.Exact(std::string("memory.regions[") + kSumRangeTag + "].memory_fills", kSumRangeLines, "memory view");
    e.Exact(std::string("memory.regions[") + kSumRangeTag + "].touched_bytes", kSumRangeLines * 64, "memory view");

    // StackOnly: stack lines are apart from the data numbers.
    e.Exact("functions[StackOnly].memory.fills", 0, "stack lines are not data fills");
    e.Exact("functions[StackOnly].l1.fills", 0, "stack lines are not data fills");
    // Earlier calls of main can fill the top lines of the buffer: they hold their return addresses.
    e.Range("functions[StackOnly].memory.stack_fills", kStackBytes / 64 - 4, kStackBytes / 64 + 2, "the lines of the 2 KB buffer");
    e.Exact("functions[StackOnly].calls.calls", 1, "one complete call");
    e.Exact("functions[StackOnly].calls.max_lines_per_call", 0, "per-call lines do not include the stack");

    e.Exact("capture.decoder.unknown_instructions", 0, "the decoder knows all instructions of the capture");
    e.Exact("capture.decoder.operands_without_size", 0, "all operands have a size");
    e.Exact("capture.decoder.bad_addresses", 0, "no bad addresses");
    e.Exact("capture.instructions_counted_once", 1, "each instruction counts one time");
    e.Exact("totals.calls.return_mismatches", 0, "all calls return normally");
    e.Write(capture);
  }
}

int main(int argc, char* argv[])
{
  Options options;
  if (!ParseOptions(argc, argv, &options) || !StartCacheSim(g_Cs, options))
    return 1;

  Block read_all, one_byte, half, increment, particles, sum_range;
  read_all.Allocate(kReadAllLines * kLineBytes, kReadAllTag);
  one_byte.Allocate(kOneByteLines * kLineBytes, kOneByteTag);
  half.Allocate(kHalfLines * kLineBytes, kHalfTag);
  increment.Allocate(kIncrementLines * kLineBytes, kIncrementTag);
  particles.Allocate(kParticles * sizeof(Particle), kParticleTag);
  sum_range.Allocate(kSumRangeLines * kLineBytes, kSumRangeTag);

  if (!g_Cs.Start())
  {
    fprintf(stderr, "Start failed\n");
    return 2;
  }

  uint64_t sink = 0;
  sink += ReadAll(reinterpret_cast<const uint32_t*>(read_all.m_Bytes), read_all.m_Size / sizeof(uint32_t));
  sink += ReadOneBytePerLine(one_byte.m_Bytes, kOneByteLines);
  WriteHalfLines(half.m_Bytes, kHalfLines);
  IncrementAll(reinterpret_cast<uint32_t*>(increment.m_Bytes), increment.m_Size / sizeof(uint32_t), uint32_t(argc + 2));
  sink += ReadIds(reinterpret_cast<const Particle*>(particles.m_Bytes), kParticles);
  sink += SumRangeTwice(reinterpret_cast<const uint64_t*>(sum_range.m_Bytes), sum_range.m_Size / sizeof(uint64_t), uint64_t(argc) << 40);
  sink += StackOnly();

  g_Cs.End();
  g_Sink = sink;

  for (Block* b : { &read_all, &one_byte, &half, &increment, &particles, &sum_range })
    b->Free();

  const char* capture = g_Cs.GetLastCaptureFile();
  printf("Capture: %s\n", capture);
  if (!capture[0])
    return 3;
  WriteExpectations(capture);
  return 0;
}

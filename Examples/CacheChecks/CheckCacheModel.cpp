// CheckCacheModel.cpp - the second cache check: the cache model and the access decoder.
//
// The functions make accesses whose cache behavior is known exactly: LRU evictions, set
// conflicts, accesses that cross a line boundary, prefetches, string instructions, atomics, bit
// tests with a register bit offset and an index gather. The checks get the cache sizes and ways
// from CacheSim/CacheProfiles.h: SetConflict and TouchLines have different results for different models.
//
// Usage: CheckCacheModel [--model <name>] [--output <file.csim>]
//
//   SumWords          two calls read the same 64 KB. The L2 keeps the lines, the L1 does not.
//   SetConflict       one line more than the ways of the L1, all in one L1 set, read in 10 rounds.
//   StraddleReads     8-byte loads that cross a line boundary.
//   StraddleSimd      16-byte SSE loads that cross a line boundary.
//   PrefetchUnused    prefetches of 32 lines that nobody reads.
//   PrefetchThenRead  prefetches of 32 lines, then 4-byte reads of the same lines.
//   RepCopy           REP MOVSB of 4096 bytes: one access for each iteration.
//   RepFill           REP STOSQ of 512 quadwords.
//   AtomicIncrements  LOCK XADD on 4 bytes of each of 64 lines.
//   BitTests          BT with a register bit offset: the bit is up to 960 bytes after the operand.
//   BitTestsNegative  BT with a negative register bit offset: the bit is before the operand.
//   IndexedGather     reads one word of each of 256 lines in the order of an index table.
//   TouchLines        two calls read 1 byte of each line of 3 MB.

#include "CacheCheck.h"

#include <emmintrin.h>
#include <xmmintrin.h>

using namespace CacheCheck;

namespace
{
  CacheSim::DynamicLoader g_Cs;
  volatile uint64_t g_Sink;

  // ---- L1 capacity --------------------------------------------------------------------------------

  constexpr size_t kTwiceBytes = 64 * 1024;   // More than each L1: LRU keeps no line for the second call.

  NOINLINE uint64_t SumWords(const uint64_t* words, size_t count)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i)
      sum += words[i];
    return sum;
  }

  // The second call reads the lines in the same order. LRU has replaced each line before its
  // next use, so each read of the second call misses the L1 and hits the L2.
  NOINLINE uint64_t ReadTwice(const uint64_t* words, size_t count)
  {
    const uint64_t first = SumWords(words, count);
    return first ^ SumWords(words, count);
  }

  // ---- L1 set conflict ----------------------------------------------------------------------------

  constexpr size_t kConflictRounds = 10;

  // The lines are 4096 bytes apart: all go into the same L1 set. With LRU, a cycle of one line more
  // than the ways of the L1 replaces each line before its next use: each read is an L1 fill.
  NOINLINE uint64_t SetConflict(const uint8_t* pages, size_t lines)
  {
    uint64_t sum = 0;
    for (size_t round = 0; round < kConflictRounds; ++round)
    {
      for (size_t i = 0; i < lines; ++i)
        sum += *static_cast<const volatile uint8_t*>(pages + i * kPageBytes);
    }
    return sum;
  }

  // ---- Line boundaries ----------------------------------------------------------------------------

  constexpr size_t kStraddleLoads = 64;
  constexpr size_t kSimdLoads = 32;

  // Each load reads bytes 60-63 of one line and bytes 0-3 of the next line.
  NOINLINE uint64_t StraddleReads(const uint8_t* bytes)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < kStraddleLoads; ++i)
    {
      uint64_t value;
      memcpy(&value, bytes + 60 + i * kLineBytes, sizeof value);
      sum += value;
    }
    return sum;
  }

  // Each load reads bytes 56-63 of one line and bytes 0-7 of the next line.
  NOINLINE uint64_t StraddleSimd(const uint8_t* bytes)
  {
    __m128i sum = _mm_setzero_si128();
    for (size_t i = 0; i < kSimdLoads; ++i)
      sum = _mm_add_epi64(sum, _mm_loadu_si128(reinterpret_cast<const __m128i*>(bytes + 56 + i * kLineBytes)));
    return uint64_t(_mm_cvtsi128_si64(sum));
  }

  // ---- Prefetch -----------------------------------------------------------------------------------

  constexpr size_t kPrefetchLines = 32;

  NOINLINE void PrefetchUnused(const uint8_t* bytes)
  {
    for (size_t i = 0; i < kPrefetchLines; ++i)
      _mm_prefetch(reinterpret_cast<const char*>(bytes + i * kLineBytes), _MM_HINT_T0);
  }

  // The prefetches cause the fills. The reads then hit the L1 and add 4 used bytes to each fill.
  NOINLINE uint64_t PrefetchThenRead(const uint8_t* bytes)
  {
    for (size_t i = 0; i < kPrefetchLines; ++i)
      _mm_prefetch(reinterpret_cast<const char*>(bytes + i * kLineBytes), _MM_HINT_T0);
    uint64_t sum = 0;
    for (size_t i = 0; i < kPrefetchLines; ++i)
      sum += *reinterpret_cast<const uint32_t*>(bytes + i * kLineBytes + 8);
    return sum;
  }

  // ---- String instructions ------------------------------------------------------------------------

  constexpr size_t kCopyBytes = 4096;
  constexpr size_t kFillQuadwords = 512;

  // A repeated string instruction traps after each iteration, so each iteration is one traced
  // instruction with a 1-byte read and a 1-byte write.
  NOINLINE void RepCopy(uint8_t* destination, const uint8_t* source)
  {
#if defined(_MSC_VER)
    __movsb(destination, source, kCopyBytes);
#else
    size_t count = kCopyBytes;
    __asm__ volatile("rep movsb" : "+D"(destination), "+S"(source), "+c"(count) : : "memory");
#endif
  }

  NOINLINE void RepFill(uint64_t* destination)
  {
#if defined(_MSC_VER)
    __stosq(reinterpret_cast<unsigned long long*>(destination), 0x0123456789ABCDEFull, kFillQuadwords);
#else
    size_t count = kFillQuadwords;
    __asm__ volatile("rep stosq" : "+D"(destination), "+c"(count) : "a"(0x0123456789ABCDEFull) : "memory");
#endif
  }

  // ---- Atomics ------------------------------------------------------------------------------------

  constexpr size_t kAtomicLines = 64;

  NOINLINE void AtomicIncrements(volatile int32_t* counters)
  {
    for (size_t i = 0; i < kAtomicLines; ++i)
    {
#if defined(_MSC_VER)
      _InterlockedIncrement(reinterpret_cast<volatile long*>(counters + i * 16));
#else
      __atomic_add_fetch(counters + i * 16, 1, __ATOMIC_SEQ_CST);
#endif
    }
  }

  // ---- Bit tests ----------------------------------------------------------------------------------

  constexpr int32_t kBitLines = 16;

  /// BT dword [base], offset. The CPU reads the dword at base + floor(offset / 32) * 4.
  inline bool TestBit(const int32_t* base, int32_t offset)
  {
#if defined(_MSC_VER)
    return _bittest(reinterpret_cast<const long*>(base), offset) != 0;
#else
    bool result;
    __asm__("btl %2, %1\n\tsetc %0" : "=r"(result) : "m"(*base), "r"(offset) : "cc");
    return result;
#endif
  }

  // Bit 512 * k + 5 is in the dword at byte 64 * k: one dword in each of 16 lines.
  NOINLINE uint64_t BitTests(const int32_t* bits)
  {
    uint64_t count = 0;
    for (int32_t k = 0; k < kBitLines; ++k)
      count += TestBit(bits, k * 512 + 5);
    return count;
  }

  // `end` is the first byte after the bitmap. Bit -512 * k - 1 is in the dword at byte
  // -64 * k - 4: bytes 60-63 of each of the 16 lines before `end`.
  NOINLINE uint64_t BitTestsNegative(const int32_t* end)
  {
    uint64_t count = 0;
    for (int32_t k = 0; k < kBitLines; ++k)
      count += TestBit(end, -k * 512 - 1);
    return count;
  }

  // ---- Index gather -------------------------------------------------------------------------------

  constexpr size_t kGatherLines = 256;

  NOINLINE uint64_t IndexedGather(const uint32_t* table, const uint16_t* indices)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < kGatherLines; ++i)
      sum += table[indices[i]];
    return sum;
  }

  // ---- L2 capacity --------------------------------------------------------------------------------

  constexpr size_t kLargeLines = 3 * 1024 * 1024 / kLineBytes;

  NOINLINE uint64_t TouchLines(const uint8_t* bytes, size_t lines)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < lines; ++i)
      sum += bytes[i * kLineBytes];
    return sum;
  }

  // Without an L3 (Jaguar), the 2 MB L2 cannot keep 3 MB: LRU replaces each line, and the second call
  // fills each line from memory again. An L3 is a victim cache of the L2, so both together keep the lines.
  NOINLINE uint64_t L2Capacity(const uint8_t* bytes)
  {
    const uint64_t first = TouchLines(bytes, kLargeLines);
    return first + TouchLines(bytes, kLargeLines) * 3;
  }

  // ---- Data and checks ----------------------------------------------------------------------------

  struct Block
  {
    uint8_t*    m_Bytes = nullptr;
    size_t      m_Size = 0;

    void Allocate(size_t size, const char* tag, size_t tracked_size = 0)
    {
      m_Size = size;
      m_Bytes = static_cast<uint8_t*>(AllocatePages(size));
      for (size_t i = 0; i < size; ++i)
        m_Bytes[i] = uint8_t(i * 13 + 1);
      g_Cs.TrackAlloc(m_Bytes, tracked_size ? tracked_size : size, tag);
    }

    void Free()
    {
      g_Cs.TrackFree(m_Bytes);
      FreePages(m_Bytes, m_Size);
    }
  };

  const char* kStraddleTag = "Model: 8-byte loads across lines";
  const char* kSimdTag = "Model: 16-byte loads across lines";
  const char* kBitsTag = "Model: bitmap";
  const char* kNegativeBitsTag = "Model: bitmap before the operand";
  const char* kTableTag = "Model: gather table";
  const char* kIndexTag = "Model: gather indices";
  const char* kLargeTag = "Model: 3 MB";

  size_t ConflictLines(const CacheSim::CacheGeometry& cache)
  {
    return cache.m_L1D.m_Ways + 1;
  }

  /// The fill checks of a function at one level.
  void ExpectFills(Expectations& e, const char* function, const char* level, double fills, double used, double written, const char* why)
  {
    const std::string f = std::string("functions[") + function + "]." + level + ".";
    e.Exact(f + "fills", fills, why);
    e.Exact(f + "used_bytes", used, why);
    e.Exact(f + "written_bytes", written, why);
    e.Ratio(f + "utilization", fills ? used / (fills * 64.0) : 0.0, why);
  }

  void ExpectCall(Expectations& e, const char* function, double calls, double lines, double density, const char* why)
  {
    const std::string f = std::string("functions[") + function + "].calls.";
    e.Exact(f + "calls", calls, why);
    e.Exact(f + "partial_calls", 0, "the calls start and end in the capture");
    e.Exact(f + "max_lines_per_call", lines, why);
    e.Ratio(f + "density", density, why);
  }

  void ExpectRegion(Expectations& e, const char* tag, double touched, double lines, double fills, const char* why)
  {
    const std::string r = std::string("memory.regions[") + tag + "].";
    e.Exact(r + "touched_bytes", touched, why);
    e.Exact(r + "lines", lines, why);
    e.Exact(r + "memory_fills", fills, why);
  }

  void WriteExpectations(const char* capture, const CacheSim::CacheGeometry& cache)
  {
    Expectations e;

    const double twice_lines = double(kTwiceBytes / 64);
    ExpectFills(e, "SumWords", "memory", twice_lines, kTwiceBytes, 0, "the L2 keeps the lines for the second call");
    ExpectFills(e, "SumWords", "l1", 2 * twice_lines, 2 * kTwiceBytes, 0, "LRU replaced each line before the second call");
    e.Exact("functions[SumWords].l2_data_misses", twice_lines, "only the first call misses the L2");
    ExpectCall(e, "SumWords", 2, twice_lines, 1.0, "each call reads all bytes");
    e.Exact("functions[ReadTwice].memory.fills", 0, "the callee causes the fills");
    ExpectCall(e, "ReadTwice", 1, twice_lines, 1.0, "the two calls touch the same lines");

    const double conflict_lines = double(ConflictLines(cache));
    ExpectFills(e, "SetConflict", "memory", conflict_lines, conflict_lines, 0, "the L2 keeps the lines");
    ExpectFills(e, "SetConflict", "l1", conflict_lines * kConflictRounds, conflict_lines * kConflictRounds, 0,
                "a cycle of one line more than the ways: each read misses");
    ExpectCall(e, "SetConflict", 1, conflict_lines, 1.0 / 64.0, "one byte of each line");

    ExpectFills(e, "StraddleReads", "memory", kStraddleLoads + 1, kStraddleLoads * 8, 0, "64 loads touch 65 lines");
    ExpectFills(e, "StraddleReads", "l1", kStraddleLoads + 1, kStraddleLoads * 8, 0, "64 loads touch 65 lines");
    e.Exact("functions[StraddleReads].l2_data_misses", kStraddleLoads, "each load misses its second line");
    ExpectCall(e, "StraddleReads", 1, kStraddleLoads + 1, kStraddleLoads * 8 / ((kStraddleLoads + 1) * 64.0), "65 lines");
    ExpectRegion(e, kStraddleTag, kStraddleLoads * 8, kStraddleLoads + 1, kStraddleLoads + 1, "65 lines");

    // No check of the misses: MSVC unrolls this loop and reorders its loads, so some loads find
    // both of their lines in the cache.
    ExpectFills(e, "StraddleSimd", "memory", kSimdLoads + 1, kSimdLoads * 16, 0, "32 loads touch 33 lines");
    ExpectCall(e, "StraddleSimd", 1, kSimdLoads + 1, kSimdLoads * 16 / ((kSimdLoads + 1) * 64.0), "33 lines");
    ExpectRegion(e, kSimdTag, kSimdLoads * 16, kSimdLoads + 1, kSimdLoads + 1, "33 lines");

    ExpectFills(e, "PrefetchUnused", "memory", kPrefetchLines, 0, 0, "prefetched lines that nobody reads");
    e.Exact("functions[PrefetchUnused].memory.unused_prefetches", kPrefetchLines, "all prefetches are unused");
    e.Exact("functions[PrefetchUnused].l1.unused_prefetches", kPrefetchLines, "all prefetches are unused");
    e.Exact("functions[PrefetchUnused].l2_data_misses", 0, "prefetches are not demand accesses");
    ExpectCall(e, "PrefetchUnused", 1, 0, 0.0, "per-call lines do not include prefetches");
    ExpectFills(e, "PrefetchThenRead", "memory", kPrefetchLines, kPrefetchLines * 4, 0, "the reads use the prefetched lines");
    ExpectFills(e, "PrefetchThenRead", "l1", kPrefetchLines, kPrefetchLines * 4, 0, "the reads hit the L1");
    e.Exact("functions[PrefetchThenRead].memory.unused_prefetches", 0, "all prefetched lines are used");
    e.Exact("functions[PrefetchThenRead].l2_data_misses", 0, "the reads hit the L1");
    ExpectCall(e, "PrefetchThenRead", 1, kPrefetchLines, 4.0 / 64.0, "4 bytes of each line");
    e.Exact("capture.accesses.prefetches", 2 * kPrefetchLines, "64 prefetch instructions");

    ExpectFills(e, "RepCopy", "memory", 2 * kCopyBytes / 64, 2 * kCopyBytes, kCopyBytes, "64 source and 64 destination lines");
    e.Range("functions[RepCopy].instructions", kCopyBytes, kCopyBytes + 32, "one traced instruction for each iteration");
    ExpectCall(e, "RepCopy", 1, 2 * kCopyBytes / 64, 1.0, "all bytes");
    ExpectFills(e, "RepFill", "memory", kFillQuadwords * 8 / 64, kFillQuadwords * 8, kFillQuadwords * 8, "64 lines written");
    e.Range("functions[RepFill].instructions", kFillQuadwords, kFillQuadwords + 32, "one traced instruction for each iteration");

    ExpectFills(e, "AtomicIncrements", "memory", kAtomicLines, kAtomicLines * 4, kAtomicLines * 4, "LOCK XADD reads and writes 4 bytes");
    ExpectCall(e, "AtomicIncrements", 1, kAtomicLines, 4.0 / 64.0, "4 bytes of each line");

    ExpectFills(e, "BitTests", "memory", kBitLines, kBitLines * 4, 0, "BT reads the dword of the bit");
    ExpectCall(e, "BitTests", 1, kBitLines, 4.0 / 64.0, "one dword in each line");
    ExpectRegion(e, kBitsTag, kBitLines * 4, kBitLines, kBitLines, "all bit reads are in the bitmap");
    ExpectFills(e, "BitTestsNegative", "memory", kBitLines, kBitLines * 4, 0, "BT reads the dword of the bit");
    ExpectRegion(e, kNegativeBitsTag, kBitLines * 4, kBitLines, kBitLines, "all bit reads are in the bitmap");

    const double gather_lines = double(kGatherLines + kGatherLines * 2 / 64);
    const double gather_used = double(kGatherLines * 4 + kGatherLines * 2);
    ExpectFills(e, "IndexedGather", "memory", gather_lines, gather_used, 0, "256 table lines and 8 index lines");
    ExpectFills(e, "IndexedGather", "l1", gather_lines, gather_used, 0, "the 264 lines fit in the L1");
    ExpectCall(e, "IndexedGather", 1, gather_lines, gather_used / (gather_lines * 64), "264 lines");
    ExpectRegion(e, kTableTag, kGatherLines * 4, kGatherLines, kGatherLines, "one word of each line");
    ExpectRegion(e, kIndexTag, kGatherLines * 2, kGatherLines * 2 / 64, kGatherLines * 2 / 64, "all index bytes");

    const bool keeps_large = cache.m_L2.m_SizeBytes + cache.m_L3.m_SizeBytes >= kLargeLines * kLineBytes;
    const double large_fills = double(keeps_large ? kLargeLines : 2 * kLargeLines);
    const char* large_why = keeps_large ? "the L2 and the L3 keep 3 MB" : "the last cache level cannot keep 3 MB";
    ExpectFills(e, "TouchLines", "memory", large_fills, large_fills, 0, large_why);
    ExpectFills(e, "TouchLines", "l1", 2 * kLargeLines, 2 * kLargeLines, 0, "the L1 cannot keep 3 MB");
    ExpectCall(e, "TouchLines", 2, kLargeLines, 1.0 / 64.0, "one byte of each line");
    ExpectRegion(e, kLargeTag, kLargeLines, kLargeLines, large_fills, large_why);

    e.Exact("capture.decoder.unknown_instructions", 0, "the decoder knows all instructions of the capture");
    e.Exact("capture.decoder.operands_without_size", 0, "all operands have a size");
    e.Exact("capture.decoder.bad_addresses", 0, "no bad addresses");
    e.Exact("totals.calls.return_mismatches", 0, "all calls return normally");
    e.Write(capture);
  }
}

int main(int argc, char* argv[])
{
  Options options;
  if (!ParseOptions(argc, argv, &options) || !StartCacheSim(g_Cs, options))
    return 1;
  const CacheSim::CacheGeometry& cache = CacheSim::FindCacheProfile(options.m_Model.c_str())->m_Geometry;

  Block twice, conflict, straddle, simd, prefetch_unused, prefetch_read, copy_source, copy_destination, fill, atomics, bits,
    negative_bits, table, indices, large;
  twice.Allocate(kTwiceBytes, "Model: 64 KB read two times");
  conflict.Allocate(ConflictLines(cache) * kPageBytes, "Model: one L1 set");
  straddle.Allocate(2 * kPageBytes, kStraddleTag);
  simd.Allocate(kPageBytes, kSimdTag);
  prefetch_unused.Allocate(kPrefetchLines * kLineBytes, "Model: unused prefetches");
  prefetch_read.Allocate(kPrefetchLines * kLineBytes, "Model: prefetched and read");
  copy_source.Allocate(kCopyBytes, "Model: copy source");
  copy_destination.Allocate(kCopyBytes, "Model: copy destination");
  fill.Allocate(kFillQuadwords * 8, "Model: REP STOSQ");
  atomics.Allocate(kAtomicLines * kLineBytes, "Model: atomics");
  bits.Allocate(kPageBytes, kBitsTag, kBitLines * kLineBytes);
  // The bitmap is the second half of its page, so that a wrong address stays in mapped memory.
  negative_bits.Allocate(kPageBytes, "Model: memory before the bitmap", kPageBytes / 2);
  g_Cs.TrackAlloc(negative_bits.m_Bytes + kPageBytes / 2, kBitLines * kLineBytes, kNegativeBitsTag);
  table.Allocate(kGatherLines * kLineBytes, kTableTag);
  indices.Allocate(kGatherLines * sizeof(uint16_t), kIndexTag);
  large.Allocate(kLargeLines * kLineBytes, kLargeTag);

  // 37 and 256 have no common factor, so the indices visit each line of the table one time.
  uint16_t* index_values = reinterpret_cast<uint16_t*>(indices.m_Bytes);
  for (size_t i = 0; i < kGatherLines; ++i)
    index_values[i] = uint16_t(((i * 37) % kGatherLines) * (kLineBytes / sizeof(uint32_t)));

  if (!g_Cs.Start())
  {
    fprintf(stderr, "Start failed\n");
    return 2;
  }

  uint64_t sink = 0;
  sink += ReadTwice(reinterpret_cast<const uint64_t*>(twice.m_Bytes), kTwiceBytes / sizeof(uint64_t));
  sink += SetConflict(conflict.m_Bytes, ConflictLines(cache));
  sink += StraddleReads(straddle.m_Bytes);
  sink += StraddleSimd(simd.m_Bytes);
  PrefetchUnused(prefetch_unused.m_Bytes);
  sink += PrefetchThenRead(prefetch_read.m_Bytes);
  RepCopy(copy_destination.m_Bytes, copy_source.m_Bytes);
  RepFill(reinterpret_cast<uint64_t*>(fill.m_Bytes));
  AtomicIncrements(reinterpret_cast<volatile int32_t*>(atomics.m_Bytes));
  sink += BitTests(reinterpret_cast<const int32_t*>(bits.m_Bytes));
  sink += BitTestsNegative(reinterpret_cast<const int32_t*>(negative_bits.m_Bytes + kPageBytes / 2 + kBitLines * kLineBytes));
  sink += IndexedGather(reinterpret_cast<const uint32_t*>(table.m_Bytes), index_values);
  sink += L2Capacity(large.m_Bytes);

  g_Cs.End();
  g_Sink = sink;

  g_Cs.TrackFree(negative_bits.m_Bytes + kPageBytes / 2);
  for (Block* b : { &twice, &conflict, &straddle, &simd, &prefetch_unused, &prefetch_read, &copy_source, &copy_destination, &fill,
                    &atomics, &bits, &negative_bits, &table, &indices, &large })
    b->Free();

  const char* capture = g_Cs.GetLastCaptureFile();
  printf("Capture: %s\n", capture);
  if (!capture[0])
    return 3;
  WriteExpectations(capture, cache);
  return 0;
}

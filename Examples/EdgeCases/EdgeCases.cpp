// EdgeCases.cpp - cases that stress the capture, the call tracker and the metrics.
//
// Each case is one or two functions. All cases run in one capture, or --case selects one case.
// The program writes the checks of the golden test next to the capture as <capture>.expected.json.
//
// Usage: EdgeCases [--model <name>] [--output <file.csim>] [--case <name>]
//
//   LineStraddle     8-byte loads from 9-byte packed records. Some loads touch two lines.
//   ColumnWalk       a column walk of a matrix with a 4096-byte row pitch, where all rows use one
//                    L1 set, and the same walk with a 4160-byte pitch.
//   FalseSharing     two threads on two cores increment two counters in one line, then two
//                    counters in two lines.
//   DeepRecursion    4001 nested calls.
//   LongJump         a longjmp out of 65 nested calls, then a normal call.
//   AllocationChurn  tracked blocks that the program frees and allocates again in the capture.
//   TagBuffer        tracked blocks that get their tag texts from one reused buffer.
//   ThreadExit       a traced thread that exits before the capture ends.
//   InstructionCount a function of exactly 1000 NOP instructions and a RET.

#include "CacheSim/CacheProfiles.h"
#include "CacheSim/CacheSim.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <thread>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#define NOINLINE __declspec(noinline)
#define ONE_NOP __nop();
// setjmp in C++: the frames between setjmp and longjmp have no objects with destructors.
#pragma warning(disable : 4611)
#else
#define NOINLINE __attribute__((noinline))
#define ONE_NOP __asm__ volatile("nop");
#endif

#define TEN_NOPS      ONE_NOP ONE_NOP ONE_NOP ONE_NOP ONE_NOP ONE_NOP ONE_NOP ONE_NOP ONE_NOP ONE_NOP
#define HUNDRED_NOPS  TEN_NOPS TEN_NOPS TEN_NOPS TEN_NOPS TEN_NOPS TEN_NOPS TEN_NOPS TEN_NOPS TEN_NOPS TEN_NOPS
#define THOUSAND_NOPS HUNDRED_NOPS HUNDRED_NOPS HUNDRED_NOPS HUNDRED_NOPS HUNDRED_NOPS \
                      HUNDRED_NOPS HUNDRED_NOPS HUNDRED_NOPS HUNDRED_NOPS HUNDRED_NOPS

namespace
{
  CacheSim::DynamicLoader g_Cs;
  volatile int64_t g_Sink;

  // ---- LineStraddle -------------------------------------------------------------------------------

#pragma pack(push, 1)
  struct PackedRecord
  {
    uint8_t  m_Tag;
    uint64_t m_Value;
  };
#pragma pack(pop)
  static_assert(sizeof(PackedRecord) == 9, "packed record");

  constexpr int kRecords = 65536;

  // Reads 8 of each 9 bytes: about 88.9 %. A load at a line offset above 56 touches two lines,
  // so the bytes of the second line must count too.
  NOINLINE void LineStraddle(const PackedRecord* records)
  {
    uint64_t sum = 0;
    for (int i = 0; i < kRecords; ++i)
      sum += records[i].m_Value;
    g_Sink = int64_t(sum);
  }

  // ---- ColumnWalk ---------------------------------------------------------------------------------

  constexpr int kRows = 64;
  constexpr int kColumns = 1024;
  constexpr int kPow2Pitch = 1024;           // Floats. 4096 bytes: all rows map to one L1 set.
  constexpr int kPaddedPitch = 1024 + 16;    // Floats. 4160 bytes: each row maps to another set.

  // The 64 rows compete for the 8 ways of one L1 set. Each L1 fill serves one 4-byte read before
  // the next rows evict it: about 6.25 % at L1. The L2 keeps all rows, so the memory fills and
  // the per-call density stay at about 100 %. Only the L1 numbers show the set conflict.
  NOINLINE void ColumnWalkPow2(const float* matrix)
  {
    float sum = 0;
    for (int c = 0; c < kColumns; ++c)
      for (int r = 0; r < kRows; ++r)
        sum += matrix[r * kPow2Pitch + c];
    g_Sink = int64_t(sum);
  }

  // The same walk. The rows map to different sets, so a line stays for its 16 columns: about 100 %.
  NOINLINE void ColumnWalkPadded(const float* matrix)
  {
    float sum = 0;
    for (int c = 0; c < kColumns; ++c)
      for (int r = 0; r < kRows; ++r)
        sum += matrix[r * kPaddedPitch + c];
    g_Sink = int64_t(sum);
  }

  // ---- FalseSharing -------------------------------------------------------------------------------

  constexpr int kCounterSteps = 20000;

  struct alignas(64) SharedLine
  {
    volatile int64_t m_Counters[2];   // One counter for each thread, both in one line.
  };

  struct alignas(64) OwnLine
  {
    volatile int64_t m_Counter;
  };

  SharedLine g_SharedLine;
  OwnLine    g_OwnLines[2];

  // Each write of one core removes the line from the other core: many L1 fills that use 8 bytes.
  NOINLINE void FalseSharingLoop(volatile int64_t* counter)
  {
    for (int i = 0; i < kCounterSteps; ++i)
      *counter = *counter + 1;
  }

  // The same work with one line for each counter: about one fill for each thread. The step count
  // is different, so that the linker does not merge the two functions.
  NOINLINE void OwnLineLoop(volatile int64_t* counter)
  {
    for (int i = 0; i < kCounterSteps + 1; ++i)
      *counter = *counter + 1;
  }

  /// A second traced thread. It runs one job at a time and stays alive until the capture ends.
  class Helper
  {
  public:
    enum Job { kNone, kFalseSharing, kOwnLine, kQuit };

    void Start(int core)
    {
      m_Thread = std::thread([this, core]()
      {
        g_Cs.SetThreadCoreMapping(g_Cs.GetCurrentThreadId(), core);
        for (;;)
        {
          Job job;
          {
            std::unique_lock<std::mutex> lock(m_Mutex);
            m_Ready = true;
            m_Changed.notify_all();
            m_Changed.wait(lock, [this]() { return m_Job != kNone; });
            job = m_Job;
          }
          if (job == kQuit)
            return;
          if (job == kFalseSharing)
            FalseSharingLoop(&g_SharedLine.m_Counters[1]);
          else
            OwnLineLoop(&g_OwnLines[1].m_Counter);
          std::lock_guard<std::mutex> lock(m_Mutex);
          m_Job = kNone;
          m_Changed.notify_all();
        }
      });
      std::unique_lock<std::mutex> lock(m_Mutex);
      m_Changed.wait(lock, [this]() { return m_Ready; });
    }

    /// Runs the job on the helper thread and on this thread at the same time.
    void RunWithHelper(Job job)
    {
      {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Job = job;
        m_Changed.notify_all();
      }
      if (job == kFalseSharing)
        FalseSharingLoop(&g_SharedLine.m_Counters[0]);
      else
        OwnLineLoop(&g_OwnLines[0].m_Counter);
      std::unique_lock<std::mutex> lock(m_Mutex);
      m_Changed.wait(lock, [this]() { return m_Job == kNone; });
    }

    void Stop()
    {
      if (!m_Thread.joinable())
        return;
      {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Job = kQuit;
        m_Changed.notify_all();
      }
      m_Thread.join();
    }

  private:
    std::thread             m_Thread;
    std::mutex              m_Mutex;
    std::condition_variable m_Changed;
    Job                     m_Job = kNone;
    bool                    m_Ready = false;
  };

  NOINLINE void FalseSharing(Helper& helper)
  {
    helper.RunWithHelper(Helper::kFalseSharing);
    helper.RunWithHelper(Helper::kOwnLine);
  }

  // ---- DeepRecursion ------------------------------------------------------------------------------

  constexpr int kRecursionDepth = 4000;

  // 4001 calls. Each call reads one value: the inner calls touch one line, the outer calls many.
  NOINLINE int64_t Recurse(const int32_t* values, int depth)
  {
    volatile int32_t value = values[depth];
    if (depth == 0)
      return value;
    return Recurse(values, depth - 1) + value;
  }

  NOINLINE void DeepRecursion(const int32_t* values)
  {
    g_Sink = Recurse(values, kRecursionDepth);
  }

  // ---- LongJump -----------------------------------------------------------------------------------

  constexpr int kJumpDepth = 64;
  constexpr int kJumpValues = 4096;
  jmp_buf g_JumpBuffer;

  NOINLINE void JumpDeep(int depth)
  {
    volatile int32_t value = depth;
    if (depth == 0)
      longjmp(g_JumpBuffer, 1);
    JumpDeep(depth - 1);
    g_Sink = value;
  }

  // Runs after the longjmp. The call tracker must see one complete call that reads 16 KB.
  NOINLINE int64_t SumAfterJump(const int32_t* values)
  {
    int64_t sum = 0;
    for (int i = 0; i < kJumpValues; ++i)
      sum += values[i];
    return sum;
  }

  NOINLINE void LongJump(const int32_t* values)
  {
    if (setjmp(g_JumpBuffer) == 0)
      JumpDeep(kJumpDepth);
    g_Sink = SumAfterJump(values);
  }

  // ---- AllocationChurn ----------------------------------------------------------------------------

  constexpr int    kChurnBlocks = 256;
  constexpr size_t kChurnBytes = 48;
  const char*      kFreedTag = "Bullets (freed in the capture)";
  const char*      kLiveTag = "Sparks (new blocks at the same addresses)";

  // The heap gives the freed addresses to the new blocks. The page counters of the capture have
  // no time, so the memory view must share the lines of a reused address between the two tags.
  NOINLINE void AllocationChurn(void** live)
  {
    void* blocks[kChurnBlocks];
    for (int i = 0; i < kChurnBlocks; ++i)
    {
      blocks[i] = malloc(kChurnBytes);
      g_Cs.TrackAlloc(blocks[i], kChurnBytes, kFreedTag);
      memset(blocks[i], 1, kChurnBytes);
    }
    for (int i = 0; i < kChurnBlocks; ++i)
    {
      g_Cs.TrackFree(blocks[i]);
      free(blocks[i]);
    }
    for (int i = 0; i < kChurnBlocks; ++i)
    {
      live[i] = malloc(kChurnBytes);
      g_Cs.TrackAlloc(live[i], kChurnBytes, kLiveTag);
      memset(live[i], 2, kChurnBytes);
    }
  }

  // ---- TagBuffer ----------------------------------------------------------------------------------

  constexpr int    kTagBlocks = 4;
  constexpr size_t kTagBlockBytes = 256;

  /// Gives each block a tag that the program formats into one reused buffer. CacheSim copies the
  /// tag text, so each block must keep its own tag.
  void TrackFormattedTags(uint8_t* blocks)
  {
    char tag[64];
    for (int i = 0; i < kTagBlocks; ++i)
    {
      snprintf(tag, sizeof tag, "Formatted tag %d", i);
      g_Cs.TrackAlloc(blocks + i * kTagBlockBytes, kTagBlockBytes, tag);
    }
  }

  // Writes all bytes of the blocks: each tag gets the 256 bytes of its block.
  NOINLINE void TagBuffer(uint8_t* blocks)
  {
    memset(blocks, 3, kTagBlocks * kTagBlockBytes);
  }

  // ---- ThreadExit ---------------------------------------------------------------------------------

  // Work of the thread that exits. It is not the same as SumAfterJump, so that the linker does not
  // merge the two functions.
  NOINLINE int64_t ShortLivedWork(const int32_t* values)
  {
    int64_t sum = 0;
    for (int i = 0; i < kJumpValues; ++i)
      sum ^= int64_t(values[i]) * 3;
    return sum;
  }

  /// A traced thread that waits for the capture, does its work and exits.
  class ShortLivedThread
  {
  public:
    void Start(int core, const int32_t* values)
    {
      m_Thread = std::thread([this, core, values]()
      {
        g_Cs.SetThreadCoreMapping(g_Cs.GetCurrentThreadId(), core);
        std::unique_lock<std::mutex> lock(m_Mutex);
        m_Ready = true;
        m_Changed.notify_all();
        m_Changed.wait(lock, [this]() { return m_Go; });
        lock.unlock();
        g_Sink = ShortLivedWork(values);
      });
      std::unique_lock<std::mutex> lock(m_Mutex);
      m_Changed.wait(lock, [this]() { return m_Ready; });
    }

    void RunAndJoin()
    {
      {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Go = true;
        m_Changed.notify_all();
      }
      m_Thread.join();
    }

  private:
    std::thread             m_Thread;
    std::mutex              m_Mutex;
    std::condition_variable m_Changed;
    bool                    m_Ready = false;
    bool                    m_Go = false;
  };

  NOINLINE void ThreadExit(ShortLivedThread& thread)
  {
    thread.RunAndJoin();
  }

  // ---- InstructionCount ---------------------------------------------------------------------------

  // The 1000 NOPs and the RET are 1001 instructions. MSVC puts one more NOP at the function start.
  NOINLINE void NopBlock()
  {
    THOUSAND_NOPS
  }

  // ---- Data and checks ----------------------------------------------------------------------------

  /// Returns a pointer into `storage` that is aligned to `alignment` bytes.
  template <typename T>
  T* Aligned(std::vector<uint8_t>& storage, size_t count, size_t alignment)
  {
    storage.resize(count * sizeof(T) + alignment);
    const uintptr_t p = (reinterpret_cast<uintptr_t>(storage.data()) + alignment - 1) & ~uintptr_t(alignment - 1);
    return reinterpret_cast<T*>(p);
  }

  struct Data
  {
    std::vector<uint8_t> m_RecordStorage, m_Pow2Storage, m_PaddedStorage, m_JumpStorage, m_ThreadStorage, m_TagStorage;
    PackedRecord*        m_Records = nullptr;
    float*               m_Pow2 = nullptr;
    float*               m_Padded = nullptr;
    std::vector<int32_t> m_RecursionValues;
    int32_t*             m_JumpValues = nullptr;
    int32_t*             m_ThreadValues = nullptr;
    uint8_t*             m_TagBlocks = nullptr;
    void*                m_Live[kChurnBlocks] = {};
  };

  void Prepare(Data& d)
  {
    d.m_Records = Aligned<PackedRecord>(d.m_RecordStorage, kRecords, 64);
    for (int i = 0; i < kRecords; ++i)
      d.m_Records[i] = { uint8_t(i), uint64_t(i) * 7 };

    d.m_Pow2 = Aligned<float>(d.m_Pow2Storage, size_t(kRows) * kPow2Pitch, 4096);
    d.m_Padded = Aligned<float>(d.m_PaddedStorage, size_t(kRows) * kPaddedPitch, 4096);
    for (int r = 0; r < kRows; ++r)
    {
      for (int c = 0; c < kColumns; ++c)
      {
        d.m_Pow2[r * kPow2Pitch + c] = float(c & 7);
        d.m_Padded[r * kPaddedPitch + c] = float(c & 7);
      }
    }

    d.m_RecursionValues.resize(kRecursionDepth + 1);
    for (int i = 0; i <= kRecursionDepth; ++i)
      d.m_RecursionValues[i] = i & 15;

    d.m_TagBlocks = Aligned<uint8_t>(d.m_TagStorage, kTagBlocks * kTagBlockBytes, 64);
    d.m_JumpValues = Aligned<int32_t>(d.m_JumpStorage, kJumpValues, 64);
    d.m_ThreadValues = Aligned<int32_t>(d.m_ThreadStorage, kJumpValues, 64);
    for (int i = 0; i < kJumpValues; ++i)
    {
      d.m_JumpValues[i] = i;
      d.m_ThreadValues[i] = i;
    }
  }

  /// One check of the golden test: a value in the report JSON and its range.
  struct Check
  {
    const char* m_Case;
    const char* m_Path;
    double      m_Min;
    double      m_Max;
    const char* m_Why;
  };

  // Paths: "functions[Name].x.y" selects a function of the "top" report, other paths start at the
  // root of the "export" report. tools/check_expected.py evaluates them.
  const Check kChecks[] =
  {
    { "LineStraddle",    "functions[LineStraddle].memory.utilization",      0.87,  0.90, "8 of 9 bytes" },
    { "LineStraddle",    "functions[LineStraddle].calls.density",           0.87,  0.90, "8 of 9 bytes" },
    { "ColumnWalk",      "functions[ColumnWalkPow2].l1.utilization",        0.055, 0.10, "set conflict: 4 of 64 bytes per L1 fill" },
    { "ColumnWalk",      "functions[ColumnWalkPow2].memory.utilization",    0.97,  1.00, "the L2 keeps the rows" },
    { "ColumnWalk",      "functions[ColumnWalkPow2].calls.density",         0.97,  1.00, "per-call density does not see sets" },
    { "ColumnWalk",      "functions[ColumnWalkPadded].l1.utilization",      0.97,  1.00, "no set conflict" },
    { "FalseSharing",    "functions[FalseSharingLoop].l1.fills",            500,   1e12, "the other core takes the line" },
    { "FalseSharing",    "functions[FalseSharingLoop].l1.invalidated_fills", 500,  1e12, "fills that another core's write ended" },
    { "FalseSharing",    "functions[OwnLineLoop].l1.fills",                 1,     8,    "one line for each thread" },
    { "DeepRecursion",   "functions[Recurse].calls.calls",                  4001,  4001, "all calls complete" },
    { "DeepRecursion",   "totals.calls.max_depth",                          4001,  1e12, "the shadow stack grows" },
    { "LongJump",        "functions[JumpDeep].calls.calls",                 65,    65,   "frames that the longjmp left" },
    { "LongJump",        "functions[SumAfterJump].calls.calls",             1,     1,    "tracking continues after the jump" },
    { "LongJump",        "functions[SumAfterJump].calls.density",           0.97,  1.00, "16 KB of contiguous reads" },
    { "LongJump",        "totals.calls.return_mismatches",                  1,     1e12, "the longjmp is a mismatch" },
    { "AllocationChurn", "memory.regions[Bullets (freed in the capture)].touched_bytes",            1, 1e12, "freed blocks keep their bytes" },
    { "AllocationChurn", "memory.regions[Sparks (new blocks at the same addresses)].touched_bytes", 1, 1e12, "new blocks get their bytes" },
    { "AllocationChurn", "memory.regions[Bullets (freed in the capture)].density",                  0, 1,    "a line counts once per tag" },
    { "AllocationChurn", "memory.regions[Sparks (new blocks at the same addresses)].density",       0, 1,    "a line counts once per tag" },
    { "TagBuffer",       "memory.regions[Formatted tag 0].touched_bytes",   256,   256,  "each block keeps its own tag" },
    { "TagBuffer",       "memory.regions[Formatted tag 3].touched_bytes",   256,   256,  "each block keeps its own tag" },
    { "ThreadExit",      "functions[ShortLivedWork].calls.calls",           1,     1,    "the exited thread was traced" },
    { "InstructionCount", "functions[NopBlock].instructions",               1001,  1002, "each instruction counts one time" },
  };

  void WriteExpectations(const char* capture_file, const std::string& only)
  {
    const std::string path = std::string(capture_file) + ".expected.json";
    FILE* f = fopen(path.c_str(), "w");
    if (!f)
      return;
    fprintf(f, "{\n  \"checks\": [\n");
    bool first = true;
    for (const Check& c : kChecks)
    {
      if (!only.empty() && only != c.m_Case)
        continue;
      fprintf(f, "%s    { \"path\": \"%s\", \"range\": [%.17g, %.17g], \"why\": \"%s: %s\" }", first ? "" : ",\n", c.m_Path, c.m_Min,
              c.m_Max, c.m_Case, c.m_Why);
      first = false;
    }
    fprintf(f, "\n  ]\n}\n");
    fclose(f);
    printf("Expected ranges: %s\n", path.c_str());
  }
}

int main(int argc, char* argv[])
{
  const char* model = CacheSim::GetCacheProfile(CacheSim::kDefaultCachePreset).m_Name;
  const char* output = nullptr;
  std::string only;
  for (int i = 1; i + 1 < argc; ++i)
  {
    if (0 == strcmp(argv[i], "--model"))
      model = argv[++i];
    else if (0 == strcmp(argv[i], "--output"))
      output = argv[++i];
    else if (0 == strcmp(argv[i], "--case"))
      only = argv[++i];
  }
  auto wanted = [&only](const char* name) { return only.empty() || only == name; };

  if (!g_Cs.Init())
    return 1;
  if (!g_Cs.SetCacheModel(model))
  {
    fprintf(stderr, "Unknown model %s. The models are:\n", model);
    CacheSim::PrintCacheProfiles(stderr);
    return 1;
  }
  if (output)
    g_Cs.SetOutputFile(output);
  g_Cs.SetThreadCoreMapping(g_Cs.GetCurrentThreadId(), 0);

  Data data;
  Prepare(data);

  // Threads must exist and have a core before the capture starts. The helper is in
  // another cluster than core 0 when the CPU has more than one.
  const CacheSim::CacheProfile& profile = *CacheSim::FindCacheProfile(model);
  const uint32_t per_cluster = CacheSim::GetCoresPerCluster(profile);
  Helper helper;
  if (wanted("FalseSharing"))
    helper.Start(per_cluster < profile.m_Cores ? int(per_cluster) : 1);
  ShortLivedThread short_lived;
  if (wanted("ThreadExit"))
    short_lived.Start(2, data.m_ThreadValues);

  g_Cs.TrackAlloc(data.m_Records, uint64_t(kRecords) * sizeof(PackedRecord), "Packed records");
  g_Cs.TrackAlloc(data.m_Pow2, uint64_t(kRows) * kPow2Pitch * sizeof(float), "Matrix, 4096-byte pitch");
  g_Cs.TrackAlloc(data.m_Padded, uint64_t(kRows) * kPaddedPitch * sizeof(float), "Matrix, 4160-byte pitch");
  if (wanted("TagBuffer"))
    TrackFormattedTags(data.m_TagBlocks);

  if (!g_Cs.Start())
  {
    fprintf(stderr, "Start failed\n");
    return 2;
  }

  if (wanted("LineStraddle"))
    LineStraddle(data.m_Records);
  if (wanted("ColumnWalk"))
  {
    ColumnWalkPow2(data.m_Pow2);
    ColumnWalkPadded(data.m_Padded);
  }
  if (wanted("FalseSharing"))
    FalseSharing(helper);
  if (wanted("DeepRecursion"))
    DeepRecursion(data.m_RecursionValues.data());
  if (wanted("LongJump"))
    LongJump(data.m_JumpValues);
  if (wanted("AllocationChurn"))
    AllocationChurn(data.m_Live);
  if (wanted("TagBuffer"))
    TagBuffer(data.m_TagBlocks);
  if (wanted("ThreadExit"))
    ThreadExit(short_lived);
  if (wanted("InstructionCount"))
    NopBlock();

  g_Cs.End();
  helper.Stop();

  for (void* p : data.m_Live)
  {
    if (p)
    {
      g_Cs.TrackFree(p);
      free(p);
    }
  }

  const char* capture = g_Cs.GetLastCaptureFile();
  printf("Capture: %s\n", capture);
  if (capture[0])
    WriteExpectations(capture, only);
  return 0;
}

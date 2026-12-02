#pragma once

///////////
// This file contains common code for all platform
// It must be included exactly ONCE for the entire library
//////////

#include "Precompiled.h"

#include "CacheSim.h"
#include "CacheSimInternals.h"
#include "CacheSimData.h"
#include "GenericHashTable.h"
#include "Md5.h"
#include "AccessDecoder.h"
#include "ByteMask.h"
#include "CacheModel.h"

#include <chrono>
#include <stdlib.h>
#include <time.h>
#if !defined(_MSC_VER)
#include <sys/stat.h>
#endif

extern "C"
{
#include "udis86/udis86.h"
}

#define ARRAY_SIZE(a) (sizeof(a)/sizeof(a[0]))



namespace CacheSim
{
  enum
  {
    kMaxCalls = 128,
    kMaxThreads = 128,
  };

  struct StackKey
  {
    StackKey() {}

    StackKey(const uintptr_t frames[], size_t frame_count)
    {
      md5_state_t s;
      md5_init(&s);
      md5_append(&s, (const uint8_t*)frames, int(frame_count * sizeof frames[0]));
      md5_finish(&s, m_Hash);
    }

    bool IsValid() const
    {
      return 0 != (m_Qwords[0] | m_Qwords[1]);
    }

    void Invalidate()
    {
      m_Qwords[0] = m_Qwords[1] = 0;
    }

    union
    {
      uint8_t   m_Hash[16];
      uint32_t  m_Dwords[4];
      uint64_t  m_Qwords[2];
    };
  };


  struct ThreadState
  {
    int32_t     m_Generation;
    ud_t        m_Disassembler;
    uint32_t    m_StackIndex;                 ///< Index of current stack in callstack data. Recomputed whenever the call stack contents changes.
    int         m_LogicalCoreIndex;           ///< Index of logical core, -1
    uint32_t    m_ThreadSlot;                 ///< Index into g_Threads.
    uint64_t    m_StackLow;                   ///< Stack range of the thread: [low, high). Zero when not known.
    uint64_t    m_StackHigh;
  };

#if defined(_MSC_VER)
  static thread_local ThreadState s_ThreadState;
#else
  // This is required to guarantee that we don't perform a dynamic memory allocation on first access resulting in a potential deadlock
  static thread_local ThreadState s_ThreadState __attribute__((tls_model("initial-exec")));
#endif

  static volatile int32_t g_Generation = 1;
  static uint32_t g_TraceEnabled = 0;

  static volatile int32_t g_Lock;
  static CacheSim::CacheModel g_Cache;

  static int s_CoreMappingCount = 0;
  static struct { uint64_t m_ThreadId; int m_LogicalCore; } s_CoreMappings[128];

  class AutoSpinLock
  {
  public:
    AutoSpinLock()
    {
      int count = 0;
      while (AtomicCompareExchange(&g_Lock, 1, 0) == 1)
      {
        if (count++ == 1000)
        {
          IG_ThreadYield();
          count = 0;
        }
      }
    }

    ~AutoSpinLock()
    {
      g_Lock = 0;
    }
  };

  struct StackValue
  {
    StackValue() : m_Offset(0), m_Count(0) {}

    uint32_t  m_Offset;
    uint32_t  m_Count;
  };

  struct RipKey
  {
    RipKey() : m_Rip(0), m_StackOffset(0) {}
    RipKey(uintptr_t rip, uint32_t stack_offset) : m_Rip(rip), m_StackOffset(stack_offset) {}
    uintptr_t m_Rip;
    uint32_t  m_StackOffset;
  };

  bool operator==(const RipKey& l, const RipKey& r)
  {
    return l.m_Rip == r.m_Rip && l.m_StackOffset == r.m_StackOffset;
  }

  /// Fill statistics of one node. Allocated on the first residency that the node causes.
  struct NodeFillStats
  {
    uint64_t  m_Fills[kFillLevels];
    uint64_t  m_UsedBytes[kFillLevels];
    uint64_t  m_WrittenBytes[kFillLevels];
    uint32_t  m_UnusedPrefetches[kFillLevels];
    uint32_t  m_StackFills[kFillLevels];
  };

  struct RipStats
  {
    RipStats() { memset(this, 0, sizeof *this); }

    uint32_t        m_Stats[CacheSim::kAccessResultCount];
    uint32_t        m_L3Hits;
    uintptr_t       m_Rip;
    NodeFillStats*  m_Fill;
  };

  bool operator==(const StackKey& l, const StackKey& r)
  {
    return 0 == memcmp(l.m_Hash, r.m_Hash, sizeof l.m_Hash);
  }

  uint32_t HashTypeOverload(const CacheSim::StackKey& key)
  {
    return key.m_Dwords[0];
  }

  uint32_t HashTypeOverload(const CacheSim::RipKey& key)
  {
    return uint32_t(key.m_Rip ^ (key.m_Rip >> 32) * 33 + 61 * key.m_StackOffset);
  }

  /// Maps 128-bit hash digests to call stacks.
  static GenericHashTable<StackKey, StackValue> g_Stacks;
  /// Maps RIP+Stack before that to stats
  static GenericHashTable<RipKey, RipStats> g_Stats;
  /// Raw storage array for stack trace values
  static struct
  {
    uintptr_t*  m_Frames;
    uint32_t    m_Count;
    uint32_t    m_ReserveCount;
  } g_StackData;

  /// Bump allocator for capture data that the trap handler creates. The CRT heap is not safe
  /// there: the traced thread can hold the heap lock. Freed as a whole at capture end.
  class ChunkAllocator
  {
    struct Chunk
    {
      Chunk*  m_Next;
      size_t  m_Size;
      size_t  m_Used;
    };

    Chunk* m_Head = nullptr;

  public:
    void* Alloc(size_t size)
    {
      size = (size + 15) & ~size_t(15);
      if (!m_Head || m_Head->m_Used + size > m_Head->m_Size)
      {
        const size_t chunk_size = size + sizeof(Chunk) > (1u << 20) ? size + sizeof(Chunk) : (1u << 20);
        Chunk* chunk = static_cast<Chunk*>(VirtualMemoryAlloc(chunk_size));
        chunk->m_Next = m_Head;
        chunk->m_Size = chunk_size;
        chunk->m_Used = (sizeof(Chunk) + 15) & ~size_t(15);
        m_Head = chunk;
      }
      void* result = reinterpret_cast<uint8_t*>(m_Head) + m_Head->m_Used;
      m_Head->m_Used += size;
      memset(result, 0, size);
      return result;
    }

    void FreeAll()
    {
      while (m_Head)
      {
        Chunk* next = m_Head->m_Next;
        VirtualMemoryFree(m_Head, m_Head->m_Size);
        m_Head = next;
      }
    }
  };

  static ChunkAllocator g_CaptureAllocator;

  struct RipFillHistogram
  {
    RipFillHistogram() { memset(this, 0, sizeof *this); }

    uint32_t m_UsedBytes[kFillLevels][kUsedBytesBins];
    uint32_t m_ByteUse[64];     ///< Memory fills that used byte N of the line.
  };

  /// Data fills by instruction address (all call stacks), by number of used bytes.
  static GenericHashTable<uint64_t, RipFillHistogram> g_RipHistograms;

  /// Shows how much of the instruction stream the decoder understood during one capture.
  struct DecoderStats
  {
    uint64_t m_Instructions;
    uint64_t m_InvalidInstructions;   ///< Unknown to the decoder: their memory accesses are lost.
    uint64_t m_UnknownSizeOperands;   ///< Memory operands without a size: not simulated.
    uint64_t m_BadAddresses;          ///< Zero or kernel addresses: not simulated.
    uint64_t m_TooManyAccesses;
    uint64_t m_Reads;
    uint64_t m_Writes;
    uint64_t m_Prefetches;
    uint64_t m_StackReads;
    uint64_t m_StackWrites;
    uint64_t m_L3Hits;
  };

  static DecoderStats g_DecoderStats;
  static SerializedFillTotals g_FillTotals[kFillLevels];

  /// The first distinct instructions that the decoder does not know, with their bytes.
  enum { kMaxInvalidInstructions = 32 };
  static SerializedInvalidInstruction g_InvalidInstructions[kMaxInvalidInstructions];
  static uint32_t g_InvalidInstructionCount;

  /// Threads that executed traced instructions in this capture.
  static SerializedThread g_Threads[kMaxThreads];
  static uint32_t g_ThreadCount;

  /// Options for the next capture.
  static CachePreset g_CachePreset = CachePreset::kJaguar;
  static char g_OutputPath[512];
  static char g_LastCaptureFile[512];

  static uint64_t g_CaptureStartTime;
  static std::chrono::steady_clock::time_point g_CaptureStartClock;

  static void RecordInvalidInstruction(uint64_t rip)
  {
    for (uint32_t i = 0; i < g_InvalidInstructionCount; ++i)
    {
      if (g_InvalidInstructions[i].m_Rip == rip)
      {
        ++g_InvalidInstructions[i].m_Count;
        return;
      }
    }

    if (g_InvalidInstructionCount < kMaxInvalidInstructions)
    {
      SerializedInvalidInstruction& entry = g_InvalidInstructions[g_InvalidInstructionCount++];
      entry.m_Rip = rip;
      entry.m_Count = 1;
      memcpy(entry.m_Bytes, (const void*)rip, sizeof entry.m_Bytes);
    }
  }

  /// Receives each residency that ends in the cache model and charges it to the node that
  /// caused the fill. The cache model calls it inside the global lock.
  class FillSink : public ResidencySink
  {
  public:
    void OnResidencyEnd(const ResidencyEnd& e) override
    {
      const uint32_t level = e.m_Level;
      SerializedFillTotals& totals = g_FillTotals[level];

      if (e.m_Flags & kResidencyEvicted)
        ++totals.m_EndedByEviction;
      else if (e.m_Flags & kResidencyInvalidated)
        ++totals.m_EndedByInvalidation;
      else if (e.m_Flags & kResidencyFlushed)
        ++totals.m_EndedByFlush;

      if (e.m_Flags & kResidencyCode)
      {
        ++totals.m_CodeFills;
        return;
      }

      const uint32_t used = PopCount64(e.m_UsedMask);
      RipStats* node = reinterpret_cast<RipStats*>(e.m_FillTag);
      NodeFillStats* fill = nullptr;
      if (node)
      {
        if (!node->m_Fill)
          node->m_Fill = static_cast<NodeFillStats*>(g_CaptureAllocator.Alloc(sizeof(NodeFillStats)));
        fill = node->m_Fill;
      }

      if (e.m_Flags & kResidencyStack)
      {
        ++totals.m_StackFills;
        totals.m_StackUsedBytes += used;
        if (fill)
          ++fill->m_StackFills[level];
        return;
      }

      const uint32_t written = PopCount64(e.m_WrittenMask);
      const bool unused_prefetch = (e.m_Flags & kResidencyPrefetch) && used == 0;

      ++totals.m_Fills;
      totals.m_UsedBytes += used;
      totals.m_WrittenBytes += written;
      ++totals.m_UsedBytesHistogram[used];
      if (unused_prefetch)
        ++totals.m_UnusedPrefetches;

      if (fill)
      {
        ++fill->m_Fills[level];
        fill->m_UsedBytes[level] += used;
        fill->m_WrittenBytes[level] += written;
        if (unused_prefetch)
          ++fill->m_UnusedPrefetches[level];

        RipFillHistogram* histogram = g_RipHistograms.Insert(node->m_Rip);
        ++histogram->m_UsedBytes[level][used];
        if (level == kFillMemory)
        {
          for (uint64_t mask = e.m_UsedMask; mask; mask &= mask - 1)
            ++histogram->m_ByteUse[CountTrailingZeros64(mask)];
        }
      }
    }
  };

  static FillSink g_FillSink;

  /// Clears the per-capture counters. Call before tracing starts.
  static void ResetCaptureCounters()
  {
    memset(&g_DecoderStats, 0, sizeof g_DecoderStats);
    memset(g_FillTotals, 0, sizeof g_FillTotals);
    memset(g_InvalidInstructions, 0, sizeof g_InvalidInstructions);
    g_InvalidInstructionCount = 0;
    memset(g_Threads, 0, sizeof g_Threads);
    g_ThreadCount = 0;
    g_Cache.Init(g_CachePreset, &g_FillSink);
    g_CaptureStartTime = uint64_t(time(nullptr));
    g_CaptureStartClock = std::chrono::steady_clock::now();
  }

  RipStats* GetRipNode(uintptr_t pc, uint32_t stack_offset)
  {
    RipStats* stats = g_Stats.Insert(RipKey(pc, stack_offset));
    stats->m_Rip = pc;
    return stats;
  }

  uint32_t InsertStack(const uintptr_t frames[], uint32_t frame_count)
  {
    StackKey key(frames, frame_count);

    if (StackValue* existing = g_Stacks.Find(key))
    {
      return existing->m_Offset;
    }

    // Create a new stack entry.
    uint32_t offset = g_StackData.m_Count;
    if (offset + frame_count + 1 > g_StackData.m_ReserveCount)
    {
      uint32_t new_reserve = g_StackData.m_ReserveCount ? 2 * g_StackData.m_ReserveCount : 65536;
      if (g_StackData.m_Frames)
      {
        g_StackData.m_Frames = (uintptr_t*)VirtualMemoryRealloc(g_StackData.m_Frames,
                                                                g_StackData.m_ReserveCount * sizeof(g_StackData.m_Frames[0]),
                                                                new_reserve * sizeof(g_StackData.m_Frames[0]));
      }
      else
      {
        g_StackData.m_Frames = (uintptr_t*)VirtualMemoryAlloc(new_reserve * sizeof g_StackData.m_Frames[0]);
      }

      g_StackData.m_ReserveCount = new_reserve;
    }

    memcpy(g_StackData.m_Frames + offset, frames, frame_count * sizeof frames[0]);
    g_StackData.m_Frames[offset + frame_count] = 0;
    g_StackData.m_Count += frame_count + 1;

    StackValue* val = g_Stacks.Insert(key);
    val->m_Offset = offset;
    val->m_Count = frame_count;

    return offset;
  }
}

/// Returns the FS or GS base of the calling thread. Platform specific.
static uint64_t ReadSegmentBase(CacheSim::SegmentBase segment);

/// Returns the stack range [low, high) of the calling thread, or zeros. Platform specific.
static void GetCurrentThreadStackRange(uint64_t* low, uint64_t* high);

static int FindLogicalCoreIndex(uint64_t thread_id);

static void InvalidateStack()
{
  using namespace CacheSim;
  s_ThreadState.m_StackIndex = ~0u;
}

/// Brings the thread state up to date for a new capture generation. Runs on the traced thread.
static void InitThreadState(int32_t generation, uint64_t thread_id)
{
  using namespace CacheSim;
  ThreadState& ts = s_ThreadState;

  ud_init(&ts.m_Disassembler);
  ud_set_mode(&ts.m_Disassembler, 64);

  ts.m_LogicalCoreIndex = FindLogicalCoreIndex(thread_id);
  ts.m_Generation = generation;
  ts.m_ThreadSlot = ~0u;
  GetCurrentThreadStackRange(&ts.m_StackLow, &ts.m_StackHigh);
  InvalidateStack();

  if (ts.m_LogicalCoreIndex >= 0)
  {
    AutoSpinLock lock;
    if (g_ThreadCount < kMaxThreads)
    {
      SerializedThread& t = g_Threads[g_ThreadCount];
      t.m_ThreadId = thread_id;
      t.m_Core = ts.m_LogicalCoreIndex;
      t.m_StackLow = ts.m_StackLow;
      t.m_StackHigh = ts.m_StackHigh;
      t.m_Instructions = 0;
      ts.m_ThreadSlot = g_ThreadCount++;
    }
  }
}

/// Simulates one instruction. `gpr` holds the 16 general purpose registers in hardware order
/// (RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8 ... R15) before the instruction executes.
static void ProcessInstruction(int core_index, ud_t* ud, uint64_t rip, const uint64_t* gpr)
{
  using namespace CacheSim;

  RegisterView regs;
  regs.m_Gpr = gpr;
  regs.m_Rip = rip;
  regs.m_SegmentBase = &ReadSegmentBase;

  // An x86 instruction has at most 15 bytes.
  DecodedInstruction insn;
  DecodeInstruction(reinterpret_cast<const uint8_t*>(rip), 16, ud, regs, &insn);

  // The call or return itself belongs to the current stack. The next instruction gets a new stack.
  const uint32_t existing_stack_index = s_ThreadState.m_StackIndex;
  if (insn.m_Flags & (kDecodeCall | kDecodeReturn))
  {
    InvalidateStack();
  }

  if (insn.m_Flags & kDecodePause)
  {
    // This helps to avoid deadlocks.
    static volatile int32_t do_ms_step = 0;
    int32_t val = AtomicIncrement(&do_ms_step);
    SleepMilliseconds((val & 0x1fff) == 0 ? 1 : 0);
  }

  const uint64_t stack_low = s_ThreadState.m_StackLow;
  const uint64_t stack_high = s_ThreadState.m_StackHigh;
  const uint32_t thread_slot = s_ThreadState.m_ThreadSlot;

#if 0
  // This is a good thing to have while developing, but not in production.
  // It's not safe to call printf() here, because the thread we're tracing might be inside printf() too.
  // Hello reentrancy.
  static volatile int64_t insns = 0;
  int64_t count = AtomicInc64(&insns);
  if (0 == (count % 1'000'000))
  {
    printf("%lld million instructions traced\n", count / 1'000'000);
  }
#endif

  // Commit stats for this instruction in a critical section.
  AutoSpinLock lock;

  if (!g_TraceEnabled)
    return;

  ++g_DecoderStats.m_Instructions;
  if (thread_slot < g_ThreadCount)
    ++g_Threads[thread_slot].m_Instructions;
  if (insn.m_Flags & kDecodeInvalid)
  {
    ++g_DecoderStats.m_InvalidInstructions;
    RecordInvalidInstruction(rip);
  }
  if (insn.m_Flags & kDecodeUnknownSize)
    ++g_DecoderStats.m_UnknownSizeOperands;
  if (insn.m_Flags & kDecodeBadAddress)
    ++g_DecoderStats.m_BadAddresses;
  if (insn.m_Flags & kDecodeTooManyAccesses)
    ++g_DecoderStats.m_TooManyAccesses;

  // Find stats line for the instruction pointer
  RipStats* stats = GetRipNode(rip, existing_stack_index);

  stats->m_Stats[CacheSim::kInstructionsExecuted] += 1;

  AccessContext ctx;
  ctx.m_FillTag = reinterpret_cast<uint64_t>(stats);

  // Generate I-cache traffic.
  {
    CacheSim::AccessResult r = g_Cache.Access(core_index, rip, insn.m_Length ? insn.m_Length : 1, CacheSim::kCodeRead, ctx);
    stats->m_Stats[r] += 1;
  }

  // Data traffic in hardware order: prefetches and reads before writes.
  for (int pass = 0; pass < 3; ++pass)
  {
    const MemAccessKind kind = pass == 0 ? kMemPrefetch : (pass == 1 ? kMemRead : kMemWrite);

    for (uint32_t i = 0; i < insn.m_AccessCount; ++i)
    {
      const MemAccess& access = insn.m_Accesses[i];
      if (access.m_Kind != kind)
        continue;

      const bool is_stack = access.m_Address >= stack_low && access.m_Address < stack_high;
      ctx.m_Flags = is_stack ? kResidencyStack : 0;

      if (kind == kMemPrefetch)
      {
        ++g_DecoderStats.m_Prefetches;

        // Prefetches load the line at once. Record how many were for lines already in the cache.
        switch (g_Cache.Prefetch(core_index, access.m_Address, ctx))
        {
        case kHitL1:
          stats->m_Stats[CacheSim::kPrefetchHitD1] += 1;
          break;
        case kHitL2:
        case kHitL3:
          stats->m_Stats[CacheSim::kPrefetchHitL2] += 1;
          break;
        default:
          break;
        }
        continue;
      }

      if (kind == kMemRead)
      {
        ++g_DecoderStats.m_Reads;
        if (is_stack)
          ++g_DecoderStats.m_StackReads;
      }
      else
      {
        ++g_DecoderStats.m_Writes;
        if (is_stack)
          ++g_DecoderStats.m_StackWrites;
      }

      HitLevel level;
      CacheSim::AccessResult r = g_Cache.Access(core_index, access.m_Address, access.m_Size,
                                                kind == kMemRead ? CacheSim::kRead : CacheSim::kWrite, ctx, &level);
      stats->m_Stats[r] += 1;
      if (level == kHitL3)
      {
        ++stats->m_L3Hits;
        ++g_DecoderStats.m_L3Hits;
      }
    }
  }
}

static int FindLogicalCoreIndex(uint64_t thread_id)
{
  using namespace CacheSim;

  int count = s_CoreMappingCount;

  for (int i = 0; i < count; ++i)
  {
    if (s_CoreMappings[i].m_ThreadId == thread_id)
    {
      return s_CoreMappings[i].m_LogicalCore;
    }
  }

  return -1;
}

#if defined(_MSC_VER)
__declspec(dllexport)
#endif
void CacheSimSetThreadCoreMapping(uint64_t thread_id, int logical_core_id)
{
  using namespace CacheSim;

  AutoSpinLock lock;

  int count = s_CoreMappingCount;

  for (int i = 0; i < count; ++i)
  {
    if (s_CoreMappings[i].m_ThreadId == thread_id)
    {
      if (logical_core_id == -1)
      {
        // Remove the mapping
        s_CoreMappings[i] = s_CoreMappings[count - 1];
        --s_CoreMappingCount;
      }
      else
      {
        s_CoreMappings[i].m_LogicalCore = logical_core_id;
      }
      return;
    }
  }

  if (count == ARRAY_SIZE(s_CoreMappings))
  {
    DebugBreak(); // Increase array size
    return;
  }

  s_CoreMappings[count].m_ThreadId = thread_id;
  s_CoreMappings[count].m_LogicalCore = logical_core_id;

  ++s_CoreMappingCount;
}

#if defined(_MSC_VER)
__declspec(dllexport)
#endif
bool CacheSimSetCacheModel(const char* name)
{
  using namespace CacheSim;
  CachePreset preset;
  if (!FindCachePreset(name, &preset))
    return false;
  g_CachePreset = preset;
  return true;
}

#if defined(_MSC_VER)
__declspec(dllexport)
#endif
void CacheSimSetOutputFile(const char* path)
{
  using namespace CacheSim;
  snprintf(g_OutputPath, sizeof g_OutputPath, "%s", path ? path : "");
}

#if defined(_MSC_VER)
__declspec(dllexport)
#endif
const char* CacheSimGetLastCaptureFile(void)
{
  return CacheSim::g_LastCaptureFile;
}

/// Reads CACHESIM_MODEL and CACHESIM_OUTPUT. Called from CacheSimInit.
static void ReadEnvironmentOptions()
{
  if (const char* model = getenv("CACHESIM_MODEL"))
  {
    if (!CacheSimSetCacheModel(model))
      fprintf(stderr, "CacheSim: unknown CACHESIM_MODEL '%s' (use jaguar or zen2)\n", model);
  }
  if (const char* output = getenv("CACHESIM_OUTPUT"))
  {
    CacheSimSetOutputFile(output);
  }
}


struct ModuleInfo
{
  char m_Filename[512];
  void* m_StartAddrInMemory;
  void* m_SegmentOffset;
  size_t m_Length;
};

struct ModuleList
{
  ModuleInfo m_Infos[1024];
  int m_Count = 0;
  int m_ModuleCallbacks = 0;
};

static ModuleList g_ModuleList;

static void DisableTrapFlag();
static void GetFilenameForSave(char* filename, size_t bufferSize);
static void GetModuleList(ModuleList* moduleList);

/// Creates the folders of `path` that do not exist. The last part of the path is the file.
static void CreateParentDirectories(const char* path)
{
  char buffer[512];
  snprintf(buffer, sizeof buffer, "%s", path);
  for (char* p = buffer + 1; *p; ++p)
  {
    if ((*p != '/' && *p != '\\') || p[-1] == ':' || p[-1] == '/' || p[-1] == '\\')
      continue;
    const char separator = *p;
    *p = 0;
#if defined(_MSC_VER)
    CreateDirectoryA(buffer, nullptr);
#else
    mkdir(buffer, 0755);
#endif
    *p = separator;
  }
}

/// The capture path: CacheSimSetOutputFile or CACHESIM_OUTPUT when set, else the platform default.
static void GetCaptureFilename(char* filename, size_t size)
{
  using namespace CacheSim;
  char default_name[512];
  GetFilenameForSave(default_name, sizeof default_name);

  const size_t len = strlen(g_OutputPath);
  if (len == 0)
  {
    snprintf(filename, size, "%s", default_name);
    return;
  }

  const char last = g_OutputPath[len - 1];
  if (last == '/' || last == '\\')
  {
    // GetFilenameForSave gives a bare file name: put it in the directory.
    snprintf(filename, size, "%s%s", g_OutputPath, default_name);
    return;
  }

  snprintf(filename, size, "%s", g_OutputPath);
}

namespace
{
  template<typename T> void WriteHelper(FILE* f, const T& val)
  {
    fwrite(&val, 1, sizeof val, f);
  }

  int64_t FileTell(FILE* f)
  {
#if defined(_MSC_VER)
    return _ftelli64(f);
#else
    return ftello(f);
#endif
  }

  void FileSeek(FILE* f, int64_t offset)
  {
#if defined(_MSC_VER)
    _fseeki64(f, offset, SEEK_SET);
#else
    fseeko(f, offset, SEEK_SET);
#endif
  }

  void PrintCaptureSummary(const char* filename)
  {
    using namespace CacheSim;
    const DecoderStats& s = g_DecoderStats;
    const double invalid_percent = s.m_Instructions ? 100.0 * double(s.m_InvalidInstructions) / double(s.m_Instructions) : 0.0;
    const SerializedFillTotals& mem = g_FillTotals[kFillMemory];
    const double mem_util = mem.m_Fills ? 100.0 * double(mem.m_UsedBytes) / double(mem.m_Fills * kLineSize) : 0.0;

    char msg[1024];
    snprintf(msg, sizeof msg,
      "CacheSim: wrote %s (model %s)\n"
      "CacheSim: %llu instructions, %llu reads, %llu writes, %llu prefetches\n"
      "CacheSim: memory fills %llu, used %.1f%% of fetched bytes\n"
      "CacheSim: decoder: %llu unknown instructions (%.4f%%), %llu operands without size, %llu bad addresses\n",
      filename, GetCachePresetName(g_CachePreset),
      (unsigned long long)s.m_Instructions, (unsigned long long)s.m_Reads, (unsigned long long)s.m_Writes, (unsigned long long)s.m_Prefetches,
      (unsigned long long)mem.m_Fills, mem_util,
      (unsigned long long)s.m_InvalidInstructions, invalid_percent,
      (unsigned long long)s.m_UnknownSizeOperands, (unsigned long long)s.m_BadAddresses);

    fputs(msg, stderr);
#if defined(_MSC_VER)
    OutputDebugStringA(msg);
#endif
  }
}

#ifdef _MSC_VER
__declspec(dllexport)
#endif
void CacheSimEndCapture(bool save)
{
  using namespace CacheSim;
  g_TraceEnabled = 0;

  DisableTrapFlag();

  const uint64_t duration_us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
    std::chrono::steady_clock::now() - g_CaptureStartClock).count());

  // It's tempting to remove the signal handler here
  //
  //    RemoveVectoredExceptionHandler(g_Handler);
  //    g_Handler = nullptr;
  //
  // ..but that's a mistake. There could be a syscall instruction paused in the kernel that
  // will come back and signal a single step trap at some arbitrary point in the future, so
  // we need our handler to stay in effect.


  AutoSpinLock lock;

  // End the residencies of all lines that are still cached, so that their bytes count.
  g_Cache.FlushAll();

  char filename[512];
  GetCaptureFilename(filename, ARRAY_SIZE(filename));
  g_LastCaptureFile[0] = 0;

  if (save)
    CreateParentDirectories(filename);
  FILE* f = save ? fopen(filename, "wb") : nullptr;
  if (f)
  {
    auto align = [&f]()
    {
      if (int needed = int((8 - (FileTell(f) & 7)) & 7))
      {
        static const uint8_t padding[8] = { 0 };
        fwrite(padding, 1, needed, f);
      }
    };

#define welem(value) WriteHelper(f, value)

#define wdata(data, size) fwrite(data, 1, size, f);

    struct PatchWord
    {
      int64_t m_Offset;
      FILE* m_File;

      explicit PatchWord(FILE* f) : m_Offset(FileTell(f)), m_File(f)
      {
        static const uint8_t placeholder[] = { 0xcc, 0xdd, 0xee, 0xff };
        fwrite(placeholder, 1, sizeof placeholder, f);
      }

      void Update(uint32_t value)
      {
        int64_t pos = FileTell(m_File);
        FileSeek(m_File, m_Offset);
        if (FileTell(m_File) != m_Offset)
        {
          DebugBreak();
        }
        fwrite(&value, 1, sizeof value, m_File);
        FileSeek(m_File, pos);
      }
    };

    welem(kFileMagic);
    welem(kCurrentVersion);

    PatchWord module_offset{ f };
    PatchWord module_count{ f };

    PatchWord module_str_offset{ f };

    PatchWord frame_offset{ f };
    PatchWord frame_count{ f };

    PatchWord stats_offset{ f };
    PatchWord stats_count{ f };

    welem(0u); // symbol_offset
    welem(0u); // symbol_count
    welem(0u); // symbol_text_offset

    // Version 3 extension header: directly after the version 2 header.
    const int64_t extension_offset = FileTell(f);
    SerializedExtensionHeader extension = {};
    welem(extension);

    GetModuleList(&g_ModuleList);

    if (g_ModuleList.m_Count > 0)
    {
      align();

      module_offset.Update(uint32_t(FileTell(f)));
      module_count.Update(static_cast<uint32_t>(g_ModuleList.m_Count));
      uint32_t str_section_size = 0;

      for (size_t i = 0; i < g_ModuleList.m_Count; ++i)
      {
        ModuleInfo& info = g_ModuleList.m_Infos[i];
        size_t len = strlen(info.m_Filename) + 1;
        welem(reinterpret_cast<uintptr_t>(info.m_StartAddrInMemory));
        welem(reinterpret_cast<uintptr_t>(info.m_SegmentOffset));
        welem(static_cast<uint32_t>(info.m_Length));
        welem(static_cast<uint32_t>(str_section_size));
        str_section_size += (uint32_t)len;
      }

      module_str_offset.Update(uint32_t(FileTell(f)));
      for (size_t i = 0; i < g_ModuleList.m_Count; ++i)
      {
        wdata(g_ModuleList.m_Infos[i].m_Filename, strlen(g_ModuleList.m_Infos[i].m_Filename) + 1);
      }
    }
    align();

    // Write raw values for stack frames
    frame_offset.Update(uint32_t(FileTell(f)));
    frame_count.Update(g_StackData.m_Count);
    wdata(g_StackData.m_Frames, g_StackData.m_Count * sizeof g_StackData.m_Frames[0]);

    align();
    // Write stats
    stats_offset.Update(uint32_t(FileTell(f)));
    stats_count.Update((uint32_t)g_Stats.GetCount());

    uint32_t fill_node_count = 0;
    for (const RipKey& key : g_Stats.Keys())
    {
      const RipStats& value = *g_Stats.Find(key);
      welem(key.m_Rip);
      welem(key.m_StackOffset);
      wdata(value.m_Stats, sizeof value.m_Stats);
      welem(static_cast<uint32_t>(0));
      if (value.m_Fill || value.m_L3Hits)
        ++fill_node_count;
    }

    // ---- Version 3 sections ----
    SerializedSection sections[8];
    uint32_t section_count = 0;

    auto begin_section = [&](uint32_t type, uint32_t element_size, uint64_t count)
    {
      align();
      SerializedSection& s = sections[section_count++];
      s.m_Type = type;
      s.m_ElementSize = element_size;
      s.m_Offset = uint64_t(FileTell(f));
      s.m_Count = count;
    };

    {
      SerializedCaptureInfo info;
      memset(&info, 0, sizeof info);
      const CacheGeometry geometry = GetCacheGeometry(g_CachePreset);
      info.m_CachePreset = uint32_t(g_CachePreset);
      info.m_LineSize = kLineSize;
      info.m_L1DSize = geometry.m_L1D.m_SizeBytes;
      info.m_L1DWays = geometry.m_L1D.m_Ways;
      info.m_L1ISize = geometry.m_L1I.m_SizeBytes;
      info.m_L1IWays = geometry.m_L1I.m_Ways;
      info.m_L2Size = geometry.m_L2.m_SizeBytes;
      info.m_L2Ways = geometry.m_L2.m_Ways;
      info.m_L2CoresPerCache = geometry.m_L2.m_CoresPerCache;
      info.m_L3Size = geometry.m_L3.m_SizeBytes;
      info.m_L3Ways = geometry.m_L3.m_Ways;
      info.m_L3CoresPerCache = geometry.m_L3.m_CoresPerCache;
      info.m_StartTime = g_CaptureStartTime;
      info.m_DurationMicroseconds = duration_us;
      info.m_Instructions = g_DecoderStats.m_Instructions;
      info.m_InvalidInstructions = g_DecoderStats.m_InvalidInstructions;
      info.m_UnknownSizeOperands = g_DecoderStats.m_UnknownSizeOperands;
      info.m_BadAddresses = g_DecoderStats.m_BadAddresses;
      info.m_TooManyAccesses = g_DecoderStats.m_TooManyAccesses;
      info.m_Reads = g_DecoderStats.m_Reads;
      info.m_Writes = g_DecoderStats.m_Writes;
      info.m_Prefetches = g_DecoderStats.m_Prefetches;
      info.m_StackReads = g_DecoderStats.m_StackReads;
      info.m_StackWrites = g_DecoderStats.m_StackWrites;
      info.m_L3Hits = g_DecoderStats.m_L3Hits;
      memcpy(info.m_Levels, g_FillTotals, sizeof info.m_Levels);

      begin_section(kSectionCaptureInfo, sizeof info, 1);
      welem(info);
    }

    {
      begin_section(kSectionNodeFills, sizeof(SerializedNodeFill), fill_node_count);
      uint32_t node_index = 0;
      for (const RipKey& key : g_Stats.Keys())
      {
        const RipStats& value = *g_Stats.Find(key);
        if (value.m_Fill || value.m_L3Hits)
        {
          SerializedNodeFill node;
          memset(&node, 0, sizeof node);
          node.m_NodeIndex = node_index;
          node.m_L3Hits = value.m_L3Hits;
          if (const NodeFillStats* fill = value.m_Fill)
          {
            for (uint32_t level = 0; level < kFillLevels; ++level)
            {
              node.m_Fills[level] = fill->m_Fills[level];
              node.m_UsedBytes[level] = fill->m_UsedBytes[level];
              node.m_WrittenBytes[level] = fill->m_WrittenBytes[level];
              node.m_UnusedPrefetches[level] = fill->m_UnusedPrefetches[level];
              node.m_StackFills[level] = fill->m_StackFills[level];
            }
          }
          welem(node);
        }
        ++node_index;
      }
    }

    {
      begin_section(kSectionRipFillHistograms, sizeof(SerializedRipFillHistogram), g_RipHistograms.GetCount());
      for (const uint64_t& rip : g_RipHistograms.Keys())
      {
        SerializedRipFillHistogram h;
        memset(&h, 0, sizeof h);
        h.m_Rip = rip;
        const RipFillHistogram* source = g_RipHistograms.Find(rip);
        memcpy(h.m_UsedBytes, source->m_UsedBytes, sizeof h.m_UsedBytes);
        memcpy(h.m_ByteUse, source->m_ByteUse, sizeof h.m_ByteUse);
        welem(h);
      }
    }

    begin_section(kSectionInvalidInstructions, sizeof(SerializedInvalidInstruction), g_InvalidInstructionCount);
    wdata(g_InvalidInstructions, g_InvalidInstructionCount * sizeof(SerializedInvalidInstruction));

    begin_section(kSectionThreads, sizeof(SerializedThread), g_ThreadCount);
    wdata(g_Threads, g_ThreadCount * sizeof(SerializedThread));

    align();
    extension.m_Magic = kExtensionMagic;
    extension.m_SectionCount = section_count;
    extension.m_SectionTableOffset = uint64_t(FileTell(f));
    wdata(sections, section_count * sizeof(SerializedSection));

    FileSeek(f, extension_offset);
    welem(extension);

    fclose(f);
    snprintf(g_LastCaptureFile, sizeof g_LastCaptureFile, "%s", filename);
    PrintCaptureSummary(filename);
  }
  else if (save)
  {
    fprintf(stderr, "CacheSim: cannot write %s\n", filename);
  }

  g_Stats.FreeAll();
  g_Stacks.FreeAll();
  g_RipHistograms.FreeAll();
  g_CaptureAllocator.FreeAll();

  VirtualMemoryFree(g_StackData.m_Frames, g_StackData.m_ReserveCount);
  memset(&g_StackData, 0, sizeof g_StackData);
  memset(&g_ModuleList, 0, sizeof g_ModuleList);
}

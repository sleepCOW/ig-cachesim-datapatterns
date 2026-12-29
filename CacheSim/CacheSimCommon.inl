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
#include "CallTracker.h"
#include "AccessDecoder.h"
#include "ByteMask.h"
#include "CacheModel.h"

#include <chrono>
#include <stdlib.h>
#include <time.h>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>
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

  struct ThreadTracker;

  struct ThreadState
  {
    int32_t     m_Generation;
    ud_t        m_Disassembler;
    ThreadTracker* m_Tracker;                 ///< Call tracking of this thread in this capture. Null when the thread is not traced.
    bool        m_TrackerStarted;             ///< True after the first stack unwind of this capture.
    int         m_LogicalCoreIndex;           ///< Index of logical core, -1
    uint32_t    m_ThreadSlot;                 ///< Index into g_Threads.
    uint64_t    m_StackLow;                   ///< Stack range of the thread: [low, high). Zero when not known.
    uint64_t    m_StackHigh;
    bool        m_Exiting;                    ///< The thread exits. The trap handler stops the tracing of this thread.
  };

#if defined(_MSC_VER)
  static thread_local ThreadState s_ThreadState;
#else
  // This is required to guarantee that we don't perform a dynamic memory allocation on first access resulting in a potential deadlock
  static thread_local ThreadState s_ThreadState __attribute__((tls_model("initial-exec")));
#endif

  static volatile int32_t g_Generation = 1;
  static volatile int32_t g_TraceEnabled = 0;

  static volatile int32_t g_Lock;
  static CacheSim::CacheModel g_Cache;

  static int s_CoreMappingCount = 0;
  static struct { uint64_t m_ThreadId; int m_LogicalCore; } s_CoreMappings[128];

  /// Exchange with a full memory barrier.
  inline int32_t AtomicExchange(volatile int32_t* addr, int32_t value)
  {
#if defined(_MSC_VER)
    return _InterlockedExchange(reinterpret_cast<volatile long*>(addr), value);
#else
    return __atomic_exchange_n(addr, value, __ATOMIC_SEQ_CST);
#endif
  }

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

  struct RipKey
  {
    RipKey() : m_Rip(0), m_StackOffset(0) {}
    RipKey(uintptr_t rip, uint32_t path) : m_Rip(rip), m_StackOffset(path) {}
    uintptr_t m_Rip;
    uint32_t  m_StackOffset;    ///< Call path ID during the capture.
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
    uint32_t  m_Invalidated[kFillLevels];     ///< Data fills that a write of another core ended.
  };

  struct RipStats
  {
    RipStats() { memset(this, 0, sizeof *this); }

    uint32_t        m_Stats[CacheSim::kAccessResultCount];
    uint32_t        m_L3Hits;
    uintptr_t       m_Rip;
    NodeFillStats*  m_Fill;
  };

  uint32_t HashTypeOverload(const CacheSim::RipKey& key)
  {
    return uint32_t(key.m_Rip ^ (key.m_Rip >> 32) * 33 + 61 * key.m_StackOffset);
  }

  /// Maps RIP + call path ID to stats. The writer turns the path IDs into version 2 stack offsets.
  static GenericHashTable<RipKey, RipStats> g_Stats;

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
  static CachePreset g_CachePreset = kDefaultCachePreset;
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

  // ---- Memory view: touched pages and tracked allocations ---------------------------------------

  struct PageStats
  {
    PageStats() { memset(this, 0, sizeof *this); }

    uint32_t m_Reads[64];
    uint32_t m_Writes[64];
    uint64_t m_UsedMask[64];
    uint32_t m_MemoryFills[64];
  };

  /// CACHESIM_HEATMAP=0 turns the page counters off. They cost memory: about 1.3 KB per touched page.
  static bool g_HeatmapEnabled = true;
  /// Page number (address / 4096) to counters. Use it inside the global lock.
  static GenericHashTable<uint64_t, PageStats> g_Pages;

  enum { kPageCacheSize = 64 };
  static uint64_t   g_PageCacheKeys[kPageCacheSize];
  static PageStats* g_PageCacheValues[kPageCacheSize];

  static PageStats* GetPage(uint64_t page)
  {
    const uint32_t slot = uint32_t(page) & (kPageCacheSize - 1);
    if (g_PageCacheValues[slot] && g_PageCacheKeys[slot] == page)
      return g_PageCacheValues[slot];
    PageStats* stats = g_Pages.Insert(page);
    g_PageCacheKeys[slot] = page;
    g_PageCacheValues[slot] = stats;
    return stats;
  }

  static void RecordPageAccess(uint64_t addr, uint32_t size, bool write)
  {
    ForEachLine(addr, size, [&](uint64_t line, uint64_t mask)
    {
      PageStats* page = GetPage(line >> 12);
      const uint32_t index = uint32_t(line >> kLineShift) & 63;
      if (write)
        ++page->m_Writes[index];
      else
        ++page->m_Reads[index];
      page->m_UsedMask[index] |= mask;
    });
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

      if (level == kFillMemory && g_HeatmapEnabled)
        ++GetPage(e.m_LineAddress >> 12)->m_MemoryFills[uint32_t(e.m_LineAddress >> kLineShift) & 63];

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
        if (e.m_Flags & kResidencyInvalidated)
          ++fill->m_Invalidated[level];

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

  /// Allocator for the line sets of one thread: power-of-two size classes from 64 bytes to
  /// 64 KB with free lists, carved from 1 MB chunks. Larger blocks come from the OS directly.
  /// One thread uses it, so it needs no lock.
  struct SlabAllocator
  {
    enum { kMinShift = 6, kMaxShift = 16, kClasses = kMaxShift - kMinShift + 1, kChunkSize = 1 << 20 };

    struct Chunk
    {
      Chunk* m_Next;
    };

    void*    m_Free[kClasses];
    Chunk*   m_Chunks;
    uint8_t* m_Current;
    size_t   m_Used;

    static int ClassOf(size_t size)
    {
      int shift = kMinShift;
      while ((size_t(1) << shift) < size)
        ++shift;
      return shift - kMinShift;
    }

    void* Alloc(size_t size)
    {
      if (size > (size_t(1) << kMaxShift))
        return VirtualMemoryAlloc(size);   // The OS returns zeroed pages.

      const int c = ClassOf(size);
      const size_t block = size_t(1) << (c + kMinShift);
      if (void* p = m_Free[c])
      {
        m_Free[c] = *static_cast<void**>(p);
        memset(p, 0, block);
        return p;
      }
      if (!m_Current || m_Used + block > kChunkSize)
      {
        Chunk* chunk = static_cast<Chunk*>(VirtualMemoryAlloc(kChunkSize));
        chunk->m_Next = m_Chunks;
        m_Chunks = chunk;
        m_Current = reinterpret_cast<uint8_t*>(chunk);
        m_Used = 64;   // Keeps the chunk header and the 64-byte alignment of the blocks.
      }
      void* p = m_Current + m_Used;
      m_Used += block;
      return p;
    }

    void Free(void* p, size_t size)
    {
      if (size > (size_t(1) << kMaxShift))
      {
        VirtualMemoryFree(p, size);
        return;
      }
      const int c = ClassOf(size);
      *static_cast<void**>(p) = m_Free[c];
      m_Free[c] = p;
    }

    void Release()
    {
      while (m_Chunks)
      {
        Chunk* next = m_Chunks->m_Next;
        VirtualMemoryFree(m_Chunks, kChunkSize);
        m_Chunks = next;
      }
      memset(this, 0, sizeof *this);
    }
  };

  struct ThreadTracker
  {
    CallTracker      m_Calls;
    SlabAllocator    m_Slab;
    volatile int32_t m_Busy;      ///< 1 while the trap handler of the thread uses the tracker.
  };

  static void* SlabAlloc(void* context, size_t size) { return static_cast<SlabAllocator*>(context)->Alloc(size); }
  static void SlabFree(void* context, void* p, size_t size) { static_cast<SlabAllocator*>(context)->Free(p, size); }
  static void* OsAlloc(void*, size_t size) { return VirtualMemoryAlloc(size); }
  static void OsFree(void*, void* p, size_t size) { VirtualMemoryFree(p, size); }

  /// Trackers of the threads of this capture, by thread slot. EndCapture collects their data.
  /// The structs stay allocated after the capture: a late trap can still read m_Busy.
  static ThreadTracker* g_ThreadTrackers[kMaxThreads];

  /// Call paths of all threads. Use it inside the global lock.
  static CallPathTable g_CallPaths;
  static bool g_CallPathsReady;

  struct AllocRecord
  {
    uint64_t m_Size;
    uint32_t m_Tag;
    uint32_t m_Flags;
  };

  /// Protects the allocation data. The trap handler never takes it, so the lock order is g_Lock, then g_AllocLock.
  static volatile int32_t g_AllocLock;

  class AllocLockScope
  {
  public:
    AllocLockScope()
    {
      while (AtomicCompareExchange(&g_AllocLock, 1, 0) == 1)
        IG_ThreadYield();
    }

    ~AllocLockScope()
    {
      g_AllocLock = 0;
    }
  };

  /// Live tracked allocations: address to record.
  static GenericHashTable<uint64_t, AllocRecord> g_Allocations;
  /// Allocations that the program freed during the capture.
  static SerializedAllocation* g_FreedAllocations;
  static uint32_t g_FreedCount;
  static uint32_t g_FreedCapacity;

  enum { kMaxTags = 4096, kTagTextSize = 64 };
  static const char* g_TagPointers[kMaxTags];
  static char        g_TagTexts[kMaxTags][kTagTextSize];
  static uint32_t    g_TagCount = 1;   // Tag 0: no tag.

  /// Tag ID of a tag string. Call inside the allocation lock.
  static uint32_t FindTag(const char* tag)
  {
    if (!tag || !tag[0])
      return 0;
    // The pointer search is fast for string literals. It must also compare the text, because a
    // caller can write different texts into one reused buffer.
    for (uint32_t i = 1; i < g_TagCount; ++i)
    {
      if (g_TagPointers[i] == tag && 0 == strncmp(g_TagTexts[i], tag, kTagTextSize - 1))
        return i;
    }
    for (uint32_t i = 1; i < g_TagCount; ++i)
    {
      if (0 == strncmp(g_TagTexts[i], tag, kTagTextSize - 1))
        return i;
    }
    if (g_TagCount == kMaxTags)
      return 0;
    const uint32_t id = g_TagCount++;
    g_TagPointers[id] = tag;
    snprintf(g_TagTexts[id], kTagTextSize, "%s", tag);
    return id;
  }

  /// Clears the per-capture counters. Call before tracing starts.
  static void ResetCaptureCounters()
  {
    memset(&g_DecoderStats, 0, sizeof g_DecoderStats);
    memset(g_FillTotals, 0, sizeof g_FillTotals);
    memset(g_InvalidInstructions, 0, sizeof g_InvalidInstructions);
    g_InvalidInstructionCount = 0;
    memset(g_Threads, 0, sizeof g_Threads);
    g_ThreadCount = 0;
    memset(g_ThreadTrackers, 0, sizeof g_ThreadTrackers);
    if (g_CallPathsReady)
      g_CallPaths.Release();
    TrackerAllocator os_allocator;
    os_allocator.m_Alloc = &OsAlloc;
    os_allocator.m_Free = &OsFree;
    g_CallPaths.Init(os_allocator);
    g_CallPathsReady = true;
    g_Cache.Init(g_CachePreset, &g_FillSink);
    g_Pages.FreeAll();
    memset(g_PageCacheValues, 0, sizeof g_PageCacheValues);
    {
      AllocLockScope alloc_lock;
      g_FreedCount = 0;
      for (AllocRecord& record : g_Allocations.Values())
        record.m_Flags = 0;
    }
    g_CaptureStartTime = uint64_t(time(nullptr));
    g_CaptureStartClock = std::chrono::steady_clock::now();
  }

  RipStats* GetRipNode(uintptr_t pc, uint32_t path)
  {
    RipStats* stats = g_Stats.Insert(RipKey(pc, path));
    stats->m_Rip = pc;
    return stats;
  }

}

/// Returns the FS or GS base of the calling thread. Platform specific.
static uint64_t ReadSegmentBase(CacheSim::SegmentBase segment);

/// Returns the stack range [low, high) of the calling thread, or zeros. Platform specific.
static void GetCurrentThreadStackRange(uint64_t* low, uint64_t* high);

/// True when a JMP at `jump_rip` that goes to `target` leaves its function for another function:
/// a tail call. Platform specific. The trap handler calls it, so it must not take locks.
static bool IsTailCallTarget(uint64_t jump_rip, uint64_t target);

static int FindLogicalCoreIndex(uint64_t thread_id);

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
  ts.m_Tracker = nullptr;
  ts.m_TrackerStarted = false;
  GetCurrentThreadStackRange(&ts.m_StackLow, &ts.m_StackHigh);

  if (ts.m_LogicalCoreIndex >= 0 && g_TraceEnabled)
  {
    // The tracker memory comes from the OS: the CRT heap is not safe inside the trap handler.
    ThreadTracker* tracker = static_cast<ThreadTracker*>(VirtualMemoryAlloc(sizeof(ThreadTracker)));
    TrackerAllocator allocator;
    allocator.m_Alloc = &SlabAlloc;
    allocator.m_Free = &SlabFree;
    allocator.m_Context = &tracker->m_Slab;
    tracker->m_Calls.Init(allocator);

    AutoSpinLock lock;
    if (g_ThreadCount < kMaxThreads)
    {
      SerializedThread& t = g_Threads[g_ThreadCount];
      t.m_ThreadId = thread_id;
      t.m_Core = ts.m_LogicalCoreIndex;
      t.m_StackLow = ts.m_StackLow;
      t.m_StackHigh = ts.m_StackHigh;
      t.m_Instructions = 0;
      g_ThreadTrackers[g_ThreadCount] = tracker;
      ts.m_ThreadSlot = g_ThreadCount++;
      ts.m_Tracker = tracker;
    }
  }
}

/// Starts the shadow stack of the thread from a stack unwind. Runs on the traced thread at its
/// first traced instruction. See CallTracker::Begin for the meaning of the arrays.
static void StartThreadTracker(uint64_t rip, const uint64_t* return_addresses, const uint64_t* entry_rsps, int count)
{
  using namespace CacheSim;
  ThreadState& ts = s_ThreadState;
  ts.m_TrackerStarted = true;
  if (!ts.m_Tracker)
    return;
  AutoSpinLock lock;
  ts.m_Tracker->m_Calls.Begin(g_CallPaths, return_addresses, entry_rsps, count, rip);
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
  const uint64_t rsp = gpr[4];

  // Shadow call stack and per-call line sets. Only this thread changes them, so most of the
  // work runs outside the global lock. EndCapture waits until m_Busy is 0.
  ThreadTracker* tracker = s_ThreadState.m_Tracker;
  if (tracker)
  {
    AtomicExchange(&tracker->m_Busy, 1);
    if (!g_TraceEnabled)
    {
      tracker->m_Busy = 0;
      return;
    }

    CallTracker& calls = tracker->m_Calls;
    uint64_t jump_rip = 0;
    const bool tail_call = calls.TakePendingJump(&jump_rip) && IsTailCallTarget(jump_rip, rip);
    if (calls.HasPendingCall())
    {
      AutoSpinLock lock;
      calls.PushPendingCall(g_CallPaths, rip, rsp);
    }
    else if (tail_call)
    {
      AutoSpinLock lock;
      calls.PushTailCall(g_CallPaths, jump_rip, rip, rsp);
    }
    calls.BeforeInstruction(rip, rsp);
    calls.CountInstruction();
    for (uint32_t i = 0; i < insn.m_AccessCount; ++i)
    {
      const MemAccess& access = insn.m_Accesses[i];
      if (access.m_Kind == kMemPrefetch)
        continue;
      if (access.m_Address >= stack_low && access.m_Address < stack_high)
        continue;
      calls.RecordAccess(access.m_Address, access.m_Size, access.m_Kind == kMemWrite);
    }
  }
  const uint32_t path = tracker ? tracker->m_Calls.CurrentPath() : 0;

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

  // After the locked section: remember a CALL, RET or JMP for the next instruction, then release the tracker.
  struct TrackerScope
  {
    ThreadTracker* m_Tracker;
    uint32_t m_Flags;
    uint64_t m_Rip;
    uint64_t m_ReturnAddress;
    uint64_t m_Rsp;

    ~TrackerScope()
    {
      if (!m_Tracker)
        return;
      m_Tracker->m_Calls.AfterInstruction((m_Flags & kDecodeCall) != 0, (m_Flags & kDecodeReturn) != 0, m_ReturnAddress, m_Rsp);
      if (m_Flags & kDecodeJump)
        m_Tracker->m_Calls.AfterJump(m_Rip, m_Rsp);
      m_Tracker->m_Busy = 0;
    }
  } tracker_scope{ tracker, insn.m_Flags, rip, rip + insn.m_Length, rsp };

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
  RipStats* stats = GetRipNode(rip, path);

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

      if (g_HeatmapEnabled)
        RecordPageAccess(access.m_Address, access.m_Size, kind == kMemWrite);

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
  const CacheProfile* profile = FindCacheProfile(name);
  if (!profile)
    return false;
  g_CachePreset = profile->m_Preset;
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

#if defined(_MSC_VER)
__declspec(dllexport)
#endif
void CacheSimTrackAlloc(const void* ptr, uint64_t size, const char* tag)
{
  using namespace CacheSim;
  if (!ptr)
    return;
  AllocLockScope lock;
  AllocRecord* record = g_Allocations.Insert(reinterpret_cast<uint64_t>(ptr));
  record->m_Size = size;
  record->m_Tag = FindTag(tag);
  record->m_Flags = g_TraceEnabled ? kAllocationNew : 0;
}

#if defined(_MSC_VER)
__declspec(dllexport)
#endif
void CacheSimTrackFree(const void* ptr)
{
  using namespace CacheSim;
  if (!ptr)
    return;
  AllocLockScope lock;
  const uint64_t address = reinterpret_cast<uint64_t>(ptr);
  AllocRecord* record = g_Allocations.Find(address);
  if (!record)
    return;

  // Keep the allocations that the capture saw: their pages can be in the memory view.
  if (g_TraceEnabled)
  {
    if (g_FreedCount == g_FreedCapacity)
    {
      const uint32_t capacity = g_FreedCapacity ? g_FreedCapacity * 2 : 4096;
      SerializedAllocation* grown = static_cast<SerializedAllocation*>(VirtualMemoryAlloc(capacity * sizeof(SerializedAllocation)));
      if (g_FreedAllocations)
      {
        memcpy(grown, g_FreedAllocations, g_FreedCount * sizeof(SerializedAllocation));
        VirtualMemoryFree(g_FreedAllocations, g_FreedCapacity * sizeof(SerializedAllocation));
      }
      g_FreedAllocations = grown;
      g_FreedCapacity = capacity;
    }
    SerializedAllocation& freed = g_FreedAllocations[g_FreedCount++];
    freed.m_Address = address;
    freed.m_Size = record->m_Size;
    freed.m_Tag = record->m_Tag;
    freed.m_Flags = record->m_Flags | kAllocationFreed;
  }
  g_Allocations.Remove(address);
}

/// Reads CACHESIM_MODEL, CACHESIM_OUTPUT and CACHESIM_HEATMAP. Called from CacheSimInit.
static void ReadEnvironmentOptions()
{
  if (const char* heatmap = getenv("CACHESIM_HEATMAP"))
    CacheSim::g_HeatmapEnabled = 0 != strcmp(heatmap, "0");
  if (const char* model = getenv("CACHESIM_MODEL"))
  {
    if (!CacheSimSetCacheModel(model))
    {
      fprintf(stderr, "CacheSim: unknown CACHESIM_MODEL '%s'. The models are:\n", model);
      CacheSim::PrintCacheProfiles(stderr);
    }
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

/// Ends the open frames of all thread trackers, adds their statistics to the maps and frees
/// their memory. The ThreadTracker structs stay: a late trap can still read m_Busy.
static void HarvestTrackers(std::unordered_map<uint64_t, CacheSim::SerializedCallFunction>* functions,
                            std::map<std::pair<uint64_t, uint32_t>, CacheSim::SerializedCallPath>* paths,
                            CacheSim::SerializedCallInfo* info)
{
  using namespace CacheSim;
  static_assert(sizeof(SerializedCallFunction) == sizeof(FunctionCallStats), "keep the file struct and the tracker struct equal");

  for (uint32_t i = 0; i < g_ThreadCount; ++i)
  {
    ThreadTracker* tracker = g_ThreadTrackers[i];
    if (!tracker)
      continue;

    CallTracker& calls = tracker->m_Calls;
    calls.FinishAll();

    const CallTotals& totals = calls.Totals();
    info->m_Calls += totals.m_Calls;
    info->m_PartialCalls += totals.m_PartialCalls;
    info->m_Returns += totals.m_Returns;
    info->m_Mismatches += totals.m_Mismatches;
    info->m_TailCalls += totals.m_TailCalls;
    if (totals.m_MaxDepth > info->m_MaxDepth)
      info->m_MaxDepth = totals.m_MaxDepth;
    ++info->m_Threads;

    calls.ForEachFunction([&](const FunctionCallStats& s)
    {
      SerializedCallFunction& d = (*functions)[s.m_Rip];
      d.m_Rip = s.m_Rip;
      d.m_Calls += s.m_Calls;
      d.m_PartialCalls += s.m_PartialCalls;
      d.m_Instructions += s.m_Instructions;
      d.m_SelfLines += s.m_SelfLines;
      d.m_SelfUsedBytes += s.m_SelfUsedBytes;
      d.m_SelfReadBytes += s.m_SelfReadBytes;
      d.m_SelfWrittenBytes += s.m_SelfWrittenBytes;
      d.m_InclLines += s.m_InclLines;
      d.m_InclUsedBytes += s.m_InclUsedBytes;
      d.m_InclWrittenBytes += s.m_InclWrittenBytes;
      for (uint32_t b = 0; b < kCallUtilBins; ++b)
      {
        d.m_SelfUtil[b] += s.m_SelfUtil[b];
        d.m_InclUtil[b] += s.m_InclUtil[b];
      }
      for (uint32_t b = 0; b < kCallLog2Bins; ++b)
        d.m_InclLinesLog2[b] += s.m_InclLinesLog2[b];
      for (uint32_t b = 0; b < kCallByteBins; ++b)
        d.m_SelfLineBytes[b] += s.m_SelfLineBytes[b];
      if (s.m_MaxInclLines > d.m_MaxInclLines)
        d.m_MaxInclLines = s.m_MaxInclLines;
      if (s.m_MaxSelfLines > d.m_MaxSelfLines)
        d.m_MaxSelfLines = s.m_MaxSelfLines;
    });

    calls.ForEachPath([&](const PathCallStats& s)
    {
      SerializedCallPath& d = (*paths)[std::make_pair(s.m_Rip, s.m_Path)];
      d.m_Rip = s.m_Rip;
      d.m_Calls += s.m_Calls;
      d.m_PartialCalls += s.m_PartialCalls;
      d.m_SelfLines += s.m_SelfLines;
      d.m_SelfUsedBytes += s.m_SelfUsedBytes;
      d.m_InclLines += s.m_InclLines;
      d.m_InclUsedBytes += s.m_InclUsedBytes;
    });

    calls.Release();
    tracker->m_Slab.Release();
  }
  info->m_Paths = g_CallPathsReady ? g_CallPaths.Count() : 0;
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

    const CacheProfile& profile = GetCacheProfile(g_CachePreset);
    for (uint32_t i = 0; i < g_ThreadCount; ++i)
    {
      const uint32_t core = uint32_t(g_Threads[i].m_Core);
      if (core < profile.m_Cores)
        continue;
      snprintf(msg, sizeof msg, "CacheSim: warning: thread %llu is on core %u, but the model %s has %u cores. The simulation used core %u.\n",
        (unsigned long long)g_Threads[i].m_ThreadId, core, profile.m_Name, profile.m_Cores, core % profile.m_Cores);
      fputs(msg, stderr);
#if defined(_MSC_VER)
      OutputDebugStringA(msg);
#endif
    }
  }
}

#ifdef _MSC_VER
__declspec(dllexport)
#endif
void CacheSimEndCapture(bool save)
{
  using namespace CacheSim;
  // A full barrier: a trap handler that sets its m_Busy flag after this exchange sees that tracing is off.
  AtomicExchange(&g_TraceEnabled, 0);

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


  // Wait for trap handlers that still use their trackers. Wait before the lock: a handler can
  // wait for the lock while it holds its tracker.
  for (uint32_t i = 0; i < kMaxThreads; ++i)
  {
    if (ThreadTracker* tracker = g_ThreadTrackers[i])
    {
      while (tracker->m_Busy)
        IG_ThreadYield();
    }
  }

  AutoSpinLock lock;

  // End the residencies of all lines that are still cached, so that their bytes count.
  g_Cache.FlushAll();

  // Per-call data of all threads. Frames that are still open end as partial calls.
  std::unordered_map<uint64_t, SerializedCallFunction> call_functions;
  std::map<std::pair<uint64_t, uint32_t>, SerializedCallPath> call_paths;
  SerializedCallInfo call_info;
  memset(&call_info, 0, sizeof call_info);
  HarvestTrackers(&call_functions, &call_paths, &call_info);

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

    welem(CacheSim::kMagic);
    welem(CacheSim::kCurrentVersion);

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

    // Version 2 stack data: for each call path, its return addresses (innermost first) and a 0.
    std::vector<uint64_t> frames;
    std::vector<uint32_t> path_offsets(g_CallPaths.Count(), ~0u);
    auto stack_offset = [&](uint32_t path) -> uint32_t
    {
      if (path >= path_offsets.size())
        path = 0;
      uint32_t& offset = path_offsets[path];
      if (offset == ~0u)
      {
        offset = uint32_t(frames.size());
        for (uint32_t id = path; id != 0; id = g_CallPaths.Parent(id))
          frames.push_back(g_CallPaths.ReturnAddress(id));
        frames.push_back(0);
      }
      return offset;
    };
    for (const RipKey& key : g_Stats.Keys())
      stack_offset(key.m_StackOffset);
    for (const auto& entry : call_paths)
      stack_offset(entry.first.second);

    frame_offset.Update(uint32_t(FileTell(f)));
    frame_count.Update(uint32_t(frames.size()));
    wdata(frames.data(), frames.size() * sizeof frames[0]);

    align();
    // Write stats
    stats_offset.Update(uint32_t(FileTell(f)));
    stats_count.Update((uint32_t)g_Stats.GetCount());

    uint32_t fill_node_count = 0;
    for (const RipKey& key : g_Stats.Keys())
    {
      const RipStats& value = *g_Stats.Find(key);
      welem(key.m_Rip);
      welem(stack_offset(key.m_StackOffset));
      wdata(value.m_Stats, sizeof value.m_Stats);
      welem(static_cast<uint32_t>(0));
      if (value.m_Fill || value.m_L3Hits)
        ++fill_node_count;
    }

    // ---- Version 3 sections ----
    SerializedSection sections[16];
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
      SerializedCaptureFlags flags;
      memset(&flags, 0, sizeof flags);
      flags.m_Flags = kCaptureSingleCount;
      begin_section(kSectionCaptureFlags, sizeof flags, 1);
      welem(flags);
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
      auto invalidated = [](const NodeFillStats* fill) { return fill && (fill->m_Invalidated[kFillL1] || fill->m_Invalidated[kFillMemory]); };
      uint32_t invalidation_count = 0;
      for (const RipKey& key : g_Stats.Keys())
      {
        if (invalidated(g_Stats.Find(key)->m_Fill))
          ++invalidation_count;
      }
      begin_section(kSectionNodeInvalidations, sizeof(SerializedNodeInvalidation), invalidation_count);
      uint32_t node_index = 0;
      for (const RipKey& key : g_Stats.Keys())
      {
        const NodeFillStats* fill = g_Stats.Find(key)->m_Fill;
        if (invalidated(fill))
        {
          SerializedNodeInvalidation node;
          memset(&node, 0, sizeof node);
          node.m_NodeIndex = node_index;
          for (uint32_t level = 0; level < kFillLevels; ++level)
            node.m_Fills[level] = fill->m_Invalidated[level];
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

    begin_section(kSectionCallFunctions, sizeof(SerializedCallFunction), call_functions.size());
    for (const auto& entry : call_functions)
      welem(entry.second);

    begin_section(kSectionCallPaths, sizeof(SerializedCallPath), call_paths.size());
    for (const auto& entry : call_paths)
    {
      SerializedCallPath path = entry.second;
      path.m_StackIndex = stack_offset(entry.first.second);
      welem(path);
    }

    begin_section(kSectionCallInfo, sizeof(SerializedCallInfo), 1);
    welem(call_info);

    if (g_HeatmapEnabled)
    {
      begin_section(kSectionPages, sizeof(SerializedPage), g_Pages.GetCount());
      for (const uint64_t& page : g_Pages.Keys())
      {
        const PageStats* stats = g_Pages.Find(page);
        SerializedPage out;
        out.m_Address = page << 12;
        memcpy(out.m_Reads, stats->m_Reads, sizeof out.m_Reads);
        memcpy(out.m_Writes, stats->m_Writes, sizeof out.m_Writes);
        memcpy(out.m_UsedMask, stats->m_UsedMask, sizeof out.m_UsedMask);
        memcpy(out.m_MemoryFills, stats->m_MemoryFills, sizeof out.m_MemoryFills);
        welem(out);
      }

      // Only the allocations on touched pages matter to the memory view.
      auto touched = [](uint64_t address, uint64_t size) -> bool
      {
        const uint64_t first = address >> 12;
        const uint64_t last = (address + (size ? size : 1) - 1) >> 12;
        if (last - first > 16384)
          return true;
        for (uint64_t page = first; page <= last; ++page)
        {
          if (g_Pages.Find(page))
            return true;
        }
        return false;
      };

      AllocLockScope alloc_lock;
      std::vector<SerializedAllocation> allocations;
      for (const uint64_t& address : g_Allocations.Keys())
      {
        const AllocRecord* record = g_Allocations.Find(address);
        if (touched(address, record->m_Size))
          allocations.push_back({ address, record->m_Size, record->m_Tag, record->m_Flags });
      }
      for (uint32_t i = 0; i < g_FreedCount; ++i)
      {
        if (touched(g_FreedAllocations[i].m_Address, g_FreedAllocations[i].m_Size))
          allocations.push_back(g_FreedAllocations[i]);
      }
      begin_section(kSectionAllocations, sizeof(SerializedAllocation), allocations.size());
      wdata(allocations.data(), allocations.size() * sizeof(SerializedAllocation));

      std::string tags;
      tags.push_back(0);
      for (uint32_t i = 1; i < g_TagCount; ++i)
      {
        tags += g_TagTexts[i];
        tags.push_back(0);
      }
      begin_section(kSectionAllocationTags, 1, tags.size());
      wdata(tags.data(), tags.size());
    }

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
  g_RipHistograms.FreeAll();
  g_Pages.FreeAll();
  memset(g_PageCacheValues, 0, sizeof g_PageCacheValues);
  g_CaptureAllocator.FreeAll();
  if (g_CallPathsReady)
  {
    g_CallPaths.Release();
    g_CallPathsReady = false;
  }
  memset(&g_ModuleList, 0, sizeof g_ModuleList);
}

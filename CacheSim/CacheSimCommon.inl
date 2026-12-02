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

extern "C"
{
#include "udis86/udis86.h"
}

#define ARRAY_SIZE(a) (sizeof(a)/sizeof(a[0]))



namespace CacheSim
{
  enum
  {
    kMaxCalls = 128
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
  static CacheSim::JaguarCacheSim g_Cache;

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

  struct RipStats
  {
    RipStats() { memset(m_Stats, 0, sizeof m_Stats); }

    uint32_t    m_Stats[CacheSim::kAccessResultCount];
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
  };

  static DecoderStats g_DecoderStats;

  /// The first distinct instructions that the decoder does not know, with their bytes.
  struct InvalidInstruction
  {
    uint64_t m_Rip;
    uint64_t m_Count;
    uint8_t  m_Bytes[16];
  };

  enum { kMaxInvalidInstructions = 32 };
  static InvalidInstruction g_InvalidInstructions[kMaxInvalidInstructions];
  static uint32_t g_InvalidInstructionCount;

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
      InvalidInstruction& entry = g_InvalidInstructions[g_InvalidInstructionCount++];
      entry.m_Rip = rip;
      entry.m_Count = 1;
      memcpy(entry.m_Bytes, (const void*)rip, sizeof entry.m_Bytes);
    }
  }

  /// Clears the per-capture counters. Call before tracing starts.
  static void ResetCaptureCounters()
  {
    memset(&g_DecoderStats, 0, sizeof g_DecoderStats);
    memset(g_InvalidInstructions, 0, sizeof g_InvalidInstructions);
    g_InvalidInstructionCount = 0;
  }

  RipStats* GetRipNode(uintptr_t pc, uint32_t stack_offset)
  {
    return g_Stats.Insert(RipKey(pc, stack_offset));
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

static void InvalidateStack()
{
  using namespace CacheSim;
  s_ThreadState.m_StackIndex = ~0u;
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

  // Generate I-cache traffic.
  {
    CacheSim::AccessResult r = g_Cache.Access(core_index, rip, insn.m_Length ? insn.m_Length : 1, CacheSim::kCodeRead);
    stats->m_Stats[r] += 1;
  }

  // Data traffic in hardware order: prefetches and reads before writes.
  for (uint32_t i = 0; i < insn.m_AccessCount; ++i)
  {
    const MemAccess& access = insn.m_Accesses[i];
    if (access.m_Kind != kMemPrefetch)
      continue;

    ++g_DecoderStats.m_Prefetches;

    // Pretend prefetches are immediate reads and record how effective they were.
    switch (g_Cache.Access(core_index, access.m_Address, 1, CacheSim::kRead))
    {
    case CacheSim::kD1Hit:
      stats->m_Stats[CacheSim::kPrefetchHitD1] += 1;
      break;
    case CacheSim::kL2Hit:
      stats->m_Stats[CacheSim::kPrefetchHitL2] += 1;
      break;
    default:
      break;
    }
  }

  for (uint32_t i = 0; i < insn.m_AccessCount; ++i)
  {
    const MemAccess& access = insn.m_Accesses[i];
    if (access.m_Kind != kMemRead)
      continue;

    ++g_DecoderStats.m_Reads;
    CacheSim::AccessResult r = g_Cache.Access(core_index, access.m_Address, access.m_Size, CacheSim::kRead);
    stats->m_Stats[r] += 1;
  }

  for (uint32_t i = 0; i < insn.m_AccessCount; ++i)
  {
    const MemAccess& access = insn.m_Accesses[i];
    if (access.m_Kind != kMemWrite)
      continue;

    ++g_DecoderStats.m_Writes;
    CacheSim::AccessResult r = g_Cache.Access(core_index, access.m_Address, access.m_Size, CacheSim::kWrite);
    stats->m_Stats[r] += 1;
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

namespace
{
  template<typename T> void WriteHelper(FILE* f, const T& val)
  {
    fwrite(&val, 1, sizeof val, f);
  }

  void PrintCaptureSummary(const char* filename)
  {
    using namespace CacheSim;
    const DecoderStats& s = g_DecoderStats;
    const double invalid_percent = s.m_Instructions ? 100.0 * double(s.m_InvalidInstructions) / double(s.m_Instructions) : 0.0;

    char msg[1024];
    snprintf(msg, sizeof msg,
      "CacheSim: wrote %s\n"
      "CacheSim: %llu instructions, %llu reads, %llu writes, %llu prefetches\n"
      "CacheSim: decoder: %llu unknown instructions (%.4f%%), %llu operands without size, %llu bad addresses\n",
      filename,
      (unsigned long long)s.m_Instructions, (unsigned long long)s.m_Reads, (unsigned long long)s.m_Writes, (unsigned long long)s.m_Prefetches,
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

  if (!save)
    return;

  // It's tempting to remove the signal handler here
  //
  //    RemoveVectoredExceptionHandler(g_Handler);
  //    g_Handler = nullptr;
  //
  // ..but that's a mistake. There could be a syscall instruction paused in the kernel that
  // will come back and signal a single step trap at some arbitrary point in the future, so
  // we need our handler to stay in effect.


  AutoSpinLock lock;

  char filename[512];
  GetFilenameForSave(filename, ARRAY_SIZE(filename));

  if (FILE* f = fopen(filename, "wb"))
  {
    auto align = [&f]()
    {
      if (int needed = (8 - (ftell(f) & 7)) & 7)
      {
        static const uint8_t padding[8] = { 0 };
        fwrite(padding, 1, needed, f);
      }
    };

#define welem(value) WriteHelper(f, value)

#define wdata(data, size) fwrite(data, 1, size, f);

    struct PatchWord
    {
      long m_Offset;
      FILE* m_File;

      explicit PatchWord(FILE* f) : m_File(f), m_Offset(ftell(f))
      {
        static const uint8_t placeholder[] = { 0xcc, 0xdd, 0xee, 0xff };
        fwrite(placeholder, 1, sizeof placeholder, f);
      }

      void Update(uint32_t value)
      {
        long pos = ftell(m_File);
        fseek(m_File, m_Offset, SEEK_SET);
        if (ftell(m_File) != m_Offset)
        {
          DebugBreak();
        }
        fwrite(&value, 1, sizeof value, m_File);
        fseek(m_File, pos, SEEK_SET);
      }
    };

    welem(0xcace51afu);
    welem(0x00000002u);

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

    GetModuleList(&g_ModuleList);

    if (g_ModuleList.m_Count > 0)
    {
      align();

      module_offset.Update(ftell(f));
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

      module_str_offset.Update(ftell(f));
      for (size_t i = 0; i < g_ModuleList.m_Count; ++i)
      {
        wdata(g_ModuleList.m_Infos[i].m_Filename, strlen(g_ModuleList.m_Infos[i].m_Filename) + 1);
      }
    }
    align();

    // Write raw values for stack frames
    frame_offset.Update(ftell(f));
    frame_count.Update(g_StackData.m_Count);
    wdata(g_StackData.m_Frames, g_StackData.m_Count * sizeof g_StackData.m_Frames[0]);

    align();
    // Write stats
    stats_offset.Update(ftell(f));
    stats_count.Update((uint32_t)g_Stats.GetCount());

    for (const RipKey& key : g_Stats.Keys())
    {
      welem(key.m_Rip);
      welem(key.m_StackOffset);
      welem(*g_Stats.Find(key));
      welem(static_cast<uint32_t>(0));
    }

    fclose(f);
    PrintCaptureSummary(filename);
  }
  else
  {
    fprintf(stderr, "Failed to open %s for writing", filename);
  }

  g_Stats.FreeAll();
  g_Stacks.FreeAll();

  VirtualMemoryFree(g_StackData.m_Frames, g_StackData.m_ReserveCount);
  memset(&g_StackData, 0, sizeof g_StackData);
  memset(&g_ModuleList, 0, sizeof g_ModuleList);
}

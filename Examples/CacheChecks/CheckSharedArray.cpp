// CheckSharedArray.cpp - the third cache check: functions that share the same arrays.
//
// Callers and callees use different parts of the same lines, through references, pointers of
// other types, pointers into the middle of objects, function pointers and virtual calls. Three
// threads on three cores read the same lines, and then one of them writes them. The capture must
// charge each fill to the function that loaded the line, count the bytes of all functions in that
// fill, and separate the own lines of a call from the lines of its callees.
//
// Usage: CheckSharedArray [--model <name>] [--output <file.csim>]
//
//   OuterPass / ReadTail       the caller reads bytes 0-7 and writes bytes 8-11 of each entity, the
//                              callee (through a function pointer) reads bytes 48-63.
//   ProcessEdges / ProcessMiddle  the caller reads the first and the last 80 bytes of an array, the
//                              callee reads the bytes between them. The parts do not end at lines.
//   RecursiveSum               divides an array in two halves until one line is left: 511 calls.
//                              RecursiveEntry starts it with a tail call.
//   VisitAll                   two visitors read two parts of each entity through virtual calls.
//   ChaseInterior              follows pointers into the middle of the entities and reads a field
//                              48 bytes before the pointer.
//   GlobalTable                reads a global array with RIP-relative addresses.
//   ShiftArray                 moves an array 8 bytes up in place with memmove.
//   SharedReader / SharedWriter  three cores read the same lines, then the third core writes them. The third
//                              core is in another cluster when the CPU has more than one.

#include "CacheCheck.h"

#include <condition_variable>
#include <mutex>
#include <stddef.h>
#include <thread>

using namespace CacheCheck;

namespace
{
  CacheSim::DynamicLoader g_Cs;
  volatile uint64_t g_Sink;

  struct alignas(64) Entity
  {
    uint64_t m_Id;            // Bytes 0-7.
    uint32_t m_Flags;         // Bytes 8-11.
    uint32_t m_Padding;       // Bytes 12-15.
    float    m_Position[4];   // Bytes 16-31.
    float    m_Velocity[4];   // Bytes 32-47.
    uint64_t m_Tail[2];       // Bytes 48-63.
  };
  static_assert(sizeof(Entity) == 64, "one entity in each line");
  static_assert(offsetof(Entity, m_Tail) == 48, "layout");

  constexpr size_t kEntities = 128;

  // ---- Caller and callee use different bytes of each line -----------------------------------------

  using TailReader = uint64_t (*)(const uint8_t* tail);

  // Reads bytes 48-63 through a byte pointer, and bytes 56-59 a second time through a pointer of
  // another type. The second read uses no new bytes.
  NOINLINE uint64_t ReadTail(const uint8_t* tail)
  {
    uint64_t low, high;
    memcpy(&low, tail, sizeof low);
    memcpy(&high, tail + 8, sizeof high);
    const uint32_t again = *reinterpret_cast<const volatile uint32_t*>(tail + 8);
    return low + high + again;
  }

  // Reads bytes 0-7 through a reference, lets the callee read bytes 48-63, then writes bytes 8-11
  // through a pointer that it computes from the start of the array. The read of bytes 0-7 loads
  // the line, so this function gets the fill and the bytes of the callee.
  NOINLINE uint64_t OuterPass(Entity* entities, size_t count, TailReader read_tail)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i)
    {
      const Entity& entity = entities[i];
      sum += entity.m_Id;
      sum += read_tail(reinterpret_cast<const uint8_t*>(&entity) + offsetof(Entity, m_Tail));
      uint32_t* flags = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(entities) + i * sizeof(Entity) + offsetof(Entity, m_Flags));
      *flags = uint32_t(sum);
    }
    return sum;
  }

  // ---- The outside and the inside of one array ----------------------------------------------------

  constexpr size_t kEdgeValues = 1024;   // 4 KB: lines 0 to 63.
  constexpr size_t kEdge = 20;           // 80 bytes: line 0 and bytes 0-15 of line 1.

  // The values are unsigned: the vector code for signed values needs SSE4.1, and MSVC then reads
  // the CPU flags of the CRT (__isa_available) from one more line.
  NOINLINE uint64_t ProcessMiddle(const uint32_t* values, size_t count)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i)
      sum += values[i];
    return sum;
  }

  // The edges touch lines 0, 1, 62 and 63, so this function gets their fills. The callee reads
  // the rest of lines 1 and 62, so these fills use all their bytes.
  NOINLINE uint64_t ProcessEdges(const uint32_t* values, size_t count)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < kEdge; ++i)
      sum += values[i];
    for (size_t i = count - kEdge; i < count; ++i)
      sum += values[i];
    return sum + ProcessMiddle(values + kEdge, count - 2 * kEdge);
  }

  // ---- Recursion over one array -------------------------------------------------------------------

  constexpr size_t kRecursiveValues = 4096;   // 16 KB: 256 lines.
  constexpr size_t kLeafValues = 16;          // One line.

  // 256 leaf calls of one line and 255 calls above them. The calls of each level touch all 256
  // lines: 9 levels give 2304 lines in 511 calls.
  NOINLINE uint64_t RecursiveSum(const int32_t* values, size_t begin, size_t end)
  {
    if (end - begin <= kLeafValues)
    {
      uint64_t sum = 0;
      for (size_t i = begin; i < end; ++i)
        sum += uint32_t(values[i]);
      return sum;
    }
    const size_t middle = begin + (end - begin) / 2;
    const uint64_t left = RecursiveSum(values, begin, middle);
    return left + RecursiveSum(values, middle, end);
  }

  // The function gives its arguments to RecursiveSum without a change, so its code is one JMP to
  // RecursiveSum: a tail call. Its call must contain the 256 lines of the recursion.
  NOINLINE uint64_t RecursiveEntry(const int32_t* values, size_t begin, size_t end)
  {
    return RecursiveSum(values, begin, end);
  }

  // ---- Virtual calls ------------------------------------------------------------------------------

  class Visitor
  {
  public:
    virtual uint64_t Visit(const Entity& entity) const = 0;
  };

  class IdVisitor : public Visitor
  {
  public:
    NOINLINE uint64_t Visit(const Entity& entity) const override { return entity.m_Id * 7; }
  };

  class TailVisitor : public Visitor
  {
  public:
    NOINLINE uint64_t Visit(const Entity& entity) const override { return entity.m_Tail[0] ^ entity.m_Tail[1]; }
  };

  const IdVisitor       g_IdVisitor;
  const TailVisitor     g_TailVisitor;
  const Visitor* const  g_Visitors[2] = { &g_IdVisitor, &g_TailVisitor };

  // The first visitor loads each line. The objects, their tables of virtual functions and the
  // array of visitors are a few more lines of this function.
  NOINLINE uint64_t VisitAll(const Entity* entities, size_t count, const Visitor* const* visitors, size_t visitor_count)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i)
    {
      for (size_t v = 0; v < visitor_count; ++v)
        sum += visitors[v]->Visit(entities[i]);
    }
    return sum;
  }

  // ---- Pointers into the middle of objects --------------------------------------------------------

  // m_Tail[0] of each entity points to m_Tail[0] of the next entity. The function reads m_Id 48
  // bytes before that pointer: a negative displacement.
  NOINLINE uint64_t ChaseInterior(const uint64_t* tail, size_t steps)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < steps; ++i)
    {
      sum += tail[-6];
      tail = reinterpret_cast<const uint64_t*>(tail[0]);
    }
    return sum;
  }

  // ---- Global data --------------------------------------------------------------------------------

  alignas(64) uint32_t g_Table[1024];   // 4 KB in the image of the program.

#define READ_4(k)  g_Table[(k) * 16] + g_Table[((k) + 1) * 16] + g_Table[((k) + 2) * 16] + g_Table[((k) + 3) * 16]
#define READ_16(k) READ_4(k) + READ_4((k) + 4) + READ_4((k) + 8) + READ_4((k) + 12)

  // 64 reads with constant addresses: RIP-relative operands. The address counts from the end of
  // the instruction, so a wrong decoder moves the bytes out of the table.
  NOINLINE uint64_t GlobalTable()
  {
    return uint64_t(READ_16(0)) + READ_16(16) + READ_16(32) + READ_16(48);
  }

#undef READ_16
#undef READ_4

  // ---- A library call ------------------------------------------------------------------------------

  constexpr size_t kShiftBytes = 4096;
  constexpr size_t kShift = 8;

  // memmove reads [0, 4096) and writes [8, 4104): 65 lines and 4104 bytes. The fills go to the
  // code of memmove, and the call of this function contains its lines. The memmove of the MSVC
  // runtime also reads the pointer to its copy code for the CPU: one more line.
  NOINLINE void ShiftArray(uint8_t* bytes)
  {
    memmove(bytes + kShift, bytes, kShiftBytes);
  }

  // ---- Threads ------------------------------------------------------------------------------------

  constexpr size_t kSharedLines = 64;

  NOINLINE uint64_t SharedReader(const uint64_t* words, size_t count)
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i)
      sum ^= words[i];
    return sum;
  }

  NOINLINE void SharedWriter(uint8_t* bytes, size_t lines)
  {
    for (size_t i = 0; i < lines; ++i)
      *static_cast<volatile uint8_t*>(bytes + i * kLineBytes) = uint8_t(i);
  }

  struct SharedData
  {
    uint8_t* m_Bytes;
  };

  uint64_t ReadJob(void* context)
  {
    const SharedData* data = static_cast<const SharedData*>(context);
    return SharedReader(reinterpret_cast<const uint64_t*>(data->m_Bytes), kSharedLines * kLineBytes / sizeof(uint64_t));
  }

  uint64_t WriteJob(void* context)
  {
    SharedWriter(static_cast<const SharedData*>(context)->m_Bytes, kSharedLines);
    return 0;
  }

  /// A traced thread on one core. It runs one job at a time and stays alive until the capture ends.
  class Worker
  {
  public:
    using Job = uint64_t (*)(void* context);

    void Start(int core)
    {
      m_Thread = std::thread([this, core]()
      {
        g_Cs.SetThreadCoreMapping(g_Cs.GetCurrentThreadId(), core);
        std::unique_lock<std::mutex> lock(m_Mutex);
        m_Ready = true;
        m_Changed.notify_all();
        for (;;)
        {
          m_Changed.wait(lock, [this]() { return m_Job != nullptr || m_Quit; });
          if (m_Quit)
            return;
          const Job job = m_Job;
          void* context = m_Context;
          lock.unlock();
          const uint64_t result = job(context);
          lock.lock();
          m_Result = result;
          m_Job = nullptr;
          m_Changed.notify_all();
        }
      });
      std::unique_lock<std::mutex> lock(m_Mutex);
      m_Changed.wait(lock, [this]() { return m_Ready; });
    }

    /// Runs the job on the worker and waits for its end.
    uint64_t Run(Job job, void* context)
    {
      std::unique_lock<std::mutex> lock(m_Mutex);
      m_Job = job;
      m_Context = context;
      m_Changed.notify_all();
      m_Changed.wait(lock, [this]() { return m_Job == nullptr; });
      return m_Result;
    }

    void Stop()
    {
      if (!m_Thread.joinable())
        return;
      {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Quit = true;
        m_Changed.notify_all();
      }
      m_Thread.join();
    }

  private:
    std::thread             m_Thread;
    std::mutex              m_Mutex;
    std::condition_variable m_Changed;
    Job                     m_Job = nullptr;
    void*                   m_Context = nullptr;
    uint64_t                m_Result = 0;
    bool                    m_Ready = false;
    bool                    m_Quit = false;
  };

  // ---- Data and checks ----------------------------------------------------------------------------

  struct Block
  {
    uint8_t* m_Bytes = nullptr;
    size_t   m_Size = 0;

    void Allocate(size_t size, const char* tag, size_t tracked_size = 0)
    {
      m_Size = size;
      m_Bytes = static_cast<uint8_t*>(AllocatePages(size));
      for (size_t i = 0; i < size; ++i)
        m_Bytes[i] = uint8_t(i * 5 + 3);
      g_Cs.TrackAlloc(m_Bytes, tracked_size ? tracked_size : size, tag);
    }

    void Free()
    {
      g_Cs.TrackFree(m_Bytes);
      FreePages(m_Bytes, m_Size);
    }
  };

  const char* kOuterTag = "Shared: entities of the outer pass";
  const char* kEdgeTag = "Shared: edges and middle";
  const char* kRecursiveTag = "Shared: recursive halves";
  const char* kVisitedTag = "Shared: visited entities";
  const char* kChainTag = "Shared: interior pointer chain";
  const char* kTableTag = "Shared: global table";
  const char* kShiftTag = "Shared: memmove in place";
  const char* kThreadsTag = "Shared: lines of three cores";

  /// Links the entities in the order 0, 37, 74, ... (mod 128): each entity one time.
  const uint64_t* LinkInterior(Entity* entities)
  {
    for (size_t j = 0; j < kEntities; ++j)
    {
      Entity& from = entities[(j * 37) % kEntities];
      Entity& to = entities[((j + 1) * 37) % kEntities];
      from.m_Tail[0] = reinterpret_cast<uint64_t>(&to.m_Tail[0]);
    }
    return &entities[0].m_Tail[0];
  }

  void ExpectFills(Expectations& e, const char* function, const char* level, double fills, double used, double written, const char* why)
  {
    const std::string f = std::string("functions[") + function + "]." + level + ".";
    e.Exact(f + "fills", fills, why);
    e.Exact(f + "used_bytes", used, why);
    e.Exact(f + "written_bytes", written, why);
  }

  void ExpectCall(Expectations& e, const char* function, double calls, double max_lines, double density, double self_density,
                  const char* why)
  {
    const std::string f = std::string("functions[") + function + "].calls.";
    e.Exact(f + "calls", calls, why);
    e.Exact(f + "partial_calls", 0, "the calls start and end in the capture");
    e.Exact(f + "max_lines_per_call", max_lines, why);
    e.Ratio(f + "density", density, why);
    if (self_density >= 0)
      e.Ratio(f + "self_density", self_density, why);
  }

  void ExpectRegion(Expectations& e, const char* tag, double touched, double lines, double fills, const char* why)
  {
    const std::string r = std::string("memory.regions[") + tag + "].";
    e.Exact(r + "touched_bytes", touched, why);
    e.Exact(r + "lines", lines, why);
    e.Exact(r + "memory_fills", fills, why);
  }

  /// A core in another cluster than cores 0 and 1. A CPU with one cluster gives another core of that cluster.
  int ThirdCore(const CacheSim::CacheProfile& profile)
  {
    const uint32_t per_cluster = CacheSim::GetCoresPerCluster(profile);
    return int(per_cluster < profile.m_Cores ? per_cluster : 2);
  }

  void WriteExpectations(const char* capture, const CacheSim::CacheProfile& profile)
  {
    Expectations e;
    const double n = kEntities;

    // Outer and inner parts: 8 + 4 bytes of the caller, 16 bytes of the callee in each line.
    ExpectFills(e, "OuterPass", "memory", n, n * 28, n * 4, "the caller loads each line, the callee adds 16 bytes");
    ExpectFills(e, "OuterPass", "l1", n, n * 28, n * 4, "the callee hits the L1 fill of the caller");
    ExpectFills(e, "ReadTail", "memory", 0, 0, 0, "the caller loaded the lines");
    ExpectFills(e, "ReadTail", "l1", 0, 0, 0, "the caller loaded the lines");
    ExpectCall(e, "OuterPass", 1, n, 28.0 / 64, 12.0 / 64, "own bytes 0-11, callee bytes 48-63");
    ExpectCall(e, "ReadTail", n, 1, 16.0 / 64, 16.0 / 64, "the second read of bytes 56-59 adds no bytes");
    e.Ratio("functions[ReadTail].calls.lines_per_call", 1.0, "one line for each call");
    ExpectRegion(e, kOuterTag, n * 28, n, n, "28 bytes of each entity");
    e.Exact(std::string("memory.regions[") + kOuterTag + "].writes", n, "one write of the flags for each entity");

    // The outside and the inside of one array.
    ExpectFills(e, "ProcessEdges", "memory", 4, 256, 0, "lines 0, 1, 62 and 63; the callee uses the rest of lines 1 and 62");
    ExpectFills(e, "ProcessMiddle", "memory", 60, 60 * 64, 0, "lines 2 to 61");
    ExpectFills(e, "ProcessEdges", "l1", 4, 256, 0, "lines 0, 1, 62 and 63");
    ExpectFills(e, "ProcessMiddle", "l1", 60, 60 * 64, 0, "lines 2 to 61");
    ExpectCall(e, "ProcessEdges", 1, 64, 1.0, 160.0 / 256, "own bytes: 64 + 16 + 16 + 64 in 4 lines");
    ExpectCall(e, "ProcessMiddle", 1, 62, 3936.0 / (62 * 64), -1, "lines 1 to 62 without 16 + 16 bytes");
    ExpectRegion(e, kEdgeTag, 4096, 64, 64, "all bytes");

    // Recursion.
    ExpectFills(e, "RecursiveSum", "memory", 256, 256 * 64, 0, "the leaf calls load each line");
    ExpectCall(e, "RecursiveSum", 511, 256, 1.0, -1, "256 leaf calls and 255 calls above them");
    e.Ratio("functions[RecursiveSum].calls.lines_per_call", 4.5, "2304 lines in 511 calls, one digit");
    e.Exact("functions[RecursiveSum].calls.unused_bytes", 0, "each call uses all bytes of its lines");
    e.Ratio("functions[RecursiveSum].calls.density_per_call.min", 1.0, "each call uses all bytes of its lines");
    ExpectRegion(e, kRecursiveTag, 256 * 64, 256, 256, "all bytes");
#if defined(_WIN32)
    ExpectCall(e, "RecursiveEntry", 1, 256, 1.0, 0.0, "a JMP to RecursiveSum: the tail call contains all lines");
#endif

    // Virtual calls.
    ExpectFills(e, "IdVisitor::Visit", "memory", n, n * 24, 0, "the first visitor loads each line, the second adds 16 bytes");
    ExpectFills(e, "TailVisitor::Visit", "memory", 0, 0, 0, "the first visitor loaded the lines");
    ExpectCall(e, "IdVisitor::Visit", n, 1, 8.0 / 64, 8.0 / 64, "bytes 0-7");
    ExpectCall(e, "TailVisitor::Visit", n, 1, 16.0 / 64, 16.0 / 64, "bytes 48-63");
    e.Range("functions[VisitAll].calls.max_lines_per_call", n + 1, n + 5, "the entities, the visitor objects and their tables");
    e.Range("functions[VisitAll].memory.fills", 1, 5, "the visitor objects and their tables");
    ExpectRegion(e, kVisitedTag, n * 24, n, n, "bytes 0-7 and 48-63");

    // Interior pointers.
    ExpectFills(e, "ChaseInterior", "memory", n, n * 16, 0, "bytes 0-7 and 48-55 of each entity");
    ExpectCall(e, "ChaseInterior", 1, n, 16.0 / 64, 16.0 / 64, "bytes 0-7 and 48-55");
    ExpectRegion(e, kChainTag, n * 16, n, n, "bytes 0-7 and 48-55");

    // RIP-relative addresses.
    ExpectFills(e, "GlobalTable", "memory", 64, 64 * 4, 0, "one dword of each line");
    ExpectRegion(e, kTableTag, 64 * 4, 64, 64, "all reads are in the table");

    // memmove: the callee gets the fills, the call of ShiftArray contains the lines.
    e.Exact("functions[ShiftArray].memory.fills", 0, "memmove loads the lines");
    e.Exact("functions[ShiftArray].calls.calls", 1, "one complete call");
    e.Range("functions[ShiftArray].calls.max_lines_per_call", 65, 66, "[0, 4104): 65 lines, and the copy code pointer");
    e.Range("functions[ShiftArray].calls.density", 4112.0 / (66 * 64), 4104.0 / (65 * 64) + 0.00006, "4104 bytes in 65 lines");
    ExpectRegion(e, kShiftTag, 4104, 65, 65, "memmove touches [0, 4104)");

    // Three cores. Cores 0 and 1 share the last cache level, so core 1 adds no memory fill. The third
    // core adds one memory fill for each line only when it is in another cluster.
    const double lines = kSharedLines;
    const bool two_clusters = CacheSim::GetCoresPerCluster(profile) < profile.m_Cores;
    const double shared_fills = two_clusters ? 2 * lines : lines;
    ExpectFills(e, "SharedReader", "memory", shared_fills, shared_fills * 64, lines, "one fill in each cluster; the third core writes 1 byte of its fills");
    e.Exact("functions[SharedReader].memory.invalidated_fills", two_clusters ? lines : 0, "the write ends the fills of the other cluster only");
    ExpectFills(e, "SharedReader", "l1", 3 * lines, 3 * lines * 64, lines, "one L1 fill on each core");
    e.Exact("functions[SharedReader].l1.invalidated_fills", 2 * lines, "the write ends the L1 fills of cores 0 and 1");
#if defined(_WIN32)
    // ReadJob ends with a tail call (JMP) to SharedReader on the workers: the call tracker must
    // start a frame for it, and the call of ReadJob must contain its lines.
    ExpectCall(e, "SharedReader", 3, lines, 1.0, 1.0, "one call on each core, two of them tail calls");
    ExpectCall(e, "ReadJob", 2, lines + 1, (8 + lines * 64) / ((lines + 1) * 64), 8.0 / 64, "own 8 bytes of the job data, and the tail call");
    e.Range("totals.calls.tail_calls", 2, 1e12, "the tail calls of ReadJob");
#else
    // The call tracker does not find tail calls on this platform: SharedReader is part of ReadJob.
    ExpectCall(e, "SharedReader", 1, lines, 1.0, 1.0, "the call on core 0");
#endif
    ExpectFills(e, "SharedWriter", "memory", 0, 0, 0, "the third core has the lines already");
    ExpectFills(e, "SharedWriter", "l1", 0, 0, 0, "the third core has the lines already");
    e.Exact("functions[SharedWriter].memory.invalidated_fills", 0, "no fills");
    ExpectCall(e, "SharedWriter", 1, lines, 1.0 / 64, 1.0 / 64, "1 byte of each line");
    ExpectRegion(e, kThreadsTag, lines * 64, lines, shared_fills, "one memory fill in each cluster");
    e.Exact(std::string("memory.regions[") + kThreadsTag + "].writes", lines, "one write for each line");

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

  const CacheSim::CacheProfile& profile = *CacheSim::FindCacheProfile(options.m_Model.c_str());

  Block outer, edges, recursive, visited, chain, shift, shared;
  outer.Allocate(kEntities * sizeof(Entity), kOuterTag);
  edges.Allocate(kEdgeValues * sizeof(uint32_t), kEdgeTag);
  recursive.Allocate(kRecursiveValues * sizeof(int32_t), kRecursiveTag);
  visited.Allocate(kEntities * sizeof(Entity), kVisitedTag);
  chain.Allocate(kEntities * sizeof(Entity), kChainTag);
  shift.Allocate(2 * kPageBytes, kShiftTag, kShiftBytes + kShift);
  shared.Allocate(kSharedLines * kLineBytes, kThreadsTag);

  const uint64_t* chain_start = LinkInterior(reinterpret_cast<Entity*>(chain.m_Bytes));
  for (size_t i = 0; i < 1024; ++i)
    g_Table[i] = uint32_t(i * 3 + 1);
  g_Cs.TrackAlloc(g_Table, sizeof g_Table, kTableTag);

  SharedData shared_data = { shared.m_Bytes };
  Worker same_cluster, third_core;
  same_cluster.Start(1);
  third_core.Start(ThirdCore(profile));

  if (!g_Cs.Start())
  {
    fprintf(stderr, "Start failed\n");
    return 2;
  }

  uint64_t sink = 0;
  sink += OuterPass(reinterpret_cast<Entity*>(outer.m_Bytes), kEntities, &ReadTail);
  sink += ProcessEdges(reinterpret_cast<const uint32_t*>(edges.m_Bytes), kEdgeValues);
  sink += RecursiveEntry(reinterpret_cast<const int32_t*>(recursive.m_Bytes), 0, kRecursiveValues);
  sink += VisitAll(reinterpret_cast<const Entity*>(visited.m_Bytes), kEntities, g_Visitors, 2);
  sink += ChaseInterior(chain_start, kEntities);
  sink += GlobalTable();
  ShiftArray(shift.m_Bytes);

  // Three cores read the lines one after the other, then the third core writes them.
  sink += ReadJob(&shared_data);
  sink += same_cluster.Run(&ReadJob, &shared_data);
  sink += third_core.Run(&ReadJob, &shared_data);
  third_core.Run(&WriteJob, &shared_data);

  g_Cs.End();
  g_Sink = sink;
  same_cluster.Stop();
  third_core.Stop();

  g_Cs.TrackFree(g_Table);
  for (Block* b : { &outer, &edges, &recursive, &visited, &chain, &shift, &shared })
    b->Free();

  const char* capture = g_Cs.GetLastCaptureFile();
  printf("Capture: %s\n", capture);
  if (!capture[0])
    return 3;
  WriteExpectations(capture, profile);
  return 0;
}

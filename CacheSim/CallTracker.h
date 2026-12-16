#pragma once

#include <stddef.h>
#include <stdint.h>

/// Shadow call stack of one thread, call path IDs and per-call data density.
///
/// The tracker follows CALL and RET instead of a full stack unwind after each call. A frame starts
/// at the first instruction after a CALL and ends when RSP rises above the address of its return
/// address, which also covers longjmp and frames that a return skips. A tail call (a JMP to another
/// function) starts a frame on the return address of the current frame: both frames end at the
/// same RET, so the caller keeps the lines of the callee as with a CALL.
///
/// Each frame collects the cache lines that its own instructions touch (self) and the lines of
/// its callees (inclusive), with a byte mask for each line. When a frame ends, its line counts and
/// used bytes go into statistics for its function and for its call path.
namespace CacheSim
{
  /// Memory for the trackers. The trap handler cannot use the CRT heap, so the DLL passes
  /// functions that call the OS directly. m_Alloc returns zeroed memory.
  struct TrackerAllocator
  {
    void* (*m_Alloc)(void* context, size_t size) = nullptr;
    void  (*m_Free)(void* context, void* p, size_t size) = nullptr;
    void*  m_Context = nullptr;

    void* Alloc(size_t size) const { return m_Alloc(m_Context, size); }
    void Free(void* p, size_t size) const { m_Free(m_Context, p, size); }
  };

  /// Trie of call paths. A path is the chain of return addresses from the thread root to a frame,
  /// the same data as a version 2 stack. ID 0 is the empty path. Not thread safe: lock it.
  class CallPathTable
  {
  public:
    void Init(const TrackerAllocator& allocator);
    void Release();

    /// Finds or adds the path `parent` + `return_address`.
    uint32_t Child(uint32_t parent, uint64_t return_address);
    uint32_t Parent(uint32_t id) const;
    uint64_t ReturnAddress(uint32_t id) const;
    uint32_t Count() const { return m_Count; }

  private:
    struct Node
    {
      uint64_t m_ReturnAddress;
      uint32_t m_Parent;
      uint32_t m_Padding;
    };

    void Grow();

    TrackerAllocator m_Allocator;
    Node*     m_Nodes = nullptr;
    uint32_t  m_Count = 0;
    uint32_t  m_Capacity = 0;
    uint32_t* m_Index = nullptr;        ///< Open addressing: node ID + 1, 0 = empty.
    uint32_t  m_IndexCapacity = 0;
  };

  enum
  {
    kCallUtilBins   = 65,   ///< Bin N: utilization of N/64 (rounded).
    kCallLog2Bins   = 32,   ///< Bin N: line count with bit length N (0 = no lines, 1 = 1, 2 = 2-3, 3 = 4-7 ...).
    kCallByteBins   = 65,   ///< Bin N: lines with N used bytes.
  };

  /// Statistics of the calls of one function. Complete calls only, except m_PartialCalls.
  struct FunctionCallStats
  {
    uint64_t m_Rip;                 ///< Entry address of the function (or an address in it).
    uint64_t m_Calls;
    uint64_t m_PartialCalls;        ///< Calls that started before the capture or ended after it.
    uint64_t m_Instructions;        ///< Own instructions of the complete calls.
    uint64_t m_SelfLines;
    uint64_t m_SelfUsedBytes;
    uint64_t m_SelfReadBytes;
    uint64_t m_SelfWrittenBytes;
    uint64_t m_InclLines;
    uint64_t m_InclUsedBytes;
    uint64_t m_InclWrittenBytes;
    uint32_t m_SelfUtil[kCallUtilBins];      ///< Calls by own utilization (calls without own lines are not counted).
    uint32_t m_InclUtil[kCallUtilBins];      ///< Calls by inclusive utilization.
    uint32_t m_InclLinesLog2[kCallLog2Bins]; ///< Calls by inclusive line count.
    uint32_t m_SelfLineBytes[kCallByteBins]; ///< Own lines of all calls by used bytes.
    uint32_t m_MaxInclLines;
    uint32_t m_MaxSelfLines;
  };

  /// Statistics of the calls of one function on one call path.
  struct PathCallStats
  {
    uint64_t m_Rip;
    uint32_t m_Path;
    uint32_t m_Padding;
    uint64_t m_Calls;
    uint64_t m_PartialCalls;
    uint64_t m_SelfLines;
    uint64_t m_SelfUsedBytes;
    uint64_t m_InclLines;
    uint64_t m_InclUsedBytes;
  };

  struct CallTotals
  {
    uint64_t m_Calls;           ///< Frames that a CALL started and a return ended.
    uint64_t m_PartialCalls;
    uint64_t m_Returns;
    uint64_t m_Mismatches;      ///< Returns to an address other than the return address (longjmp, unwinding).
    uint64_t m_MaxDepth;
    uint64_t m_TailCalls;       ///< Frames that PushTailCall started.
  };

  class CallTracker
  {
  public:
    void Init(const TrackerAllocator& allocator);
    void Release();

    /// Starts with the stack of the thread. Frame 0 is the innermost function. return_addresses[i]
    /// is the return address of frame i and entry_rsps[i] the address that holds it (0 when not known).
    /// `count` addresses give count + 1 frames: the outermost frame has no return address.
    void Begin(CallPathTable& paths, const uint64_t* return_addresses, const uint64_t* entry_rsps, int count, uint64_t rip);

    bool HasPendingCall() const { return m_PendingCall; }

    /// Starts the frame of the last CALL. Call with the path table locked, before BeforeInstruction.
    void PushPendingCall(CallPathTable& paths, uint64_t rip, uint64_t rsp);

    /// Ends the frames that returned before the instruction at `rip` executes with stack pointer `rsp`.
    void BeforeInstruction(uint64_t rip, uint64_t rsp);

    /// Adds a data access of the current instruction to the current frame.
    void RecordAccess(uint64_t addr, uint32_t size, bool write);

    void CountInstruction();

    /// After the instruction: remembers a CALL (with its return address) or a RET.
    void AfterInstruction(bool is_call, bool is_return, uint64_t return_address, uint64_t rsp);

    /// After an unconditional JMP at `rip`. When RSP points to the return address of the current
    /// frame, the function has no stack data left, and the jump can be a tail call. The trap
    /// handler then checks the target at the next instruction: see TakePendingJump.
    void AfterJump(uint64_t rip, uint64_t rsp);

    /// True when the last instruction was a jump that AfterJump kept. Gives its address and forgets it.
    bool TakePendingJump(uint64_t* jump_rip);

    /// Starts the frame of a tail call from the jump at `jump_rip` to `rip`. The frame has the return
    /// address and the stack slot of the current frame. Its call path adds `jump_rip + 1`, so the
    /// call tree shows the function of the jump. Call with the path table locked, before BeforeInstruction.
    void PushTailCall(CallPathTable& paths, uint64_t jump_rip, uint64_t rip, uint64_t rsp);

    /// Call path ID of the current frame.
    uint32_t CurrentPath() const;
    uint32_t Depth() const { return m_Depth; }

    /// Ends all open frames as partial calls. Call at capture end.
    void FinishAll();

    const CallTotals& Totals() const { return m_Totals; }

    /// Visits the statistics. The pointers stay valid until Release.
    template <typename Fn> void ForEachFunction(Fn fn) const
    {
      for (uint32_t i = 0; i < m_Functions.m_Capacity; ++i)
      {
        if (m_Functions.m_Slots[i].m_Used)
          fn(m_Functions.m_Slots[i].m_Value);
      }
    }

    template <typename Fn> void ForEachPath(Fn fn) const
    {
      for (uint32_t i = 0; i < m_Paths.m_Capacity; ++i)
      {
        if (m_Paths.m_Slots[i].m_Used)
          fn(m_Paths.m_Slots[i].m_Value);
      }
    }

    // ---- Implementation types (public for the templates above) ----------------------------------

    struct LineEntry
    {
      uint64_t m_Line;      ///< 0 = empty slot.
      uint64_t m_Read;
      uint64_t m_Written;
    };

    struct LineSet
    {
      LineEntry* m_Entries = nullptr;
      uint32_t   m_Capacity = 0;
      uint32_t   m_Count = 0;
    };

    template <typename Value>
    struct StatsMap
    {
      struct Slot
      {
        uint64_t m_Key;
        uint32_t m_Key2;
        uint32_t m_Used;
        Value    m_Value;
      };
      Slot*    m_Slots = nullptr;
      uint32_t m_Capacity = 0;
      uint32_t m_Count = 0;
    };

  private:
    struct Frame
    {
      uint64_t m_EntryRsp;        ///< Address of the return address. ~0 when not known.
      uint64_t m_Rip;             ///< Entry address, or an address in the function for a partial frame.
      uint64_t m_ReturnAddress;
      uint64_t m_Instructions;
      uint32_t m_Path;
      uint32_t m_ParentPath;
      uint32_t m_Partial;
      uint32_t m_Padding;
      LineSet  m_Self;
      LineSet  m_Incl;            ///< Lines of the callees that ended.
    };

    LineEntry* Upsert(LineSet& set, uint64_t line);
    void GrowSet(LineSet& set);
    void FreeSet(LineSet& set);
    void MergeInto(LineSet& dst, LineSet& src);   ///< Moves when dst is empty. Empties src.
    void PopFrame();
    void PushFrame(const Frame& f);

    template <typename Value>
    Value* FindOrAdd(StatsMap<Value>& map, uint64_t key, uint32_t key2);
    template <typename Value>
    void GrowMap(StatsMap<Value>& map);

    TrackerAllocator        m_Allocator;
    Frame*                  m_Frames = nullptr;
    uint32_t                m_Depth = 0;
    uint32_t                m_FrameCapacity = 0;
    bool                    m_PendingCall = false;
    bool                    m_PendingReturn = false;
    bool                    m_PendingJump = false;
    uint64_t                m_PendingJumpRip = 0;
    uint64_t                m_PendingReturnAddress = 0;
    uint64_t                m_PendingRsp = 0;
    uint64_t                m_LastLine = 0;
    LineEntry*              m_LastEntry = nullptr;
    StatsMap<FunctionCallStats> m_Functions;
    StatsMap<PathCallStats>     m_Paths;
    CallTotals              m_Totals = {};
  };
}

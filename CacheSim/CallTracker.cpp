#include "CacheSim/CallTracker.h"
#include "CacheSim/ByteMask.h"

#include <string.h>

namespace CacheSim
{
  namespace
  {
    constexpr uint64_t kUnknownRsp = ~0ull;

    /// Frames on one return address: the frame of the CALL and its chain of tail calls. A loop of
    /// tail calls must not grow the shadow stack without a limit.
    constexpr uint32_t kMaxFramesOnOneSlot = 16;

    inline uint64_t HashLine(uint64_t line)
    {
      return (line >> kLineShift) * 0x9E3779B97F4A7C15ull;
    }

    inline uint64_t HashKey(uint64_t a, uint32_t b)
    {
      return (a ^ (uint64_t(b) * 0xC2B2AE3D27D4EB4Full)) * 0x9E3779B97F4A7C15ull;
    }

    inline uint32_t BitLength(uint64_t v)
    {
      uint32_t n = 0;
      while (v)
      {
        ++n;
        v >>= 1;
      }
      return n;
    }

    struct SetStats
    {
      uint64_t m_Lines = 0;
      uint64_t m_Used = 0;
      uint64_t m_Read = 0;
      uint64_t m_Written = 0;
    };

    SetStats Measure(const CallTracker::LineSet& set, uint32_t* byte_histogram)
    {
      SetStats s;
      for (uint32_t i = 0; i < set.m_Capacity; ++i)
      {
        const CallTracker::LineEntry& e = set.m_Entries[i];
        if (!e.m_Line)
          continue;
        const uint32_t used = PopCount64(e.m_Read | e.m_Written);
        ++s.m_Lines;
        s.m_Used += used;
        s.m_Read += PopCount64(e.m_Read);
        s.m_Written += PopCount64(e.m_Written);
        if (byte_histogram)
          ++byte_histogram[used];
      }
      return s;
    }

    inline uint32_t UtilBin(const SetStats& s)
    {
      // used / (lines * 64), in 64ths, rounded.
      return uint32_t((s.m_Used + s.m_Lines / 2) / s.m_Lines);
    }
  }

  // ---- CallPathTable -------------------------------------------------------------------------------

  void CallPathTable::Init(const TrackerAllocator& allocator)
  {
    m_Allocator = allocator;
    m_Count = 0;
    m_Capacity = 0;
    m_Nodes = nullptr;
    m_Index = nullptr;
    m_IndexCapacity = 0;
    Grow();
    // ID 0: the empty path.
    m_Nodes[0].m_ReturnAddress = 0;
    m_Nodes[0].m_Parent = 0;
    m_Count = 1;
  }

  void CallPathTable::Release()
  {
    if (m_Nodes)
      m_Allocator.Free(m_Nodes, size_t(m_Capacity) * sizeof(Node));
    if (m_Index)
      m_Allocator.Free(m_Index, size_t(m_IndexCapacity) * sizeof(uint32_t));
    m_Nodes = nullptr;
    m_Index = nullptr;
    m_Count = m_Capacity = m_IndexCapacity = 0;
  }

  void CallPathTable::Grow()
  {
    const uint32_t capacity = m_Capacity ? m_Capacity * 2 : 4096;
    Node* nodes = static_cast<Node*>(m_Allocator.Alloc(size_t(capacity) * sizeof(Node)));
    if (m_Nodes)
    {
      memcpy(nodes, m_Nodes, size_t(m_Count) * sizeof(Node));
      m_Allocator.Free(m_Nodes, size_t(m_Capacity) * sizeof(Node));
    }
    m_Nodes = nodes;
    m_Capacity = capacity;

    // The index keeps a load factor below 50 %.
    const uint32_t index_capacity = capacity * 2;
    uint32_t* index = static_cast<uint32_t*>(m_Allocator.Alloc(size_t(index_capacity) * sizeof(uint32_t)));
    for (uint32_t id = 1; id < m_Count; ++id)
    {
      uint64_t h = HashKey(m_Nodes[id].m_ReturnAddress, m_Nodes[id].m_Parent);
      for (;; ++h)
      {
        uint32_t& slot = index[h & (index_capacity - 1)];
        if (!slot)
        {
          slot = id + 1;
          break;
        }
      }
    }
    if (m_Index)
      m_Allocator.Free(m_Index, size_t(m_IndexCapacity) * sizeof(uint32_t));
    m_Index = index;
    m_IndexCapacity = index_capacity;
  }

  uint32_t CallPathTable::Child(uint32_t parent, uint64_t return_address)
  {
    uint64_t h = HashKey(return_address, parent);
    for (;; ++h)
    {
      const uint32_t slot = m_Index[h & (m_IndexCapacity - 1)];
      if (!slot)
        break;
      const Node& n = m_Nodes[slot - 1];
      if (n.m_ReturnAddress == return_address && n.m_Parent == parent)
        return slot - 1;
    }

    if (m_Count == m_Capacity)
      Grow();

    const uint32_t id = m_Count++;
    m_Nodes[id].m_ReturnAddress = return_address;
    m_Nodes[id].m_Parent = parent;
    for (h = HashKey(return_address, parent);; ++h)
    {
      uint32_t& slot = m_Index[h & (m_IndexCapacity - 1)];
      if (!slot)
      {
        slot = id + 1;
        break;
      }
    }
    return id;
  }

  uint32_t CallPathTable::Parent(uint32_t id) const
  {
    return id < m_Count ? m_Nodes[id].m_Parent : 0;
  }

  uint64_t CallPathTable::ReturnAddress(uint32_t id) const
  {
    return id < m_Count ? m_Nodes[id].m_ReturnAddress : 0;
  }

  // ---- CallTracker: memory -------------------------------------------------------------------------

  void CallTracker::Init(const TrackerAllocator& allocator)
  {
    m_Allocator = allocator;
    m_FrameCapacity = 256;
    m_Frames = static_cast<Frame*>(m_Allocator.Alloc(size_t(m_FrameCapacity) * sizeof(Frame)));
    m_Depth = 0;
    m_PendingCall = m_PendingReturn = m_PendingJump = false;
    m_LastLine = 0;
    m_LastEntry = nullptr;
    m_Functions = StatsMap<FunctionCallStats>();
    m_Paths = StatsMap<PathCallStats>();
    memset(&m_Totals, 0, sizeof m_Totals);
  }

  void CallTracker::Release()
  {
    for (uint32_t i = 0; i < m_Depth; ++i)
    {
      FreeSet(m_Frames[i].m_Self);
      FreeSet(m_Frames[i].m_Incl);
    }
    if (m_Frames)
      m_Allocator.Free(m_Frames, size_t(m_FrameCapacity) * sizeof(Frame));
    if (m_Functions.m_Slots)
      m_Allocator.Free(m_Functions.m_Slots, size_t(m_Functions.m_Capacity) * sizeof(StatsMap<FunctionCallStats>::Slot));
    if (m_Paths.m_Slots)
      m_Allocator.Free(m_Paths.m_Slots, size_t(m_Paths.m_Capacity) * sizeof(StatsMap<PathCallStats>::Slot));
    m_Frames = nullptr;
    m_Depth = m_FrameCapacity = 0;
    m_Functions = StatsMap<FunctionCallStats>();
    m_Paths = StatsMap<PathCallStats>();
  }

  void CallTracker::FreeSet(LineSet& set)
  {
    if (set.m_Entries)
      m_Allocator.Free(set.m_Entries, size_t(set.m_Capacity) * sizeof(LineEntry));
    set = LineSet();
  }

  void CallTracker::GrowSet(LineSet& set)
  {
    const uint32_t capacity = set.m_Capacity ? set.m_Capacity * 2 : 16;
    LineEntry* entries = static_cast<LineEntry*>(m_Allocator.Alloc(size_t(capacity) * sizeof(LineEntry)));
    for (uint32_t i = 0; i < set.m_Capacity; ++i)
    {
      const LineEntry& e = set.m_Entries[i];
      if (!e.m_Line)
        continue;
      for (uint64_t h = HashLine(e.m_Line);; ++h)
      {
        LineEntry& slot = entries[h & (capacity - 1)];
        if (!slot.m_Line)
        {
          slot = e;
          break;
        }
      }
    }
    if (set.m_Entries)
      m_Allocator.Free(set.m_Entries, size_t(set.m_Capacity) * sizeof(LineEntry));
    set.m_Entries = entries;
    set.m_Capacity = capacity;
    m_LastEntry = nullptr;
    m_LastLine = 0;
  }

  CallTracker::LineEntry* CallTracker::Upsert(LineSet& set, uint64_t line)
  {
    if ((set.m_Count + 1) * 2 > set.m_Capacity)
      GrowSet(set);
    for (uint64_t h = HashLine(line);; ++h)
    {
      LineEntry& slot = set.m_Entries[h & (set.m_Capacity - 1)];
      if (slot.m_Line == line)
        return &slot;
      if (!slot.m_Line)
      {
        slot.m_Line = line;
        ++set.m_Count;
        return &slot;
      }
    }
  }

  void CallTracker::MergeInto(LineSet& dst, LineSet& src)
  {
    if (!src.m_Count)
    {
      FreeSet(src);
      return;
    }
    if (!dst.m_Count)
    {
      FreeSet(dst);
      dst = src;
      src = LineSet();
      return;
    }
    // Insert the smaller set into the larger one.
    if (src.m_Count > dst.m_Count)
    {
      LineSet t = dst;
      dst = src;
      src = t;
    }
    for (uint32_t i = 0; i < src.m_Capacity; ++i)
    {
      const LineEntry& e = src.m_Entries[i];
      if (!e.m_Line)
        continue;
      LineEntry* d = Upsert(dst, e.m_Line);
      d->m_Read |= e.m_Read;
      d->m_Written |= e.m_Written;
    }
    FreeSet(src);
  }

  template <typename Value>
  void CallTracker::GrowMap(StatsMap<Value>& map)
  {
    using Slot = typename StatsMap<Value>::Slot;
    const uint32_t capacity = map.m_Capacity ? map.m_Capacity * 2 : 256;
    Slot* slots = static_cast<Slot*>(m_Allocator.Alloc(size_t(capacity) * sizeof(Slot)));
    for (uint32_t i = 0; i < map.m_Capacity; ++i)
    {
      const Slot& s = map.m_Slots[i];
      if (!s.m_Used)
        continue;
      for (uint64_t h = HashKey(s.m_Key, s.m_Key2);; ++h)
      {
        Slot& d = slots[h & (capacity - 1)];
        if (!d.m_Used)
        {
          d = s;
          break;
        }
      }
    }
    if (map.m_Slots)
      m_Allocator.Free(map.m_Slots, size_t(map.m_Capacity) * sizeof(Slot));
    map.m_Slots = slots;
    map.m_Capacity = capacity;
  }

  template <typename Value>
  Value* CallTracker::FindOrAdd(StatsMap<Value>& map, uint64_t key, uint32_t key2)
  {
    if ((map.m_Count + 1) * 2 > map.m_Capacity)
      GrowMap(map);
    for (uint64_t h = HashKey(key, key2);; ++h)
    {
      auto& s = map.m_Slots[h & (map.m_Capacity - 1)];
      if (s.m_Used && s.m_Key == key && s.m_Key2 == key2)
        return &s.m_Value;
      if (!s.m_Used)
      {
        s.m_Used = 1;
        s.m_Key = key;
        s.m_Key2 = key2;
        ++map.m_Count;
        return &s.m_Value;
      }
    }
  }

  // ---- CallTracker: frames -------------------------------------------------------------------------

  void CallTracker::PushFrame(const Frame& f)
  {
    if (m_Depth == m_FrameCapacity)
    {
      const uint32_t capacity = m_FrameCapacity * 2;
      Frame* frames = static_cast<Frame*>(m_Allocator.Alloc(size_t(capacity) * sizeof(Frame)));
      memcpy(frames, m_Frames, size_t(m_Depth) * sizeof(Frame));
      m_Allocator.Free(m_Frames, size_t(m_FrameCapacity) * sizeof(Frame));
      m_Frames = frames;
      m_FrameCapacity = capacity;
    }
    m_Frames[m_Depth++] = f;
    if (m_Depth > m_Totals.m_MaxDepth)
      m_Totals.m_MaxDepth = m_Depth;
    m_LastEntry = nullptr;
    m_LastLine = 0;
  }

  void CallTracker::Begin(CallPathTable& paths, const uint64_t* return_addresses, const uint64_t* entry_rsps, int count, uint64_t rip)
  {
    // Paths go from the outermost frame (the empty path) to the innermost frame.
    uint32_t parent = 0;
    for (int k = count; k >= 0; --k)
    {
      Frame f;
      memset(&f, 0, sizeof f);
      f.m_ParentPath = parent;
      if (k == count)
      {
        f.m_Path = 0;
        f.m_EntryRsp = kUnknownRsp;
      }
      else
      {
        f.m_Path = paths.Child(parent, return_addresses[k]);
        f.m_ReturnAddress = return_addresses[k];
        f.m_EntryRsp = entry_rsps && entry_rsps[k] ? entry_rsps[k] : kUnknownRsp;
      }
      // Frame k runs at the return address of frame k - 1 (or at `rip` for the innermost frame).
      f.m_Rip = k == 0 ? rip : return_addresses[k - 1] - 1;
      f.m_Partial = 1;
      PushFrame(f);
      parent = f.m_Path;
    }
  }

  void CallTracker::PushPendingCall(CallPathTable& paths, uint64_t rip, uint64_t rsp)
  {
    m_PendingCall = false;
    // After a CALL, RSP is 8 lower. Other values mean that the callee already returned while
    // the handler did not look (code that it skips), so there is no frame to start.
    if (rsp != m_PendingRsp - 8)
      return;
    const uint32_t parent = m_Depth ? m_Frames[m_Depth - 1].m_Path : 0;
    Frame f;
    memset(&f, 0, sizeof f);
    f.m_EntryRsp = rsp;
    f.m_Rip = rip;
    f.m_ReturnAddress = m_PendingReturnAddress;
    f.m_Path = paths.Child(parent, m_PendingReturnAddress);
    f.m_ParentPath = parent;
    PushFrame(f);
  }

  void CallTracker::PushTailCall(CallPathTable& paths, uint64_t jump_rip, uint64_t rip, uint64_t rsp)
  {
    // A JMP does not change RSP. Another value means that the handler did not see the code between.
    if (!m_Depth || rsp != m_Frames[m_Depth - 1].m_EntryRsp)
      return;

    // When the chain on this return address is at the limit, the newest tail frame ends before
    // the next one starts.
    uint32_t on_slot = 0;
    for (uint32_t i = m_Depth; i-- > 0 && m_Frames[i].m_EntryRsp == rsp;)
      ++on_slot;
    if (on_slot >= kMaxFramesOnOneSlot)
      PopFrame();

    const Frame& top = m_Frames[m_Depth - 1];
    Frame f;
    memset(&f, 0, sizeof f);
    f.m_EntryRsp = top.m_EntryRsp;
    f.m_Rip = rip;
    f.m_ReturnAddress = top.m_ReturnAddress;
    // The reports resolve a path entry like a return address, at the entry - 1. A JMP has at least
    // two bytes, so jump_rip + 1 resolves to the jump, also when it is the first instruction of a
    // function (an import thunk).
    f.m_Path = paths.Child(top.m_Path, jump_rip + 1);
    f.m_ParentPath = top.m_Path;
    PushFrame(f);
    ++m_Totals.m_TailCalls;
  }

  void CallTracker::BeforeInstruction(uint64_t rip, uint64_t rsp)
  {
    if (m_PendingReturn)
    {
      // A RET left a frame whose entry is not known.
      m_PendingReturn = false;
      if (m_Depth > 1)
      {
        PopFrame();
        ++m_Totals.m_Returns;
      }
    }

    bool popped = false;
    uint64_t expected = 0;
    while (m_Depth)
    {
      const Frame& top = m_Frames[m_Depth - 1];
      if (top.m_EntryRsp == kUnknownRsp || rsp <= top.m_EntryRsp)
        break;
      expected = top.m_ReturnAddress;
      PopFrame();
      popped = true;
      ++m_Totals.m_Returns;
    }
    if (popped && rip != expected)
      ++m_Totals.m_Mismatches;
  }

  void CallTracker::RecordAccess(uint64_t addr, uint32_t size, bool write)
  {
    if (!m_Depth)
      return;
    LineSet& set = m_Frames[m_Depth - 1].m_Self;
    ForEachLine(addr, size, [&](uint64_t line, uint64_t mask)
    {
      LineEntry* e = (m_LastEntry && m_LastLine == line) ? m_LastEntry : Upsert(set, line);
      if (write)
        e->m_Written |= mask;
      else
        e->m_Read |= mask;
      m_LastLine = line;
      m_LastEntry = e;
    });
  }

  void CallTracker::CountInstruction()
  {
    if (m_Depth)
      ++m_Frames[m_Depth - 1].m_Instructions;
  }

  void CallTracker::AfterInstruction(bool is_call, bool is_return, uint64_t return_address, uint64_t rsp)
  {
    if (is_call)
    {
      m_PendingCall = true;
      m_PendingReturnAddress = return_address;
      m_PendingRsp = rsp;
    }
    else if (is_return && m_Depth && m_Frames[m_Depth - 1].m_EntryRsp == kUnknownRsp)
    {
      m_PendingReturn = true;
    }
  }

  void CallTracker::AfterJump(uint64_t rip, uint64_t rsp)
  {
    if (!m_Depth)
      return;
    const uint64_t entry_rsp = m_Frames[m_Depth - 1].m_EntryRsp;
    if (entry_rsp == kUnknownRsp || rsp != entry_rsp)
      return;
    m_PendingJump = true;
    m_PendingJumpRip = rip;
  }

  bool CallTracker::TakePendingJump(uint64_t* jump_rip)
  {
    if (!m_PendingJump)
      return false;
    m_PendingJump = false;
    *jump_rip = m_PendingJumpRip;
    return true;
  }

  uint32_t CallTracker::CurrentPath() const
  {
    return m_Depth ? m_Frames[m_Depth - 1].m_Path : 0;
  }

  void CallTracker::PopFrame()
  {
    Frame f = m_Frames[--m_Depth];
    m_LastEntry = nullptr;
    m_LastLine = 0;

    uint32_t self_bytes[kCallByteBins];
    memset(self_bytes, 0, sizeof self_bytes);
    const SetStats self = Measure(f.m_Self, self_bytes);
    MergeInto(f.m_Incl, f.m_Self);
    const SetStats incl = Measure(f.m_Incl, nullptr);

    if (f.m_Partial)
    {
      ++m_Totals.m_PartialCalls;
      FunctionCallStats* fs = FindOrAdd(m_Functions, f.m_Rip, 0);
      fs->m_Rip = f.m_Rip;
      ++fs->m_PartialCalls;
      PathCallStats* ps = FindOrAdd(m_Paths, f.m_Rip, f.m_Path);
      ps->m_Rip = f.m_Rip;
      ps->m_Path = f.m_Path;
      ++ps->m_PartialCalls;
    }
    else
    {
      ++m_Totals.m_Calls;
      FunctionCallStats* fs = FindOrAdd(m_Functions, f.m_Rip, 0);
      fs->m_Rip = f.m_Rip;
      ++fs->m_Calls;
      fs->m_Instructions += f.m_Instructions;
      fs->m_SelfLines += self.m_Lines;
      fs->m_SelfUsedBytes += self.m_Used;
      fs->m_SelfReadBytes += self.m_Read;
      fs->m_SelfWrittenBytes += self.m_Written;
      fs->m_InclLines += incl.m_Lines;
      fs->m_InclUsedBytes += incl.m_Used;
      fs->m_InclWrittenBytes += incl.m_Written;
      if (self.m_Lines)
        ++fs->m_SelfUtil[UtilBin(self)];
      if (incl.m_Lines)
        ++fs->m_InclUtil[UtilBin(incl)];
      const uint32_t log2 = BitLength(incl.m_Lines);
      ++fs->m_InclLinesLog2[log2 < kCallLog2Bins ? log2 : kCallLog2Bins - 1];
      for (uint32_t b = 0; b < kCallByteBins; ++b)
        fs->m_SelfLineBytes[b] += self_bytes[b];
      if (incl.m_Lines > fs->m_MaxInclLines)
        fs->m_MaxInclLines = uint32_t(incl.m_Lines);
      if (self.m_Lines > fs->m_MaxSelfLines)
        fs->m_MaxSelfLines = uint32_t(self.m_Lines);

      PathCallStats* ps = FindOrAdd(m_Paths, f.m_Rip, f.m_Path);
      ps->m_Rip = f.m_Rip;
      ps->m_Path = f.m_Path;
      ++ps->m_Calls;
      ps->m_SelfLines += self.m_Lines;
      ps->m_SelfUsedBytes += self.m_Used;
      ps->m_InclLines += incl.m_Lines;
      ps->m_InclUsedBytes += incl.m_Used;
    }

    // The caller's inclusive lines contain the lines of this call.
    if (m_Depth)
      MergeInto(m_Frames[m_Depth - 1].m_Incl, f.m_Incl);
    else
      FreeSet(f.m_Incl);
  }

  void CallTracker::FinishAll()
  {
    for (uint32_t i = 0; i < m_Depth; ++i)
      m_Frames[i].m_Partial = 1;
    while (m_Depth)
      PopFrame();
    m_PendingCall = m_PendingReturn = m_PendingJump = false;
  }
}

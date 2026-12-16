#include "gtest/gtest.h"

#include "CacheSim/CallTracker.h"

#include <map>
#include <stdlib.h>

using namespace CacheSim;

namespace
{
  void* TestAlloc(void*, size_t size) { return calloc(1, size); }
  void TestFree(void*, void* p, size_t) { free(p); }

  struct TrackerFixture : public ::testing::Test
  {
    CallPathTable m_Paths;
    CallTracker   m_Tracker;
    uint64_t      m_Rsp = 0x8000;

    void SetUp() override
    {
      TrackerAllocator a;
      a.m_Alloc = &TestAlloc;
      a.m_Free = &TestFree;
      m_Paths.Init(a);
      m_Tracker.Init(a);
    }

    void TearDown() override
    {
      m_Tracker.Release();
      m_Paths.Release();
    }

    /// IsTailCallTarget of the trap handler: the answer for the next jump.
    bool m_JumpLeavesFunction = false;

    /// One instruction at `rip`: the trap handler calls the tracker in this order.
    void Step(uint64_t rip, std::initializer_list<std::pair<uint64_t, uint32_t>> reads = {}, bool call = false, bool ret = false,
              uint32_t length = 5)
    {
      uint64_t jump_rip = 0;
      const bool tail_call = m_Tracker.TakePendingJump(&jump_rip) && m_JumpLeavesFunction;
      if (m_Tracker.HasPendingCall())
        m_Tracker.PushPendingCall(m_Paths, rip, m_Rsp);
      else if (tail_call)
        m_Tracker.PushTailCall(m_Paths, jump_rip, rip, m_Rsp);
      m_Tracker.BeforeInstruction(rip, m_Rsp);
      for (const auto& r : reads)
        m_Tracker.RecordAccess(r.first, r.second, false);
      m_Tracker.CountInstruction();
      m_Tracker.AfterInstruction(call, ret, rip + length, m_Rsp);
      if (call)
        m_Rsp -= 8;
      if (ret)
        m_Rsp += 8;
    }

    /// An unconditional JMP at `rip`. `leaves_function` is the answer of IsTailCallTarget.
    void Jump(uint64_t rip, bool leaves_function)
    {
      Step(rip);
      m_Tracker.AfterJump(rip, m_Rsp);
      m_JumpLeavesFunction = leaves_function;
    }

    std::map<uint64_t, FunctionCallStats> Functions()
    {
      std::map<uint64_t, FunctionCallStats> result;
      m_Tracker.ForEachFunction([&](const FunctionCallStats& f) { result[f.m_Rip] = f; });
      return result;
    }
  };
}

TEST_F(TrackerFixture, CallAndReturn)
{
  m_Tracker.Begin(m_Paths, nullptr, nullptr, 0, 0x1000);
  Step(0x1000, {}, true);                                   // call 0x2000
  EXPECT_EQ(1u, m_Tracker.Depth());
  Step(0x2000, { { 0x10000, 4 }, { 0x10004, 4 } });         // 8 bytes of one line
  EXPECT_EQ(2u, m_Tracker.Depth());
  Step(0x2005, {}, false, true);                            // ret
  Step(0x1005);
  EXPECT_EQ(1u, m_Tracker.Depth());
  m_Tracker.FinishAll();

  auto f = Functions();
  ASSERT_TRUE(f.count(0x2000));
  const FunctionCallStats& callee = f[0x2000];
  EXPECT_EQ(1u, callee.m_Calls);
  EXPECT_EQ(2u, callee.m_Instructions);
  EXPECT_EQ(1u, callee.m_SelfLines);
  EXPECT_EQ(8u, callee.m_SelfUsedBytes);
  EXPECT_EQ(1u, callee.m_SelfUtil[8]);
  EXPECT_EQ(1u, callee.m_InclUtil[8]);
  EXPECT_EQ(1u, callee.m_InclLinesLog2[1]);
  EXPECT_EQ(1u, callee.m_SelfLineBytes[8]);

  // The root frame started before the capture: partial, with the callee's line in its inclusive set.
  ASSERT_TRUE(f.count(0x1000));
  EXPECT_EQ(0u, f[0x1000].m_Calls);
  EXPECT_EQ(1u, f[0x1000].m_PartialCalls);
  EXPECT_EQ(1u, m_Tracker.Totals().m_Calls);
  EXPECT_EQ(0u, m_Tracker.Totals().m_Mismatches);
}

TEST_F(TrackerFixture, InclusiveMergesCallees)
{
  m_Tracker.Begin(m_Paths, nullptr, nullptr, 0, 0x1000);
  Step(0x1000, {}, true);                                   // call A
  Step(0xA000, { { 0x20004, 4 }, { 0x20040, 64 } });        // A: bytes 4-7 of X, all of Y
  Step(0xA005, {}, true);                                   // call B
  Step(0xB000, { { 0x20000, 4 } });                         // B: bytes 0-3 of X
  Step(0xB005, {}, false, true);
  Step(0xA00A, {}, false, true);
  Step(0x1005);
  m_Tracker.FinishAll();

  auto f = Functions();
  const FunctionCallStats& a = f[0xA000];
  EXPECT_EQ(2u, a.m_SelfLines);
  EXPECT_EQ(68u, a.m_SelfUsedBytes);
  EXPECT_EQ(2u, a.m_InclLines);
  EXPECT_EQ(72u, a.m_InclUsedBytes);
  EXPECT_EQ(1u, a.m_InclUtil[36]);           // 72 of 128 bytes = 36/64
  EXPECT_EQ(1u, a.m_SelfLineBytes[4]);
  EXPECT_EQ(1u, a.m_SelfLineBytes[64]);

  const FunctionCallStats& b = f[0xB000];
  EXPECT_EQ(1u, b.m_SelfLines);
  EXPECT_EQ(4u, b.m_InclUsedBytes);
}

TEST_F(TrackerFixture, TailCallNestsInTheCaller)
{
  m_Tracker.Begin(m_Paths, nullptr, nullptr, 0, 0x1000);
  Step(0x1000, {}, true);                                   // call A
  Step(0xA000, { { 0x40000, 8 } });                         // A: 8 bytes of line X
  const uint32_t path_of_a = m_Tracker.CurrentPath();
  Jump(0xA005, true);                                       // jmp B at the entry RSP of A: a tail call
  Step(0xB000, { { 0x40040, 16 } });                        // B: 16 bytes of line Y
  EXPECT_EQ(3u, m_Tracker.Depth());
  const uint32_t path_of_b = m_Tracker.CurrentPath();
  EXPECT_EQ(path_of_a, m_Paths.Parent(path_of_b));
  EXPECT_EQ(0xA006u, m_Paths.ReturnAddress(path_of_b));     // resolved at - 1: the jump in A
  Step(0xB005, {}, false, true);                            // ret: ends B and A
  Step(0x1005);
  EXPECT_EQ(1u, m_Tracker.Depth());
  m_Tracker.FinishAll();

  auto f = Functions();
  const FunctionCallStats& a = f[0xA000];
  EXPECT_EQ(1u, a.m_Calls);
  EXPECT_EQ(2u, a.m_Instructions);
  EXPECT_EQ(1u, a.m_SelfLines);
  EXPECT_EQ(8u, a.m_SelfUsedBytes);
  EXPECT_EQ(2u, a.m_InclLines);                             // the line of B counts for the call of A
  EXPECT_EQ(24u, a.m_InclUsedBytes);
  const FunctionCallStats& b = f[0xB000];
  EXPECT_EQ(1u, b.m_Calls);
  EXPECT_EQ(2u, b.m_Instructions);
  EXPECT_EQ(1u, b.m_SelfLines);
  EXPECT_EQ(16u, b.m_InclUsedBytes);
  EXPECT_EQ(2u, m_Tracker.Totals().m_Calls);
  EXPECT_EQ(1u, m_Tracker.Totals().m_TailCalls);
  EXPECT_EQ(0u, m_Tracker.Totals().m_Mismatches);
}

TEST_F(TrackerFixture, JumpInsideAFunctionIsNotATailCall)
{
  m_Tracker.Begin(m_Paths, nullptr, nullptr, 0, 0x1000);
  Step(0x1000, {}, true);                                   // call A
  Step(0xA000);
  Jump(0xA005, false);                                      // the target is in A
  Step(0xA020, { { 0x40000, 8 } });
  EXPECT_EQ(2u, m_Tracker.Depth());
  m_Rsp -= 32;                                              // A allocates stack
  Jump(0xA025, true);                                       // RSP is below the return address: A is not done
  Step(0xA040);
  EXPECT_EQ(2u, m_Tracker.Depth());
  m_Rsp += 32;
  Step(0xA045, {}, false, true);
  Step(0x1005);
  m_Tracker.FinishAll();
  EXPECT_EQ(0u, m_Tracker.Totals().m_TailCalls);
  EXPECT_EQ(1u, Functions()[0xA000].m_Calls);
  EXPECT_EQ(6u, Functions()[0xA000].m_Instructions);
}

TEST_F(TrackerFixture, LongTailChainIsLimited)
{
  m_Tracker.Begin(m_Paths, nullptr, nullptr, 0, 0x1000);
  Step(0x1000, {}, true);                                   // call A
  Step(0xA000);
  Jump(0xA005, true);                                       // A jumps to B
  for (int i = 0; i < 40; ++i)
  {
    Step(0xB000, { { 0x50000 + uint64_t(i) * 64, 4 } });
    Jump(0xB005, true);                                     // B jumps to B again
    EXPECT_LE(m_Tracker.Depth(), 17u);                      // the root, A and at most 15 tail frames
  }
  Step(0xB000);
  Step(0xB010, {}, false, true);
  Step(0x1005);
  EXPECT_EQ(1u, m_Tracker.Depth());
  m_Tracker.FinishAll();

  auto f = Functions();
  EXPECT_EQ(41u, f[0xB000].m_Calls);
  EXPECT_EQ(41u, m_Tracker.Totals().m_TailCalls);
  EXPECT_EQ(1u, f[0xA000].m_Calls);
  EXPECT_EQ(40u, f[0xA000].m_InclLines);                    // the frames that end early give their lines up
  EXPECT_EQ(0u, m_Tracker.Totals().m_Mismatches);
}

TEST_F(TrackerFixture, LongjmpEndsSkippedFrames)
{
  m_Tracker.Begin(m_Paths, nullptr, nullptr, 0, 0x1000);
  const uint64_t root_rsp = m_Rsp;
  Step(0x1000, {}, true);                                   // call A
  Step(0xA000, {}, true);                                   // call B
  Step(0xB000, {}, true);                                   // call C
  Step(0xC000, { { 0x30000, 8 } });
  EXPECT_EQ(4u, m_Tracker.Depth());
  m_Rsp = root_rsp;                                         // longjmp back to the root
  Step(0x1100);
  EXPECT_EQ(1u, m_Tracker.Depth());
  EXPECT_EQ(3u, m_Tracker.Totals().m_Calls);
  EXPECT_EQ(1u, m_Tracker.Totals().m_Mismatches);
}

TEST_F(TrackerFixture, BeginWithUnwoundStack)
{
  // Innermost frame F0 at 0x3000, called from F1 (return 0x2010), called from F2 (return 0x1010).
  const uint64_t returns[2] = { 0x2010, 0x1010 };
  const uint64_t entry_rsps[2] = { 0x7F00, 0x7F80 };
  m_Rsp = 0x7E00;
  m_Tracker.Begin(m_Paths, returns, entry_rsps, 2, 0x3000);
  EXPECT_EQ(3u, m_Tracker.Depth());

  m_Rsp = 0x7F08;                                           // F0 returned to F1
  Step(0x2010);
  EXPECT_EQ(2u, m_Tracker.Depth());
  m_Rsp = 0x7F88;                                           // F1 returned to F2
  Step(0x1010);
  EXPECT_EQ(1u, m_Tracker.Depth());
  EXPECT_EQ(2u, m_Tracker.Totals().m_PartialCalls);
  EXPECT_EQ(0u, m_Tracker.Totals().m_Calls);
  EXPECT_EQ(0u, m_Tracker.Totals().m_Mismatches);
}

TEST_F(TrackerFixture, UnknownEntryFramePopsOnReturn)
{
  const uint64_t returns[1] = { 0x2010 };
  m_Tracker.Begin(m_Paths, returns, nullptr, 1, 0x3000);    // no entry RSPs (Linux backtrace)
  EXPECT_EQ(2u, m_Tracker.Depth());
  Step(0x3000, {}, false, true);                            // ret from F0
  Step(0x2010);
  EXPECT_EQ(1u, m_Tracker.Depth());
}

TEST_F(TrackerFixture, PathIdsMatchCallSites)
{
  m_Tracker.Begin(m_Paths, nullptr, nullptr, 0, 0x1000);
  Step(0x1000, {}, true);                                   // call site 1
  Step(0xA000);
  const uint32_t first = m_Tracker.CurrentPath();
  Step(0xA005, {}, false, true);
  Step(0x1005, {}, true);                                   // call site 2
  Step(0xA000);
  const uint32_t second = m_Tracker.CurrentPath();
  Step(0xA005, {}, false, true);
  m_Rsp += 0;
  EXPECT_NE(first, second);
  EXPECT_EQ(0x1005u, m_Paths.ReturnAddress(first));
  EXPECT_EQ(0x100Au, m_Paths.ReturnAddress(second));
  EXPECT_EQ(0u, m_Paths.Parent(first));
  EXPECT_EQ(first, m_Paths.Child(0, 0x1005));
}

TEST_F(TrackerFixture, ManyLinesGrowTheSet)
{
  m_Tracker.Begin(m_Paths, nullptr, nullptr, 0, 0x1000);
  Step(0x1000, {}, true);
  for (int i = 0; i < 5000; ++i)
    Step(0xA000, { { 0x100000 + uint64_t(i) * 64, 2 } });
  Step(0xA005, {}, false, true);
  Step(0x1005);
  m_Tracker.FinishAll();

  auto f = Functions();
  EXPECT_EQ(5000u, f[0xA000].m_SelfLines);
  EXPECT_EQ(10000u, f[0xA000].m_SelfUsedBytes);
  EXPECT_EQ(5000u, f[0xA000].m_MaxInclLines);
  EXPECT_EQ(1u, f[0xA000].m_InclLinesLog2[13]);             // 4096 <= 5000 < 8192
}

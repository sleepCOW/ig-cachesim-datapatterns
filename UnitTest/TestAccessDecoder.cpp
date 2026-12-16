#include "gtest/gtest.h"

#include "CacheSim/AccessDecoder.h"

extern "C"
{
#include "udis86/udis86.h"
}

#include <initializer_list>
#include <vector>

using namespace CacheSim;

namespace
{
  constexpr uint64_t kRip     = 0x0000000140001000ull;
  constexpr uint64_t kGsBase  = 0x000000A000000000ull;

  enum Reg { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI };

  uint64_t TestSegmentBase(SegmentBase segment)
  {
    return segment == kSegmentGs ? kGsBase : 0;
  }

  struct DecoderFixture : public ::testing::Test
  {
    uint64_t m_Gpr[16];
    DecodedInstruction m_Insn;
    std::vector<uint8_t> m_Code;

    void SetUp() override
    {
      // Distinct, line-aligned values make the expected addresses easy to read.
      for (int i = 0; i < 16; ++i)
        m_Gpr[i] = 0x10000000ull * (i + 1);
    }

    void Decode(std::initializer_list<uint8_t> bytes)
    {
      m_Code.assign(bytes);
      m_Code.resize(16, 0x90);

      ud_t ud;
      ud_init(&ud);
      ud_set_mode(&ud, 64);

      RegisterView regs;
      regs.m_Gpr = m_Gpr;
      regs.m_Rip = kRip;
      regs.m_SegmentBase = &TestSegmentBase;
      DecodeInstruction(m_Code.data(), m_Code.size(), &ud, regs, &m_Insn);
    }

    void ExpectAccess(uint32_t index, uint64_t addr, uint32_t size, MemAccessKind kind)
    {
      ASSERT_LT(index, m_Insn.m_AccessCount);
      EXPECT_EQ(addr, m_Insn.m_Accesses[index].m_Address) << "access " << index;
      EXPECT_EQ(size, m_Insn.m_Accesses[index].m_Size) << "access " << index;
      EXPECT_EQ(kind, m_Insn.m_Accesses[index].m_Kind) << "access " << index;
    }
  };
}

TEST_F(DecoderFixture, RipRelativeUsesNextInstruction)
{
  Decode({ 0x8B, 0x05, 0x10, 0x00, 0x00, 0x00 });          // mov eax, [rip+0x10]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  EXPECT_EQ(6u, m_Insn.m_Length);
  ExpectAccess(0, kRip + 6 + 0x10, 4, kMemRead);
}

TEST_F(DecoderFixture, ReadModifyWriteHasReadAndWrite)
{
  Decode({ 0x01, 0x08 });                                    // add [rax], ecx
  ASSERT_EQ(2u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 4, kMemRead);
  ExpectAccess(1, m_Gpr[RAX], 4, kMemWrite);
}

TEST_F(DecoderFixture, IncrementMemory)
{
  Decode({ 0xFF, 0x03 });                                    // inc dword [rbx]
  ASSERT_EQ(2u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RBX], 4, kMemRead);
  ExpectAccess(1, m_Gpr[RBX], 4, kMemWrite);
}

TEST_F(DecoderFixture, LockedExchangeAdd)
{
  Decode({ 0xF0, 0x0F, 0xC1, 0x01 });                        // lock xadd [rcx], eax
  ASSERT_EQ(2u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RCX], 4, kMemRead);
  ExpectAccess(1, m_Gpr[RCX], 4, kMemWrite);
}

TEST_F(DecoderFixture, Exchange64)
{
  Decode({ 0x48, 0x87, 0x02 });                              // xchg [rdx], rax
  ASSERT_EQ(2u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RDX], 8, kMemRead);
  ExpectAccess(1, m_Gpr[RDX], 8, kMemWrite);
}

TEST_F(DecoderFixture, Sse2MovsdLoadIsNotAStringOp)
{
  Decode({ 0xF2, 0x0F, 0x10, 0x00 });                        // movsd xmm0, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 8, kMemRead);
}

TEST_F(DecoderFixture, Sse2MovsdStore)
{
  Decode({ 0xF2, 0x0F, 0x11, 0x0F });                        // movsd [rdi], xmm1
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RDI], 8, kMemWrite);
}

TEST_F(DecoderFixture, StringMovsd)
{
  Decode({ 0xA5 });                                          // movsd (string)
  ASSERT_EQ(2u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RSI], 4, kMemRead);
  ExpectAccess(1, m_Gpr[RDI], 4, kMemWrite);
}

TEST_F(DecoderFixture, RepWithZeroCountHasNoAccess)
{
  m_Gpr[RCX] = 0;
  Decode({ 0xF3, 0xA4 });                                    // rep movsb
  EXPECT_EQ(0u, m_Insn.m_AccessCount);
}

TEST_F(DecoderFixture, RepMovsbOneIteration)
{
  m_Gpr[RCX] = 5;
  Decode({ 0xF3, 0xA4 });                                    // rep movsb
  ASSERT_EQ(2u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RSI], 1, kMemRead);
  ExpectAccess(1, m_Gpr[RDI], 1, kMemWrite);
}

TEST_F(DecoderFixture, ScasReadsRdi)
{
  Decode({ 0xAE });                                          // scasb
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RDI], 1, kMemRead);
}

TEST_F(DecoderFixture, CmpsReadsRsiAndRdi)
{
  Decode({ 0xA6 });                                          // cmpsb
  ASSERT_EQ(2u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RSI], 1, kMemRead);
  ExpectAccess(1, m_Gpr[RDI], 1, kMemRead);
}

TEST_F(DecoderFixture, PushWritesBelowRsp)
{
  Decode({ 0x53 });                                          // push rbx
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RSP] - 8, 8, kMemWrite);
}

TEST_F(DecoderFixture, PopReadsAtRsp)
{
  Decode({ 0x5B });                                          // pop rbx
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RSP], 8, kMemRead);
}

TEST_F(DecoderFixture, PushMemoryReadsOperand)
{
  Decode({ 0xFF, 0x30 });                                    // push qword [rax]
  ASSERT_EQ(2u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RSP] - 8, 8, kMemWrite);
  ExpectAccess(1, m_Gpr[RAX], 8, kMemRead);
}

TEST_F(DecoderFixture, CallWritesReturnAddress)
{
  Decode({ 0xE8, 0x00, 0x00, 0x00, 0x00 });                  // call rel32
  EXPECT_TRUE(m_Insn.m_Flags & kDecodeCall);
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RSP] - 8, 8, kMemWrite);
}

TEST_F(DecoderFixture, IndirectCallReadsPointer)
{
  Decode({ 0xFF, 0x50, 0x08 });                              // call [rax+8]
  EXPECT_TRUE(m_Insn.m_Flags & kDecodeCall);
  ASSERT_EQ(2u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RSP] - 8, 8, kMemWrite);
  ExpectAccess(1, m_Gpr[RAX] + 8, 8, kMemRead);
}

TEST_F(DecoderFixture, JumpIsFlagged)
{
  Decode({ 0xE9, 0x00, 0x01, 0x00, 0x00 });                  // jmp rel32
  EXPECT_TRUE(m_Insn.m_Flags & kDecodeJump);
  EXPECT_EQ(0u, m_Insn.m_AccessCount);

  Decode({ 0xFF, 0xE0 });                                    // jmp rax
  EXPECT_TRUE(m_Insn.m_Flags & kDecodeJump);
  EXPECT_EQ(0u, m_Insn.m_AccessCount);
}

TEST_F(DecoderFixture, IndirectJumpReadsPointer)
{
  Decode({ 0xFF, 0x25, 0x10, 0x00, 0x00, 0x00 });            // jmp [rip+10h]: an import thunk
  EXPECT_TRUE(m_Insn.m_Flags & kDecodeJump);
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, kRip + 6 + 0x10, 8, kMemRead);
}

TEST_F(DecoderFixture, ConditionalAndFarJumpsAreNotFlagged)
{
  Decode({ 0x0F, 0x85, 0x00, 0x01, 0x00, 0x00 });            // jne rel32
  EXPECT_FALSE(m_Insn.m_Flags & kDecodeJump);
  Decode({ 0x75, 0x10 });                                    // jne rel8
  EXPECT_FALSE(m_Insn.m_Flags & kDecodeJump);
  Decode({ 0xFF, 0x28 });                                    // jmp far [rax]
  EXPECT_FALSE(m_Insn.m_Flags & kDecodeJump);
}

TEST_F(DecoderFixture, ReturnReadsRsp)
{
  Decode({ 0xC3 });                                          // ret
  EXPECT_TRUE(m_Insn.m_Flags & kDecodeReturn);
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RSP], 8, kMemRead);
}

TEST_F(DecoderFixture, LeaveReadsRbp)
{
  Decode({ 0xC9 });                                          // leave
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RBP], 8, kMemRead);
}

TEST_F(DecoderFixture, MovntdqaIsALoad)
{
  Decode({ 0x66, 0x0F, 0x38, 0x2A, 0x00 });                  // movntdqa xmm0, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 16, kMemRead);
}

TEST_F(DecoderFixture, BitTestRegisterOffsetMovesTheWord)
{
  m_Gpr[RCX] = 100;                                          // bit 100 is in dword 3
  Decode({ 0x0F, 0xA3, 0x08 });                              // bt [rax], ecx
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX] + 12, 4, kMemRead);
}

TEST_F(DecoderFixture, BitTestNegativeOffset)
{
  m_Gpr[RCX] = 0xFFFFFFFFull;                                // ecx = -1: the dword before EA
  Decode({ 0x0F, 0xA3, 0x08 });                              // bt [rax], ecx
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX] - 4, 4, kMemRead);
}

TEST_F(DecoderFixture, BitTestAndSetWrites)
{
  m_Gpr[RCX] = 3;
  Decode({ 0x0F, 0xAB, 0x08 });                              // bts [rax], ecx
  ASSERT_EQ(2u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 4, kMemRead);
  ExpectAccess(1, m_Gpr[RAX], 4, kMemWrite);
}

TEST_F(DecoderFixture, LeaHasNoAccess)
{
  Decode({ 0x48, 0x8D, 0x43, 0x08 });                        // lea rax, [rbx+8]
  EXPECT_EQ(0u, m_Insn.m_AccessCount);
  EXPECT_EQ(0u, m_Insn.m_Flags);
}

TEST_F(DecoderFixture, PrefetchUsesNoBytes)
{
  Decode({ 0x0F, 0x18, 0x08 });                              // prefetcht0 [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 1, kMemPrefetch);
}

TEST_F(DecoderFixture, GsSegmentAddsTebBase)
{
  Decode({ 0x65, 0x48, 0x8B, 0x04, 0x25, 0x30, 0x00, 0x00, 0x00 });  // mov rax, gs:[0x30]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, kGsBase + 0x30, 8, kMemRead);
}

TEST_F(DecoderFixture, ScaledIndexWithDisplacement)
{
  Decode({ 0xC6, 0x44, 0x88, 0x10, 0x01 });                  // mov byte [rax+rcx*4+0x10], 1
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX] + m_Gpr[RCX] * 4 + 0x10, 1, kMemWrite);
}

TEST_F(DecoderFixture, AddressSizePrefixTruncates)
{
  m_Gpr[RCX] = 0x0000000100001000ull;
  Decode({ 0x67, 0x8B, 0x01 });                              // mov eax, [ecx]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, 0x1000, 4, kMemRead);
}

TEST_F(DecoderFixture, FxsaveWrites512Bytes)
{
  Decode({ 0x0F, 0xAE, 0x00 });                              // fxsave [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 512, kMemWrite);
}

TEST_F(DecoderFixture, CompareExchange16)
{
  Decode({ 0x48, 0x0F, 0xC7, 0x08 });                        // cmpxchg16b [rax]
  ASSERT_EQ(2u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 16, kMemRead);
  ExpectAccess(1, m_Gpr[RAX], 16, kMemWrite);
}

TEST_F(DecoderFixture, AvxLoad256)
{
  Decode({ 0xC5, 0xFC, 0x10, 0x00 });                        // vmovups ymm0, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 32, kMemRead);
}

TEST_F(DecoderFixture, NullAddressIsRejected)
{
  m_Gpr[RAX] = 0;
  Decode({ 0x8B, 0x00 });                                    // mov eax, [rax]
  EXPECT_EQ(0u, m_Insn.m_AccessCount);
  EXPECT_TRUE(m_Insn.m_Flags & kDecodeBadAddress);
}

TEST_F(DecoderFixture, InvalidInstructionIsFlagged)
{
  Decode({ 0x06 });                                          // push es: not valid in 64-bit mode
  EXPECT_TRUE(m_Insn.m_Flags & kDecodeInvalid);
  EXPECT_EQ(0u, m_Insn.m_AccessCount);
}

// ---- SIMD decoder ------------------------------------------------------------------------------

TEST_F(DecoderFixture, ScalarSingleLoadIsFourBytes)
{
  Decode({ 0xF3, 0x0F, 0x59, 0x00 });                        // mulss xmm0, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  EXPECT_EQ(4u, m_Insn.m_Length);
  ExpectAccess(0, m_Gpr[RAX], 4, kMemRead);
}

TEST_F(DecoderFixture, ScalarDoubleRipRelative)
{
  Decode({ 0xF2, 0x0F, 0x58, 0x05, 0x00, 0x01, 0x00, 0x00 }); // addsd xmm0, [rip+0x100]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  EXPECT_EQ(8u, m_Insn.m_Length);
  ExpectAccess(0, kRip + 8 + 0x100, 8, kMemRead);
}

TEST_F(DecoderFixture, MovdAndMovq)
{
  Decode({ 0x66, 0x0F, 0x6E, 0x00 });                        // movd xmm0, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 4, kMemRead);

  Decode({ 0x66, 0x48, 0x0F, 0x6E, 0x00 });                  // movq xmm0, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 8, kMemRead);

  Decode({ 0xF3, 0x0F, 0x7E, 0x00 });                        // movq xmm0, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 8, kMemRead);

  Decode({ 0x66, 0x0F, 0xD6, 0x00 });                        // movq [rax], xmm0
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 8, kMemWrite);
}

TEST_F(DecoderFixture, SsseShuffle)
{
  Decode({ 0x66, 0x0F, 0x38, 0x00, 0x0F });                  // pshufb xmm1, [rdi]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  EXPECT_EQ(5u, m_Insn.m_Length);
  ExpectAccess(0, m_Gpr[RDI], 16, kMemRead);
}

TEST_F(DecoderFixture, ExtractStoreWithImmediate)
{
  Decode({ 0x66, 0x0F, 0x3A, 0x16, 0x00, 0x01 });            // pextrd [rax], xmm0, 1
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  EXPECT_EQ(6u, m_Insn.m_Length);
  ExpectAccess(0, m_Gpr[RAX], 4, kMemWrite);
}

TEST_F(DecoderFixture, ConvertFromQword)
{
  Decode({ 0xF2, 0x48, 0x0F, 0x2A, 0x00 });                  // cvtsi2sd xmm0, qword [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 8, kMemRead);
}

TEST_F(DecoderFixture, PopcntMemory)
{
  Decode({ 0xF3, 0x0F, 0xB8, 0x00 });                        // popcnt eax, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 4, kMemRead);
}

TEST_F(DecoderFixture, MaskMoveStoresToRdi)
{
  Decode({ 0x66, 0x0F, 0xF7, 0xC1 });                        // maskmovdqu xmm0, xmm1
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RDI], 16, kMemWrite);
}

TEST_F(DecoderFixture, EmmsAndVzeroupperHaveNoModrm)
{
  Decode({ 0x0F, 0x77 });                                    // emms
  EXPECT_EQ(2u, m_Insn.m_Length);
  EXPECT_EQ(0u, m_Insn.m_AccessCount);

  Decode({ 0xC5, 0xF8, 0x77 });                              // vzeroupper
  EXPECT_EQ(3u, m_Insn.m_Length);
  EXPECT_EQ(0u, m_Insn.m_AccessCount);
}

TEST_F(DecoderFixture, VexScalarDouble)
{
  Decode({ 0xC5, 0xFB, 0x58, 0x00 });                        // vaddsd xmm0, xmm0, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 8, kMemRead);
}

TEST_F(DecoderFixture, VexLoadWithSib)
{
  Decode({ 0xC5, 0xFC, 0x10, 0x44, 0xC8, 0x40 });            // vmovups ymm0, [rax+rcx*8+0x40]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  EXPECT_EQ(6u, m_Insn.m_Length);
  ExpectAccess(0, m_Gpr[RAX] + m_Gpr[RCX] * 8 + 0x40, 32, kMemRead);
}

TEST_F(DecoderFixture, Broadcasts)
{
  Decode({ 0xC4, 0xE2, 0x7D, 0x18, 0x00 });                  // vbroadcastss ymm0, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 4, kMemRead);

  Decode({ 0xC4, 0xE2, 0x7D, 0x58, 0x00 });                  // vpbroadcastd ymm0, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 4, kMemRead);
}

TEST_F(DecoderFixture, FmaScalarUsesW)
{
  Decode({ 0xC4, 0xE2, 0x71, 0xB9, 0x00 });                  // vfmadd231ss xmm0, xmm1, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 4, kMemRead);

  Decode({ 0xC4, 0xE2, 0xF1, 0xB9, 0x00 });                  // vfmadd231sd xmm0, xmm1, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 8, kMemRead);
}

TEST_F(DecoderFixture, ZeroExtendQuarter)
{
  Decode({ 0xC4, 0xE2, 0x7D, 0x31, 0x00 });                  // vpmovzxbd ymm0, [rax]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 8, kMemRead);
}

TEST_F(DecoderFixture, Bmi2Shift)
{
  Decode({ 0xC4, 0xE2, 0x71, 0xF7, 0x00 });                  // shlx eax, [rax], ecx
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RAX], 4, kMemRead);
}

TEST_F(DecoderFixture, GatherIsNotSimulated)
{
  Decode({ 0xC4, 0xE2, 0x7D, 0x92, 0x04, 0x88 });            // vgatherdps ymm0, [rax+ymm1*4], ymm0
  EXPECT_EQ(0u, m_Insn.m_AccessCount);
  EXPECT_TRUE(m_Insn.m_Flags & kDecodeUnknownSize);
}

TEST_F(DecoderFixture, EvexIsInvalid)
{
  Decode({ 0x62, 0xF1, 0x7C, 0x48, 0x10, 0x00 });            // vmovups zmm0, [rax]
  EXPECT_TRUE(m_Insn.m_Flags & kDecodeInvalid);
  EXPECT_EQ(0u, m_Insn.m_AccessCount);
}

TEST_F(DecoderFixture, PackedSingleStore)
{
  Decode({ 0x0F, 0x29, 0x41, 0x10 });                        // movaps [rcx+0x10], xmm0
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RCX] + 0x10, 16, kMemWrite);
}

TEST_F(DecoderFixture, NonSimdZeroFMapGoesToUdis86)
{
  Decode({ 0x0F, 0xB6, 0x01 });                              // movzx eax, byte [rcx]
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, m_Gpr[RCX], 1, kMemRead);
}

TEST_F(DecoderFixture, WaitHintHasNoAccess)
{
  Decode({ 0x0F, 0x01, 0xFA });                              // monitorx
  EXPECT_FALSE(m_Insn.m_Flags & kDecodeInvalid);
  EXPECT_EQ(3u, m_Insn.m_Length);
  EXPECT_EQ(0u, m_Insn.m_AccessCount);
}

TEST_F(DecoderFixture, ShadowStackReadHasNoAccess)
{
  Decode({ 0xF3, 0x49, 0x0F, 0x1E, 0xCA });                  // rdsspq r10
  EXPECT_FALSE(m_Insn.m_Flags & kDecodeInvalid);
  EXPECT_EQ(5u, m_Insn.m_Length);
  EXPECT_EQ(0u, m_Insn.m_AccessCount);
}

TEST_F(DecoderFixture, HintNopWithMemoryOperandHasNoAccess)
{
  Decode({ 0x0F, 0x1F, 0x44, 0x00, 0x00 });                  // nop dword [rax+rax+0]
  EXPECT_FALSE(m_Insn.m_Flags & kDecodeInvalid);
  EXPECT_EQ(5u, m_Insn.m_Length);
  EXPECT_EQ(0u, m_Insn.m_AccessCount);
}

TEST_F(DecoderFixture, ClzeroWritesTheWholeLine)
{
  m_Gpr[RAX] = 0x10000047;
  Decode({ 0x0F, 0x01, 0xFC });                              // clzero
  ASSERT_EQ(1u, m_Insn.m_AccessCount);
  ExpectAccess(0, 0x10000040, 64, kMemWrite);
}

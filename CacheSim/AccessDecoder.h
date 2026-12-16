#pragma once

#include <stddef.h>
#include <stdint.h>

struct ud;

/// Converts one decoded x86-64 instruction into the list of data memory accesses that it makes.
/// The decoder is pure: it reads only the instruction and a register snapshot, so tests can call it.
namespace CacheSim
{
  enum MemAccessKind : uint8_t
  {
    kMemRead      = 0,
    kMemWrite     = 1,
    kMemPrefetch  = 2,    ///< Prefetch hint: loads the line but uses no bytes.
  };

  struct MemAccess
  {
    uint64_t      m_Address;
    uint32_t      m_Size;     ///< Bytes. A prefetch uses 1.
    MemAccessKind m_Kind;
  };

  enum SegmentBase : int
  {
    kSegmentFs = 0,
    kSegmentGs = 1,
  };

  /// Register state of the thread before the instruction executes.
  struct RegisterView
  {
    /// 16 general purpose registers in hardware encoding order:
    /// RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8 ... R15.
    const uint64_t* m_Gpr = nullptr;
    /// Address of the instruction.
    uint64_t        m_Rip = 0;
    /// Returns the FS or GS base of the thread. Called only for instructions with a segment prefix.
    uint64_t      (*m_SegmentBase)(SegmentBase segment) = nullptr;
  };

  enum DecodeFlags : uint32_t
  {
    kDecodeCall             = 1u << 0,  ///< Near call. The return address goes to RSP - 8.
    kDecodeReturn           = 1u << 1,  ///< Near return.
    kDecodeInvalid          = 1u << 2,  ///< The decoder does not know the instruction. The access list is empty.
    kDecodePause            = 1u << 3,  ///< PAUSE (spin-wait hint).
    kDecodeUnknownSize      = 1u << 4,  ///< A memory operand has no known size. It is not in the list.
    kDecodeBadAddress       = 1u << 5,  ///< An address is zero or outside user space. It is not in the list.
    kDecodeTooManyAccesses  = 1u << 6,  ///< More accesses than kMaxDecodedAccesses. The rest are not in the list.
    kDecodeJump             = 1u << 7,  ///< Unconditional near JMP. It can be a tail call: see CallTracker::AfterJump.
  };

  enum { kMaxDecodedAccesses = 8 };

  struct DecodedInstruction
  {
    MemAccess m_Accesses[kMaxDecodedAccesses];
    uint32_t  m_AccessCount = 0;
    uint32_t  m_Flags = 0;
    uint32_t  m_Length = 0;
  };

  /// Sets the size in bytes of the XSAVE area for the XSAVE/XRSTOR family. The default is 576
  /// (legacy area and header). The platform layer sets the real value from CPUID leaf 0xD.
  void SetXsaveAreaSize(uint32_t size);

  /// Fills `out` with the data accesses of the instruction in `ud` (after ud_disassemble).
  /// Instruction fetch is not included.
  void DecodeMemoryAccesses(const struct ud* ud, const RegisterView& regs, DecodedInstruction* out);

  /// Decodes the instruction at `code` (the bytes at regs.m_Rip) and fills `out`.
  /// SIMD and VEX instructions go to the SIMD decoder, all others to udis86 through `ud`.
  void DecodeInstruction(const uint8_t* code, size_t code_size, struct ud* ud, const RegisterView& regs, DecodedInstruction* out);
}

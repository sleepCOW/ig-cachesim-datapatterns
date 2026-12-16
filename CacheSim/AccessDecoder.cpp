#include "CacheSim/AccessDecoder.h"
#include "CacheSim/SimdDecoder.h"

extern "C"
{
#include "udis86/udis86.h"
}

namespace CacheSim
{
  namespace
  {
    uint32_t s_XsaveAreaSize = 576;

    /// Highest canonical user-mode address on x86-64 Windows and Linux.
    constexpr uint64_t kMaxUserAddress = 0x00007FFFFFFFFFFFull;

    enum GprIndex
    {
      kRax = 0, kRcx = 1, kRdx = 2, kRbx = 3, kRsp = 4, kRbp = 5, kRsi = 6, kRdi = 7,
    };

    uint64_t RegisterValue(const RegisterView& regs, ud_type reg)
    {
      if (reg >= UD_R_RAX && reg <= UD_R_R15)
        return regs.m_Gpr[reg - UD_R_RAX];
      if (reg >= UD_R_EAX && reg <= UD_R_R15D)
        return uint32_t(regs.m_Gpr[reg - UD_R_EAX]);
      if (reg >= UD_R_AX && reg <= UD_R_R15W)
        return uint16_t(regs.m_Gpr[reg - UD_R_AX]);
      if (reg >= UD_R_AL && reg <= UD_R_R15B)
      {
        // Order: AL CL DL BL, AH CH DH BH, SPL BPL SIL DIL, R8B ... R15B.
        const int i = reg - UD_R_AL;
        if (i < 4)
          return uint8_t(regs.m_Gpr[i]);
        if (i < 8)
          return uint8_t(regs.m_Gpr[i - 4] >> 8);
        return uint8_t(regs.m_Gpr[i - 4]);
      }
      return 0;
    }

    /// Sign-extended value: BT-family bit offsets in a register are signed.
    int64_t SignedRegisterValue(const RegisterView& regs, ud_type reg)
    {
      if (reg >= UD_R_RAX && reg <= UD_R_R15)
        return int64_t(regs.m_Gpr[reg - UD_R_RAX]);
      if (reg >= UD_R_EAX && reg <= UD_R_R15D)
        return int32_t(regs.m_Gpr[reg - UD_R_EAX]);
      if (reg >= UD_R_AX && reg <= UD_R_R15W)
        return int16_t(regs.m_Gpr[reg - UD_R_AX]);
      return 0;
    }

    uint64_t SegmentOffset(const ud_t* ud, const RegisterView& regs, bool* ok)
    {
      *ok = true;
      if (ud->pfx_seg == UD_R_FS || ud->pfx_seg == UD_R_GS)
      {
        const uint64_t base = regs.m_SegmentBase ? regs.m_SegmentBase(ud->pfx_seg == UD_R_FS ? kSegmentFs : kSegmentGs) : 0;
        *ok = base != 0;
        return base;
      }
      return 0;
    }

    uint64_t EffectiveAddress(const ud_t* ud, const ud_operand_t& op, const RegisterView& regs, bool* ok)
    {
      uint64_t addr = 0;
      switch (op.offset)
      {
      case 8:  addr = uint64_t(int64_t(op.lval.sbyte)); break;
      case 16: addr = uint64_t(int64_t(op.lval.sword)); break;
      case 32: addr = uint64_t(int64_t(op.lval.sdword)); break;
      case 64: addr = op.lval.uqword; break;
      }

      if (op.base == UD_R_RIP)
      {
        // RIP-relative addresses count from the end of the instruction.
        addr += regs.m_Rip + ud_insn_len(ud);
      }
      else if (op.base != UD_NONE)
      {
        addr += RegisterValue(regs, op.base);
      }

      if (op.index != UD_NONE)
      {
        addr += RegisterValue(regs, op.index) * (op.scale ? op.scale : 1);
      }

      if (ud->adr_mode == 32)
      {
        addr &= 0xFFFFFFFFull;
      }

      return addr + SegmentOffset(ud, regs, ok);
    }

    struct Emitter
    {
      DecodedInstruction* m_Out;

      void Add(uint64_t addr, uint32_t size, MemAccessKind kind, bool address_ok = true)
      {
        if (size == 0)
        {
          m_Out->m_Flags |= kDecodeUnknownSize;
          return;
        }
        if (!address_ok || addr == 0 || addr > kMaxUserAddress)
        {
          m_Out->m_Flags |= kDecodeBadAddress;
          return;
        }
        if (m_Out->m_AccessCount == kMaxDecodedAccesses)
        {
          m_Out->m_Flags |= kDecodeTooManyAccesses;
          return;
        }
        MemAccess& a = m_Out->m_Accesses[m_Out->m_AccessCount++];
        a.m_Address = addr;
        a.m_Size = size;
        a.m_Kind = kind;
      }
    };

    struct StringOp
    {
      uint32_t m_Size;
      bool     m_ReadRsi;
      bool     m_ReadRdi;
      bool     m_WriteRdi;
    };

    /// Implicit operands of the string instructions. Returns false for other mnemonics.
    bool GetStringOp(ud_mnemonic_code m, StringOp* op)
    {
      switch (m)
      {
      case UD_Ilodsb: *op = { 1, true,  false, false }; return true;
      case UD_Ilodsw: *op = { 2, true,  false, false }; return true;
      case UD_Ilodsd: *op = { 4, true,  false, false }; return true;
      case UD_Ilodsq: *op = { 8, true,  false, false }; return true;
      case UD_Istosb: *op = { 1, false, false, true  }; return true;
      case UD_Istosw: *op = { 2, false, false, true  }; return true;
      case UD_Istosd: *op = { 4, false, false, true  }; return true;
      case UD_Istosq: *op = { 8, false, false, true  }; return true;
      case UD_Imovsb: *op = { 1, true,  false, true  }; return true;
      case UD_Imovsw: *op = { 2, true,  false, true  }; return true;
      case UD_Imovsd: *op = { 4, true,  false, true  }; return true;
      case UD_Imovsq: *op = { 8, true,  false, true  }; return true;
      case UD_Iscasb: *op = { 1, false, true,  false }; return true;
      case UD_Iscasw: *op = { 2, false, true,  false }; return true;
      case UD_Iscasd: *op = { 4, false, true,  false }; return true;
      case UD_Iscasq: *op = { 8, false, true,  false }; return true;
      case UD_Icmpsb: *op = { 1, true,  true,  false }; return true;
      case UD_Icmpsw: *op = { 2, true,  true,  false }; return true;
      case UD_Icmpsd: *op = { 4, true,  true,  false }; return true;
      case UD_Icmpsq: *op = { 8, true,  true,  false }; return true;
      case UD_Iinsb:  *op = { 1, false, false, true  }; return true;
      case UD_Iinsw:  *op = { 2, false, false, true  }; return true;
      case UD_Iinsd:  *op = { 4, false, false, true  }; return true;
      case UD_Ioutsb: *op = { 1, true,  false, false }; return true;
      case UD_Ioutsw: *op = { 2, true,  false, false }; return true;
      case UD_Ioutsd: *op = { 4, true,  false, false }; return true;
      default: return false;
      }
    }

    const ud_operand_t* FindMemoryOperand(const ud_t* ud)
    {
      for (int i = 0; i < 4 && ud->operand[i].type != UD_NONE; ++i)
      {
        if (ud->operand[i].type == UD_OP_MEM)
          return &ud->operand[i];
      }
      return nullptr;
    }

    uint32_t LargestRegisterBytes(const ud_t* ud)
    {
      uint32_t bits = 0;
      for (int i = 0; i < 4 && ud->operand[i].type != UD_NONE; ++i)
      {
        if (ud->operand[i].type == UD_OP_REG && ud->operand[i].size > bits)
          bits = ud->operand[i].size;
      }
      return bits / 8;
    }
  }

  void SetXsaveAreaSize(uint32_t size)
  {
    if (size)
      s_XsaveAreaSize = size;
  }

  void DecodeMemoryAccesses(const ud_t* ud, const RegisterView& regs, DecodedInstruction* out)
  {
    out->m_AccessCount = 0;
    out->m_Flags = 0;
    out->m_Length = ud_insn_len(ud);

    if (out->m_Length == 0 || ud->mnemonic == UD_Iinvalid)
    {
      out->m_Flags |= kDecodeInvalid;
      return;
    }

    Emitter emit{ out };
    const uint64_t* gpr = regs.m_Gpr;
    const uint64_t rsp = gpr[kRsp];
    // In 64-bit mode PUSH and POP move 8 bytes, or 2 bytes with an operand-size prefix.
    const uint32_t stack_slot = ud->pfx_opr ? 2 : 8;

    // String instructions: only the forms without explicit operands. SSE2 MOVSD and CMPSD
    // use the same mnemonics but have explicit operands, so they go to the operand loop.
    StringOp string_op;
    if (ud->operand[0].type == UD_NONE && GetStringOp(ud->mnemonic, &string_op))
    {
      const bool repeated = ud->pfx_rep || ud->pfx_repe || ud->pfx_repne;
      if (repeated && gpr[kRcx] == 0)
        return; // Zero iterations: no access.

      bool seg_ok = true;
      const uint64_t source = gpr[kRsi] + SegmentOffset(ud, regs, &seg_ok);
      if (string_op.m_ReadRsi)
        emit.Add(source, string_op.m_Size, kMemRead, seg_ok);
      if (string_op.m_ReadRdi)
        emit.Add(gpr[kRdi], string_op.m_Size, kMemRead);
      if (string_op.m_WriteRdi)
        emit.Add(gpr[kRdi], string_op.m_Size, kMemWrite);
      return;
    }

    switch (ud->mnemonic)
    {
    case UD_Ipush:
      emit.Add(rsp - stack_slot, stack_slot, kMemWrite);
      break; // PUSH [mem] also reads its operand: see the operand loop.

    case UD_Ipop:
      emit.Add(rsp, stack_slot, kMemRead);
      break; // POP [mem] also writes its operand: see the operand loop.

    case UD_Ipushfq:
      emit.Add(rsp - stack_slot, stack_slot, kMemWrite);
      return;

    case UD_Ipopfq:
      emit.Add(rsp, stack_slot, kMemRead);
      return;

    case UD_Icall:
      out->m_Flags |= kDecodeCall;
      emit.Add(rsp - 8, 8, kMemWrite);
      break; // CALL [mem] also reads the target pointer: see the operand loop.

    case UD_Iret:
      out->m_Flags |= kDecodeReturn;
      emit.Add(rsp, 8, kMemRead);
      return;

    case UD_Ijmp:
      // A far jump changes CS: it is never a tail call.
      if (!ud->br_far)
        out->m_Flags |= kDecodeJump;
      break; // JMP [mem] also reads the target pointer: see the operand loop.

    case UD_Ileave:
      // MOV RSP, RBP then POP RBP.
      emit.Add(gpr[kRbp], 8, kMemRead);
      return;

    case UD_Ienter:
      emit.Add(rsp - 8, 8, kMemWrite);
      return;

    case UD_Ipause:
      out->m_Flags |= kDecodePause;
      return;

    case UD_Ilea:
    case UD_Inop:
    case UD_Iclflush:
      // Memory operand syntax, but no data access.
      return;

    case UD_Iprefetch:
    case UD_Iprefetchnta:
    case UD_Iprefetcht0:
    case UD_Iprefetcht1:
    case UD_Iprefetcht2:
      if (const ud_operand_t* op = FindMemoryOperand(ud))
      {
        bool ok;
        const uint64_t ea = EffectiveAddress(ud, *op, regs, &ok);
        emit.Add(ea, 1, kMemPrefetch, ok);
      }
      return;

    case UD_Ifxsave:
    case UD_Ifxrstor:
    case UD_Ixsave:
    case UD_Ixrstor:
      if (const ud_operand_t* op = FindMemoryOperand(ud))
      {
        bool ok;
        const uint64_t ea = EffectiveAddress(ud, *op, regs, &ok);
        const bool is_fx = ud->mnemonic == UD_Ifxsave || ud->mnemonic == UD_Ifxrstor;
        const bool is_save = ud->mnemonic == UD_Ifxsave || ud->mnemonic == UD_Ixsave;
        emit.Add(ea, is_fx ? 512 : s_XsaveAreaSize, is_save ? kMemWrite : kMemRead, ok);
      }
      return;

    case UD_Icmpxchg8b:
    case UD_Icmpxchg16b:
      if (const ud_operand_t* op = FindMemoryOperand(ud))
      {
        bool ok;
        const uint64_t ea = EffectiveAddress(ud, *op, regs, &ok);
        const uint32_t size = ud->mnemonic == UD_Icmpxchg16b ? 16 : 8;
        emit.Add(ea, size, kMemRead, ok);
        emit.Add(ea, size, kMemWrite, ok);
      }
      return;

    case UD_Ixlatb:
      emit.Add(gpr[kRbx] + (gpr[kRax] & 0xFF), 1, kMemRead);
      return;

    case UD_Imaskmovdqu:
      emit.Add(gpr[kRdi], 16, kMemWrite);
      return;

    case UD_Ivmaskmovps:
    case UD_Ivmaskmovpd:
      if (const ud_operand_t* op = FindMemoryOperand(ud))
      {
        bool ok;
        const uint64_t ea = EffectiveAddress(ud, *op, regs, &ok);
        // The mask selects the elements. All bytes of the vector count as accessed.
        const bool is_store = &ud->operand[0] == op;
        emit.Add(ea, LargestRegisterBytes(ud), is_store ? kMemWrite : kMemRead, ok);
      }
      return;

    case UD_Ibt:
    case UD_Ibts:
    case UD_Ibtr:
    case UD_Ibtc:
      if (ud->operand[0].type == UD_OP_MEM && ud->operand[1].type == UD_OP_REG)
      {
        // With a register bit offset, the bit can be outside the addressed word:
        // the CPU accesses the word at EA + (offset / width) * width bytes.
        const ud_operand_t& op = ud->operand[0];
        bool ok;
        const uint64_t ea = EffectiveAddress(ud, op, regs, &ok);
        const int64_t width_bits = op.size ? op.size : 32;
        const int64_t bit_offset = SignedRegisterValue(regs, ud->operand[1].base);
        const int64_t word_index = bit_offset >= 0 ? bit_offset / width_bits : -((-bit_offset + width_bits - 1) / width_bits);
        const uint64_t word_ea = ea + uint64_t(word_index * (width_bits / 8));
        const uint32_t size = uint32_t(width_bits / 8);
        emit.Add(word_ea, size, kMemRead, ok);
        if (ud->mnemonic != UD_Ibt)
          emit.Add(word_ea, size, kMemWrite, ok);
        return;
      }
      break;

    default:
      break;
    }

    for (int i = 0; i < 4 && ud->operand[i].type != UD_NONE; ++i)
    {
      const ud_operand_t& op = ud->operand[i];
      if (op.type != UD_OP_MEM)
        continue;

      bool ok;
      const uint64_t ea = EffectiveAddress(ud, op, regs, &ok);
      const uint32_t size = op.size / 8;

      // Read-modify-write operands (ADD [m], INC [m], XCHG, LOCK XADD ...) have both flags.
      if (op.access & UD_OP_ACCESS_READ)
        emit.Add(ea, size, kMemRead, ok);
      if (op.access & UD_OP_ACCESS_WRITE)
        emit.Add(ea, size, kMemWrite, ok);
    }
  }

  void DecodeInstruction(const uint8_t* code, size_t code_size, ud_t* ud, const RegisterView& regs, DecodedInstruction* out)
  {
    if (DecodeSimdInstruction(code, code_size, regs, out))
      return;

    ud_set_input_buffer(ud, code, code_size);
    ud_set_pc(ud, regs.m_Rip);
    ud_disassemble(ud);
    DecodeMemoryAccesses(ud, regs, out);
  }
}

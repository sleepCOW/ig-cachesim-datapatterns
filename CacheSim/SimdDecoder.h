#pragma once

#include <stddef.h>
#include <stdint.h>

namespace CacheSim
{
  struct RegisterView;
  struct DecodedInstruction;

  /// Decodes the memory operand of SIMD instructions and of the VEX-encoded general purpose
  /// instructions (BMI1/BMI2) from the raw bytes.
  ///
  /// The bundled udis86 tables have no entries for the 66 and F2 mandatory-prefix forms of the
  /// legacy SSE instructions, and they give wrong memory sizes for many scalar forms. This decoder
  /// has its own table of memory sizes for the 0F, 0F38 and 0F3A opcode maps.
  ///
  /// Returns true when it knows the instruction. Then `out` holds the length and the accesses.
  /// Returns false for all other instructions: decode them with udis86.
  bool DecodeSimdInstruction(const uint8_t* code, size_t code_size, const RegisterView& regs, DecodedInstruction* out);
}

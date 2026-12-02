#include "CacheSim/SimdDecoder.h"
#include "CacheSim/AccessDecoder.h"

namespace CacheSim
{
  namespace
  {
    /// Memory operand size rules. "Vector" sizes depend on VEX.L (legacy SSE has L = 0).
    enum SimdSize : uint8_t
    {
      kSzNone,      ///< Register-only instruction: no memory operand.
      kSzVec,       ///< 16 bytes, 32 with VEX.L.
      kSzHalf,      ///< 8 bytes, 16 with VEX.L (for example CVTPS2PD, PMOVZXBW).
      kSzQuarter,   ///< 4 bytes, 8 with VEX.L (PMOVZXBD).
      kSzEighth,    ///< 2 bytes, 4 with VEX.L (PMOVZXBQ).
      kSzDup,       ///< MOVDDUP: 8 bytes, 32 with VEX.L.
      kSz1,
      kSz2,
      kSz4,
      kSz8,
      kSz16,
      kSzW48,       ///< 4 bytes, 8 with REX.W or VEX.W.
      kSzOpSize,    ///< General purpose operand size: 2 with a 66 prefix, 8 with REX.W, else 4.
    };

    enum SimdFlags : uint8_t
    {
      kSimdImm8         = 1 << 0,   ///< One immediate byte after the operands.
      kSimdStore        = 1 << 1,   ///< The memory operand is the destination.
      kSimdNoModrm      = 1 << 2,   ///< No ModRM byte (EMMS, VZEROUPPER).
      kSimdPrefetch     = 1 << 3,   ///< Prefetch hint.
      kSimdMaskStoreRdi = 1 << 4,   ///< MASKMOVQ / MASKMOVDQU: implicit store to [RDI].
      kSimdGather       = 1 << 5,   ///< VSIB addressing: the element addresses are in a vector register.
      kSimdScalarW      = 1 << 6,   ///< FMA scalar forms: 4 bytes with W0, 8 bytes with W1.
    };

    enum PrefixMask : uint8_t
    {
      N   = 1 << 0,   ///< No mandatory prefix.
      P66 = 1 << 1,
      F3  = 1 << 2,
      F2  = 1 << 3,
    };

    struct SimdEntry
    {
      uint8_t m_Map;      ///< 1 = 0F, 2 = 0F38, 3 = 0F3A.
      uint8_t m_First;    ///< First opcode of the range.
      uint8_t m_Last;     ///< Last opcode of the range.
      uint8_t m_Prefixes;
      uint8_t m_Size;
      uint8_t m_Flags;
    };

    // clang-format off
    const SimdEntry kSimdTable[] =
    {
      // ---- 0F map --------------------------------------------------------------------------
      { 1, 0x0D, 0x0D, N | P66,      kSz1,      kSimdPrefetch },            // PREFETCH / PREFETCHW
      { 1, 0x10, 0x10, N | P66,      kSzVec,    0 },                        // MOVUPS/PD load
      { 1, 0x10, 0x10, F3,           kSz4,      0 },                        // MOVSS load
      { 1, 0x10, 0x10, F2,           kSz8,      0 },                        // MOVSD load
      { 1, 0x11, 0x11, N | P66,      kSzVec,    kSimdStore },
      { 1, 0x11, 0x11, F3,           kSz4,      kSimdStore },
      { 1, 0x11, 0x11, F2,           kSz8,      kSimdStore },
      { 1, 0x12, 0x12, N | P66,      kSz8,      0 },                        // MOVLPS/PD (MOVHLPS: reg)
      { 1, 0x12, 0x12, F3,           kSzVec,    0 },                        // MOVSLDUP
      { 1, 0x12, 0x12, F2,           kSzDup,    0 },                        // MOVDDUP
      { 1, 0x13, 0x13, N | P66,      kSz8,      kSimdStore },
      { 1, 0x14, 0x15, N | P66,      kSzVec,    0 },                        // UNPCKLPS/PD, UNPCKHPS/PD
      { 1, 0x16, 0x16, N | P66,      kSz8,      0 },                        // MOVHPS/PD (MOVLHPS: reg)
      { 1, 0x16, 0x16, F3,           kSzVec,    0 },                        // MOVSHDUP
      { 1, 0x17, 0x17, N | P66,      kSz8,      kSimdStore },
      { 1, 0x19, 0x19, N | P66 | F3 | F2, kSzNone, 0 },                    // Hint NOP
      { 1, 0x1C, 0x1F, N | P66 | F3 | F2, kSzNone, 0 },                    // Hint NOPs: CLDEMOTE, ENDBR64, RDSSP, NOP r/m
      { 1, 0x28, 0x28, N | P66,      kSzVec,    0 },                        // MOVAPS/PD load
      { 1, 0x29, 0x29, N | P66,      kSzVec,    kSimdStore },
      { 1, 0x2A, 0x2A, N | P66,      kSz8,      0 },                        // CVTPI2PS/PD (MMX source)
      { 1, 0x2A, 0x2A, F3 | F2,      kSzW48,    0 },                        // CVTSI2SS/SD
      { 1, 0x2B, 0x2B, N | P66,      kSzVec,    kSimdStore },               // MOVNTPS/PD
      { 1, 0x2C, 0x2D, N,            kSz8,      0 },                        // CVT(T)PS2PI
      { 1, 0x2C, 0x2D, P66,          kSz16,     0 },                        // CVT(T)PD2PI
      { 1, 0x2C, 0x2D, F3,           kSz4,      0 },                        // CVT(T)SS2SI
      { 1, 0x2C, 0x2D, F2,           kSz8,      0 },                        // CVT(T)SD2SI
      { 1, 0x2E, 0x2F, N,            kSz4,      0 },                        // (U)COMISS
      { 1, 0x2E, 0x2F, P66,          kSz8,      0 },                        // (U)COMISD
      { 1, 0x50, 0x50, N | P66,      kSzNone,   0 },                        // MOVMSKPS/PD
      { 1, 0x51, 0x51, N | P66,      kSzVec,    0 },                        // SQRTPS/PD
      { 1, 0x51, 0x51, F3,           kSz4,      0 },
      { 1, 0x51, 0x51, F2,           kSz8,      0 },
      { 1, 0x52, 0x53, N,            kSzVec,    0 },                        // RSQRTPS, RCPPS
      { 1, 0x52, 0x53, F3,           kSz4,      0 },
      { 1, 0x54, 0x57, N | P66,      kSzVec,    0 },                        // AND/ANDN/OR/XOR PS/PD
      { 1, 0x58, 0x59, N | P66,      kSzVec,    0 },                        // ADD, MUL
      { 1, 0x58, 0x59, F3,           kSz4,      0 },
      { 1, 0x58, 0x59, F2,           kSz8,      0 },
      { 1, 0x5A, 0x5A, N,            kSzHalf,   0 },                        // CVTPS2PD
      { 1, 0x5A, 0x5A, P66,          kSzVec,    0 },                        // CVTPD2PS
      { 1, 0x5A, 0x5A, F3,           kSz4,      0 },                        // CVTSS2SD
      { 1, 0x5A, 0x5A, F2,           kSz8,      0 },                        // CVTSD2SS
      { 1, 0x5B, 0x5B, N | P66 | F3, kSzVec,    0 },                        // CVTDQ2PS, CVTPS2DQ, CVTTPS2DQ
      { 1, 0x5C, 0x5F, N | P66,      kSzVec,    0 },                        // SUB, MIN, DIV, MAX
      { 1, 0x5C, 0x5F, F3,           kSz4,      0 },
      { 1, 0x5C, 0x5F, F2,           kSz8,      0 },
      { 1, 0x60, 0x62, N,            kSz4,      0 },                        // PUNPCKL* (MMX: m32)
      { 1, 0x60, 0x62, P66,          kSzVec,    0 },
      { 1, 0x63, 0x6B, N,            kSz8,      0 },                        // PACK*, PCMPGT*, PUNPCKH* (MMX)
      { 1, 0x63, 0x6B, P66,          kSzVec,    0 },
      { 1, 0x6C, 0x6D, P66,          kSzVec,    0 },                        // PUNPCKLQDQ, PUNPCKHQDQ
      { 1, 0x6E, 0x6E, N | P66,      kSzW48,    0 },                        // MOVD/MOVQ from r/m
      { 1, 0x6F, 0x6F, N,            kSz8,      0 },                        // MOVQ mm, m64
      { 1, 0x6F, 0x6F, P66 | F3,     kSzVec,    0 },                        // MOVDQA, MOVDQU load
      { 1, 0x70, 0x70, N,            kSz8,      kSimdImm8 },                // PSHUFW
      { 1, 0x70, 0x70, P66 | F3 | F2,kSzVec,    kSimdImm8 },                // PSHUFD, PSHUFHW, PSHUFLW
      { 1, 0x71, 0x73, N | P66,      kSzNone,   kSimdImm8 },                // Shift by immediate (reg only)
      { 1, 0x74, 0x76, N,            kSz8,      0 },                        // PCMPEQ* (MMX)
      { 1, 0x74, 0x76, P66,          kSzVec,    0 },
      { 1, 0x77, 0x77, N,            kSzNone,   kSimdNoModrm },             // EMMS, VZEROUPPER, VZEROALL
      { 1, 0x7C, 0x7D, P66 | F2,     kSzVec,    0 },                        // HADD, HSUB
      { 1, 0x7E, 0x7E, N | P66,      kSzW48,    kSimdStore },               // MOVD/MOVQ to r/m
      { 1, 0x7E, 0x7E, F3,           kSz8,      0 },                        // MOVQ xmm, m64
      { 1, 0x7F, 0x7F, N,            kSz8,      kSimdStore },               // MOVQ m64, mm
      { 1, 0x7F, 0x7F, P66 | F3,     kSzVec,    kSimdStore },               // MOVDQA, MOVDQU store
      { 1, 0xB8, 0xB8, F3,           kSzOpSize, 0 },                        // POPCNT
      { 1, 0xBC, 0xBD, F3,           kSzOpSize, 0 },                        // TZCNT, LZCNT
      { 1, 0xC2, 0xC2, N | P66,      kSzVec,    kSimdImm8 },                // CMPPS/PD
      { 1, 0xC2, 0xC2, F3,           kSz4,      kSimdImm8 },
      { 1, 0xC2, 0xC2, F2,           kSz8,      kSimdImm8 },
      { 1, 0xC3, 0xC3, N,            kSzW48,    kSimdStore },               // MOVNTI
      { 1, 0xC4, 0xC4, N | P66,      kSz2,      kSimdImm8 },                // PINSRW
      { 1, 0xC5, 0xC5, N | P66,      kSzNone,   kSimdImm8 },                // PEXTRW (reg)
      { 1, 0xC6, 0xC6, N | P66,      kSzVec,    kSimdImm8 },                // SHUFPS/PD
      { 1, 0xD0, 0xD0, P66 | F2,     kSzVec,    0 },                        // ADDSUBPD/PS
      { 1, 0xD1, 0xD5, N,            kSz8,      0 },
      { 1, 0xD1, 0xD5, P66,          kSzVec,    0 },
      { 1, 0xD6, 0xD6, P66,          kSz8,      kSimdStore },               // MOVQ m64, xmm
      { 1, 0xD6, 0xD6, F3 | F2,      kSzNone,   0 },                        // MOVQ2DQ, MOVDQ2Q
      { 1, 0xD7, 0xD7, N | P66,      kSzNone,   0 },                        // PMOVMSKB
      { 1, 0xD8, 0xE5, N,            kSz8,      0 },
      { 1, 0xD8, 0xE5, P66,          kSzVec,    0 },
      { 1, 0xE6, 0xE6, P66 | F2,     kSzVec,    0 },                        // CVTTPD2DQ, CVTPD2DQ
      { 1, 0xE6, 0xE6, F3,           kSzHalf,   0 },                        // CVTDQ2PD
      { 1, 0xE7, 0xE7, N,            kSz8,      kSimdStore },               // MOVNTQ
      { 1, 0xE7, 0xE7, P66,          kSzVec,    kSimdStore },               // MOVNTDQ
      { 1, 0xE8, 0xEF, N,            kSz8,      0 },
      { 1, 0xE8, 0xEF, P66,          kSzVec,    0 },
      { 1, 0xF0, 0xF0, F2,           kSzVec,    0 },                        // LDDQU
      { 1, 0xF1, 0xF6, N,            kSz8,      0 },
      { 1, 0xF1, 0xF6, P66,          kSzVec,    0 },
      { 1, 0xF7, 0xF7, N,            kSz8,      kSimdMaskStoreRdi },        // MASKMOVQ
      { 1, 0xF7, 0xF7, P66,          kSz16,     kSimdMaskStoreRdi },        // MASKMOVDQU
      { 1, 0xF8, 0xFE, N,            kSz8,      0 },
      { 1, 0xF8, 0xFE, P66,          kSzVec,    0 },

      // ---- 0F38 map ------------------------------------------------------------------------
      { 2, 0x00, 0x0B, N,            kSz8,      0 },                        // SSSE3 (MMX forms)
      { 2, 0x00, 0x0B, P66,          kSzVec,    0 },                        // PSHUFB ... PMULHRSW
      { 2, 0x0C, 0x0F, P66,          kSzVec,    0 },                        // VPERMILPS/PD, VTESTPS/PD
      { 2, 0x10, 0x10, P66,          kSzVec,    0 },                        // PBLENDVB
      { 2, 0x13, 0x13, P66,          kSzHalf,   0 },                        // VCVTPH2PS
      { 2, 0x14, 0x17, P66,          kSzVec,    0 },                        // BLENDVPS/PD, VPERMPS, PTEST
      { 2, 0x18, 0x18, P66,          kSz4,      0 },                        // VBROADCASTSS
      { 2, 0x19, 0x19, P66,          kSz8,      0 },                        // VBROADCASTSD
      { 2, 0x1A, 0x1A, P66,          kSz16,     0 },                        // VBROADCASTF128
      { 2, 0x1C, 0x1E, N,            kSz8,      0 },                        // PABS* (MMX)
      { 2, 0x1C, 0x1E, P66,          kSzVec,    0 },
      { 2, 0x20, 0x20, P66,          kSzHalf,   0 },                        // PMOVSXBW
      { 2, 0x21, 0x21, P66,          kSzQuarter,0 },                        // PMOVSXBD
      { 2, 0x22, 0x22, P66,          kSzEighth, 0 },                        // PMOVSXBQ
      { 2, 0x23, 0x23, P66,          kSzHalf,   0 },                        // PMOVSXWD
      { 2, 0x24, 0x24, P66,          kSzQuarter,0 },                        // PMOVSXWQ
      { 2, 0x25, 0x25, P66,          kSzHalf,   0 },                        // PMOVSXDQ
      { 2, 0x28, 0x2B, P66,          kSzVec,    0 },                        // PMULDQ, PCMPEQQ, MOVNTDQA, PACKUSDW
      { 2, 0x2C, 0x2D, P66,          kSzVec,    0 },                        // VMASKMOVPS/PD load
      { 2, 0x2E, 0x2F, P66,          kSzVec,    kSimdStore },               // VMASKMOVPS/PD store
      { 2, 0x30, 0x30, P66,          kSzHalf,   0 },                        // PMOVZXBW
      { 2, 0x31, 0x31, P66,          kSzQuarter,0 },                        // PMOVZXBD
      { 2, 0x32, 0x32, P66,          kSzEighth, 0 },                        // PMOVZXBQ
      { 2, 0x33, 0x33, P66,          kSzHalf,   0 },                        // PMOVZXWD
      { 2, 0x34, 0x34, P66,          kSzQuarter,0 },                        // PMOVZXWQ
      { 2, 0x35, 0x35, P66,          kSzHalf,   0 },                        // PMOVZXDQ
      { 2, 0x36, 0x40, P66,          kSzVec,    0 },                        // VPERMD, PCMPGTQ, PMIN*, PMAX*, PMULLD
      { 2, 0x41, 0x41, P66,          kSz16,     0 },                        // PHMINPOSUW
      { 2, 0x45, 0x47, P66,          kSzVec,    0 },                        // VPSRLV, VPSRAV, VPSLLV
      { 2, 0x58, 0x58, P66,          kSz4,      0 },                        // VPBROADCASTD
      { 2, 0x59, 0x59, P66,          kSz8,      0 },                        // VPBROADCASTQ
      { 2, 0x5A, 0x5A, P66,          kSz16,     0 },                        // VBROADCASTI128
      { 2, 0x78, 0x78, P66,          kSz1,      0 },                        // VPBROADCASTB
      { 2, 0x79, 0x79, P66,          kSz2,      0 },                        // VPBROADCASTW
      { 2, 0x8C, 0x8C, P66,          kSzVec,    0 },                        // VPMASKMOVD/Q load
      { 2, 0x8E, 0x8E, P66,          kSzVec,    kSimdStore },               // VPMASKMOVD/Q store
      { 2, 0x90, 0x93, P66,          kSzVec,    kSimdGather },              // VPGATHER*, VGATHER*
      { 2, 0x96, 0x98, P66,          kSzVec,    0 },                        // FMA packed
      { 2, 0x99, 0x99, P66,          kSzVec,    kSimdScalarW },             // FMA scalar
      { 2, 0x9A, 0x9A, P66,          kSzVec,    0 },
      { 2, 0x9B, 0x9B, P66,          kSzVec,    kSimdScalarW },
      { 2, 0x9C, 0x9C, P66,          kSzVec,    0 },
      { 2, 0x9D, 0x9D, P66,          kSzVec,    kSimdScalarW },
      { 2, 0x9E, 0x9E, P66,          kSzVec,    0 },
      { 2, 0x9F, 0x9F, P66,          kSzVec,    kSimdScalarW },
      { 2, 0xA6, 0xA8, P66,          kSzVec,    0 },
      { 2, 0xA9, 0xA9, P66,          kSzVec,    kSimdScalarW },
      { 2, 0xAA, 0xAA, P66,          kSzVec,    0 },
      { 2, 0xAB, 0xAB, P66,          kSzVec,    kSimdScalarW },
      { 2, 0xAC, 0xAC, P66,          kSzVec,    0 },
      { 2, 0xAD, 0xAD, P66,          kSzVec,    kSimdScalarW },
      { 2, 0xAE, 0xAE, P66,          kSzVec,    0 },
      { 2, 0xAF, 0xAF, P66,          kSzVec,    kSimdScalarW },
      { 2, 0xB6, 0xB8, P66,          kSzVec,    0 },
      { 2, 0xB9, 0xB9, P66,          kSzVec,    kSimdScalarW },
      { 2, 0xBA, 0xBA, P66,          kSzVec,    0 },
      { 2, 0xBB, 0xBB, P66,          kSzVec,    kSimdScalarW },
      { 2, 0xBC, 0xBC, P66,          kSzVec,    0 },
      { 2, 0xBD, 0xBD, P66,          kSzVec,    kSimdScalarW },
      { 2, 0xBE, 0xBE, P66,          kSzVec,    0 },
      { 2, 0xBF, 0xBF, P66,          kSzVec,    kSimdScalarW },
      { 2, 0xDB, 0xDF, P66,          kSzVec,    0 },                        // AES
      { 2, 0xF0, 0xF0, N | P66,      kSzOpSize, 0 },                        // MOVBE load
      { 2, 0xF0, 0xF0, F2,           kSz1,      0 },                        // CRC32 r, r/m8
      { 2, 0xF1, 0xF1, N | P66,      kSzOpSize, kSimdStore },               // MOVBE store
      { 2, 0xF1, 0xF1, F2,           kSzOpSize, 0 },                        // CRC32 r, r/m16/32/64
      { 2, 0xF2, 0xF3, N,            kSzW48,    0 },                        // ANDN, BLSR/BLSMSK/BLSI
      { 2, 0xF5, 0xF5, N | F3 | F2,  kSzW48,    0 },                        // BZHI, PEXT, PDEP
      { 2, 0xF6, 0xF6, P66 | F3,     kSzOpSize, 0 },                        // ADCX, ADOX
      { 2, 0xF6, 0xF6, F2,           kSzW48,    0 },                        // MULX
      { 2, 0xF7, 0xF7, N | P66 | F3 | F2, kSzW48, 0 },                      // BEXTR, SHLX, SARX, SHRX

      // ---- 0F3A map (all have an immediate byte) ---------------------------------------------
      { 3, 0x00, 0x02, P66,          kSzVec,    kSimdImm8 },                // VPERMQ, VPERMPD, VPBLENDD
      { 3, 0x04, 0x06, P66,          kSzVec,    kSimdImm8 },                // VPERMILPS/PD, VPERM2F128
      { 3, 0x08, 0x09, P66,          kSzVec,    kSimdImm8 },                // ROUNDPS/PD
      { 3, 0x0A, 0x0A, P66,          kSz4,      kSimdImm8 },                // ROUNDSS
      { 3, 0x0B, 0x0B, P66,          kSz8,      kSimdImm8 },                // ROUNDSD
      { 3, 0x0C, 0x0E, P66,          kSzVec,    kSimdImm8 },                // BLENDPS/PD, PBLENDW
      { 3, 0x0F, 0x0F, N,            kSz8,      kSimdImm8 },                // PALIGNR (MMX)
      { 3, 0x0F, 0x0F, P66,          kSzVec,    kSimdImm8 },
      { 3, 0x14, 0x14, P66,          kSz1,      kSimdImm8 | kSimdStore },   // PEXTRB
      { 3, 0x15, 0x15, P66,          kSz2,      kSimdImm8 | kSimdStore },   // PEXTRW
      { 3, 0x16, 0x16, P66,          kSzW48,    kSimdImm8 | kSimdStore },   // PEXTRD/Q
      { 3, 0x17, 0x17, P66,          kSz4,      kSimdImm8 | kSimdStore },   // EXTRACTPS
      { 3, 0x18, 0x18, P66,          kSz16,     kSimdImm8 },                // VINSERTF128
      { 3, 0x19, 0x19, P66,          kSz16,     kSimdImm8 | kSimdStore },   // VEXTRACTF128
      { 3, 0x1D, 0x1D, P66,          kSzHalf,   kSimdImm8 | kSimdStore },   // VCVTPS2PH
      { 3, 0x20, 0x20, P66,          kSz1,      kSimdImm8 },                // PINSRB
      { 3, 0x21, 0x21, P66,          kSz4,      kSimdImm8 },                // INSERTPS
      { 3, 0x22, 0x22, P66,          kSzW48,    kSimdImm8 },                // PINSRD/Q
      { 3, 0x38, 0x38, P66,          kSz16,     kSimdImm8 },                // VINSERTI128
      { 3, 0x39, 0x39, P66,          kSz16,     kSimdImm8 | kSimdStore },   // VEXTRACTI128
      { 3, 0x40, 0x42, P66,          kSzVec,    kSimdImm8 },                // DPPS, DPPD, MPSADBW
      { 3, 0x44, 0x44, P66,          kSzVec,    kSimdImm8 },                // PCLMULQDQ
      { 3, 0x46, 0x46, P66,          kSzVec,    kSimdImm8 },                // VPERM2I128
      { 3, 0x4A, 0x4C, P66,          kSzVec,    kSimdImm8 },                // VBLENDVPS/PD, VPBLENDVB
      { 3, 0x60, 0x63, P66,          kSz16,     kSimdImm8 },                // PCMPESTRM/I, PCMPISTRM/I
      { 3, 0xDF, 0xDF, P66,          kSz16,     kSimdImm8 },                // AESKEYGENASSIST
      { 3, 0xF0, 0xF0, F2,           kSzW48,    kSimdImm8 },                // RORX
    };
    // clang-format on

    /// Index of the first table entry for each (map, opcode), or 0xFFFF.
    struct SimdIndex
    {
      uint16_t m_First[4][256];

      SimdIndex()
      {
        for (auto& row : m_First)
          for (uint16_t& v : row)
            v = 0xFFFF;

        const uint16_t count = uint16_t(sizeof kSimdTable / sizeof kSimdTable[0]);
        for (uint16_t i = count; i-- > 0;)
        {
          const SimdEntry& e = kSimdTable[i];
          for (int op = e.m_First; op <= e.m_Last; ++op)
            m_First[e.m_Map][op] = i;
        }
      }
    };

    const SimdIndex s_SimdIndex;

    const SimdEntry* FindEntry(uint8_t map, uint8_t opcode, uint8_t prefix_bit)
    {
      const uint16_t count = uint16_t(sizeof kSimdTable / sizeof kSimdTable[0]);
      for (uint16_t i = s_SimdIndex.m_First[map][opcode]; i < count; ++i)
      {
        const SimdEntry& e = kSimdTable[i];
        if (e.m_Map != map || opcode < e.m_First)
          break;
        if (opcode <= e.m_Last && (e.m_Prefixes & prefix_bit))
          return &e;
      }
      return nullptr;
    }

    constexpr uint64_t kMaxUserAddress = 0x00007FFFFFFFFFFFull;
  }

  bool DecodeSimdInstruction(const uint8_t* code, size_t code_size, const RegisterView& regs, DecodedInstruction* out)
  {
    size_t pos = 0;
    bool has66 = false;
    bool addr32 = false;
    uint8_t rep = 0;          // Last F2 or F3 prefix.
    int segment = -1;         // kSegmentFs or kSegmentGs.

    // Legacy prefixes.
    for (; pos < code_size; ++pos)
    {
      const uint8_t b = code[pos];
      if (b == 0x66) has66 = true;
      else if (b == 0x67) addr32 = true;
      else if (b == 0xF2 || b == 0xF3) rep = b;
      else if (b == 0x64) segment = kSegmentFs;
      else if (b == 0x65) segment = kSegmentGs;
      else if (b == 0xF0 || b == 0x2E || b == 0x36 || b == 0x3E || b == 0x26) continue;
      else break;
    }

    uint8_t rex = 0;
    if (pos < code_size && (code[pos] & 0xF0) == 0x40)
      rex = code[pos++];

    if (pos + 1 >= code_size)
      return false;

    uint8_t map = 0;
    uint8_t prefix_bit = N;
    bool vex_l = false;
    bool rex_w = (rex & 0x08) != 0;
    bool rex_r = (rex & 0x04) != 0;
    bool rex_x = (rex & 0x02) != 0;
    bool rex_b = (rex & 0x01) != 0;
    bool is_vex = false;

    const uint8_t lead = code[pos];
    if (lead == 0xC5 || lead == 0xC4)
    {
      // In 64-bit mode C4 and C5 are always VEX prefixes.
      is_vex = true;
      uint8_t pp;
      if (lead == 0xC5)
      {
        const uint8_t b1 = code[pos + 1];
        rex_r = !(b1 & 0x80);
        rex_x = rex_b = false;
        rex_w = false;
        vex_l = (b1 & 0x04) != 0;
        pp = b1 & 0x03;
        map = 1;
        pos += 2;
      }
      else
      {
        if (pos + 2 >= code_size)
          return false;
        const uint8_t b1 = code[pos + 1];
        const uint8_t b2 = code[pos + 2];
        rex_r = !(b1 & 0x80);
        rex_x = !(b1 & 0x40);
        rex_b = !(b1 & 0x20);
        map = b1 & 0x1F;
        rex_w = (b2 & 0x80) != 0;
        vex_l = (b2 & 0x04) != 0;
        pp = b2 & 0x03;
        pos += 3;
      }
      if (map < 1 || map > 3)
        return false;
      static const uint8_t kPpToPrefix[4] = { N, P66, F3, F2 };
      prefix_bit = kPpToPrefix[pp];
    }
    else if (lead == 0x62)
    {
      // EVEX (AVX-512): not supported. Report it as unknown so that the coverage counter shows it.
      out->m_AccessCount = 0;
      out->m_Flags = kDecodeInvalid;
      out->m_Length = 0;
      return true;
    }
    else if (lead == 0x0F)
    {
      ++pos;
      if (code[pos] == 0x38)      { map = 2; ++pos; }
      else if (code[pos] == 0x3A) { map = 3; ++pos; }
      else                        { map = 1; }

      if (rep == 0xF3)      prefix_bit = F3;
      else if (rep == 0xF2) prefix_bit = F2;
      else if (has66)       prefix_bit = P66;
    }
    else
    {
      return false;
    }

    if (pos >= code_size)
      return false;

    const uint8_t opcode = code[pos++];

    // 0F 01 with a register ModRM: system and wait instructions such as MONITORX, MWAITX, XGETBV,
    // RDTSCP and SERIALIZE. udis86 does not know all of them. Only CLZERO accesses data.
    if (!is_vex && map == 1 && opcode == 0x01 && pos < code_size && (code[pos] >> 6) == 3)
    {
      const uint8_t modrm = code[pos++];
      out->m_AccessCount = 0;
      out->m_Flags = 0;
      out->m_Length = uint32_t(pos);
      if (modrm == 0xFC)
      {
        // CLZERO writes zeros to the line that holds [RAX].
        const uint64_t line = regs.m_Gpr[0] & ~uint64_t(63);
        if (line == 0 || line > kMaxUserAddress)
        {
          out->m_Flags |= kDecodeBadAddress;
          return true;
        }
        MemAccess& a = out->m_Accesses[out->m_AccessCount++];
        a.m_Address = line;
        a.m_Size = 64;
        a.m_Kind = kMemWrite;
      }
      return true;
    }

    const SimdEntry* entry = FindEntry(map, opcode, prefix_bit);
    if (!entry)
      return false;

    out->m_AccessCount = 0;
    out->m_Flags = 0;

    if (entry->m_Flags & kSimdNoModrm)
    {
      out->m_Length = uint32_t(pos);
      return true;
    }

    if (pos >= code_size)
      return false;

    // ModRM, SIB and displacement.
    const uint8_t modrm = code[pos++];
    const uint8_t mod = modrm >> 6;
    const uint8_t rm = modrm & 7;
    (void)rex_r;

    bool is_mem = mod != 3;
    bool rip_relative = false;
    bool has_base = true;
    int base = rm | (rex_b ? 8 : 0);
    int index = -1;
    uint32_t scale = 1;
    int64_t disp = 0;

    if (is_mem)
    {
      if (rm == 4)
      {
        if (pos >= code_size)
          return false;
        const uint8_t sib = code[pos++];
        scale = 1u << (sib >> 6);
        const int idx = ((sib >> 3) & 7) | (rex_x ? 8 : 0);
        if (idx != 4)
          index = idx;
        base = (sib & 7) | (rex_b ? 8 : 0);
        if ((sib & 7) == 5 && mod == 0)
        {
          has_base = false;
          if (pos + 4 > code_size)
            return false;
          disp = int32_t(uint32_t(code[pos]) | (uint32_t(code[pos + 1]) << 8) | (uint32_t(code[pos + 2]) << 16) | (uint32_t(code[pos + 3]) << 24));
          pos += 4;
        }
      }
      else if (rm == 5 && mod == 0)
      {
        rip_relative = true;
        has_base = false;
        if (pos + 4 > code_size)
          return false;
        disp = int32_t(uint32_t(code[pos]) | (uint32_t(code[pos + 1]) << 8) | (uint32_t(code[pos + 2]) << 16) | (uint32_t(code[pos + 3]) << 24));
        pos += 4;
      }

      if (mod == 1)
      {
        if (pos >= code_size)
          return false;
        disp = int8_t(code[pos++]);
      }
      else if (mod == 2)
      {
        if (pos + 4 > code_size)
          return false;
        disp = int32_t(uint32_t(code[pos]) | (uint32_t(code[pos + 1]) << 8) | (uint32_t(code[pos + 2]) << 16) | (uint32_t(code[pos + 3]) << 24));
        pos += 4;
      }
    }

    if (entry->m_Flags & kSimdImm8)
      ++pos;

    if (pos > code_size)
      return false;

    out->m_Length = uint32_t(pos);

    // The implicit [RDI] store of MASKMOVQ / MASKMOVDQU uses register operands only.
    if (entry->m_Flags & kSimdMaskStoreRdi)
    {
      const uint64_t rdi = regs.m_Gpr[7];
      const uint32_t size = entry->m_Size == kSz16 ? 16 : 8;
      if (rdi == 0 || rdi > kMaxUserAddress)
      {
        out->m_Flags |= kDecodeBadAddress;
        return true;
      }
      MemAccess& a = out->m_Accesses[out->m_AccessCount++];
      a.m_Address = rdi;
      a.m_Size = size;
      a.m_Kind = kMemWrite;
      return true;
    }

    if (!is_mem || entry->m_Size == kSzNone)
      return true;

    if (entry->m_Flags & kSimdGather)
    {
      // The element addresses come from a vector register: not simulated.
      out->m_Flags |= kDecodeUnknownSize;
      return true;
    }

    uint64_t ea = uint64_t(disp);
    if (rip_relative)
      ea += regs.m_Rip + out->m_Length;
    else if (has_base)
      ea += regs.m_Gpr[base];
    if (index >= 0)
      ea += regs.m_Gpr[index] * scale;
    if (addr32)
      ea &= 0xFFFFFFFFull;

    bool address_ok = true;
    if (segment >= 0)
    {
      const uint64_t seg_base = regs.m_SegmentBase ? regs.m_SegmentBase(SegmentBase(segment)) : 0;
      address_ok = seg_base != 0;
      ea += seg_base;
    }

    uint32_t size = 0;
    switch (entry->m_Size)
    {
    case kSzVec:      size = vex_l ? 32 : 16; break;
    case kSzHalf:     size = vex_l ? 16 : 8; break;
    case kSzQuarter:  size = vex_l ? 8 : 4; break;
    case kSzEighth:   size = vex_l ? 4 : 2; break;
    case kSzDup:      size = vex_l ? 32 : 8; break;
    case kSz1:        size = 1; break;
    case kSz2:        size = 2; break;
    case kSz4:        size = 4; break;
    case kSz8:        size = 8; break;
    case kSz16:       size = 16; break;
    case kSzW48:      size = rex_w ? 8 : 4; break;
    case kSzOpSize:   size = rex_w ? 8 : (has66 ? 2 : 4); break;
    default:          size = 0; break;
    }

    if (entry->m_Flags & kSimdScalarW)
      size = rex_w ? 8 : 4;

    (void)is_vex;

    if (!address_ok || ea == 0 || ea > kMaxUserAddress)
    {
      out->m_Flags |= kDecodeBadAddress;
      return true;
    }

    MemAccess& a = out->m_Accesses[out->m_AccessCount++];
    a.m_Address = ea;
    a.m_Size = (entry->m_Flags & kSimdPrefetch) ? 1 : size;
    a.m_Kind = (entry->m_Flags & kSimdPrefetch) ? kMemPrefetch : ((entry->m_Flags & kSimdStore) ? kMemWrite : kMemRead);
    return true;
  }
}

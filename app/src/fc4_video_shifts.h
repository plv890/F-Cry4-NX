#pragma once

#if defined(FC3_GAME_FC4) && defined(__aarch64__)
#include "../generated/default/fc3_pch.h"
#include <arm_neon.h>
#include <bit>

// The generic VMX lowering expands both halves to 32 bits and packs them
// back. AArch64 shifts all eight halfwords together. Saturate counts at 16
// before narrowing to NEON's signed low byte, including for unmasked inputs.
namespace rex::ppc {
static inline int16x8_t fc4_shift_count(simde__m128i b) {
  return vreinterpretq_s16_u16(vminq_u16(std::bit_cast<uint16x8_t>(b), vdupq_n_u16(16)));
}
static inline simde__m128i fc4_shl16(simde__m128i a, simde__m128i b) {
  return std::bit_cast<simde__m128i>(vshlq_u16(std::bit_cast<uint16x8_t>(a), fc4_shift_count(b)));
}
static inline simde__m128i fc4_sar16(simde__m128i a, simde__m128i b) {
  return std::bit_cast<simde__m128i>(vshlq_s16(std::bit_cast<int16x8_t>(a), vnegq_s16(fc4_shift_count(b))));
}
}  // namespace rex::ppc
// Redirect only direct calls in generated code, after loading the SDK.
#define simde_mm_sllv_epi16(a, b) fc4_shl16((a), (b))
#define simde_mm_srav_epi16(a, b) fc4_sar16((a), (b))
#endif

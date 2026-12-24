#pragma once
#include <bit>
#include <cstdint>
#include <cstring>
#include <algorithm>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

// A contiguous PM4 payload. Only the VS, PS and fetch register banks have this
// contract. All packet side effects and discontinuous reads stay in the caller.
template <bool Vectorize = false>
inline unsigned update_constant_banks(uint32_t* mirror, uint32_t index, const uint8_t* source, uint32_t count) {
  unsigned dirty=0;
  while (count) {
    const unsigned bank = index < 0x4400 ? 0 : index < 0x4800 ? 1 : 2;
    const unsigned stop = bank==0 ? 0x4400 : bank==1 ? 0x4800 : 0x48c0;
    const unsigned n = std::min(count, stop-index);
    unsigned changed=0;
    unsigned i = 0;
#if defined(__aarch64__)
    if constexpr (Vectorize && std::endian::native == std::endian::little) {
      uint32x4_t differences = vdupq_n_u32(0);
      for (; i + 4 <= n; i += 4) {
        const uint32x4_t words = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(source + i * 4)));
        const uint32x4_t prior = vld1q_u32(mirror + index + i);
        differences = vorrq_u32(differences, veorq_u32(words, prior));
        vst1q_u32(mirror + index + i, words);
      }
      const uint64x2_t lanes = vreinterpretq_u64_u32(differences);
      changed = vgetq_lane_u64(lanes, 0) != 0 || vgetq_lane_u64(lanes, 1) != 0;
    }
#endif
    for (;i<n;++i) {
      uint32_t word;
      std::memcpy(&word,source+i*4,4);
      if constexpr (std::endian::native==std::endian::little) word=std::byteswap(word);
      changed |= word ^ mirror[index+i];
      mirror[index+i]=word;
    }
    if (changed) dirty |= 1u<<bank;
    index+=n; source+=4*n; count-=n;
  }
  return dirty;
}

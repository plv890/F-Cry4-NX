// Conservative byte ranges covering a tiled 2D rectangle. Partial macro tiles
// are included in full; this may retain padding noise, but never omits pixels.
#pragma once

#include <cstdint>
#include <cstring>

namespace rex::x360::teselas {
// Scan only bytes the CPU untiler reads, never tile padding. The caller first
// validates the source extent; `direccion` is the actual Xenos address routine.
template <typename Direccion>
bool MosaicoTieneDatos(const uint8_t* source, uint32_t pitch, uint32_t log2_bytes,
                      uint32_t ox, uint32_t oy, uint32_t bx, uint32_t by, Direccion direccion) {
  for (uint32_t y = 0; y < by; ++y) {
    for (uint32_t x = 0; x < bx; ++x) {
      const uint64_t offset = uint64_t(direccion(ox + x, oy + y, pitch, log2_bytes));
      for (uint32_t word = 0; word < (1u << (log2_bytes - 2)); ++word) {
        uint32_t value;
        std::memcpy(&value, source + offset + word * 4, 4);
        if (value) return true;
      }
    }
  }
  return false;
}

template <typename Visitar>
bool VisitarTeselas2D(uint32_t pitch, uint32_t log2_bytes, uint32_t ox, uint32_t oy,
                     uint32_t bx, uint32_t by, uint64_t extension, Visitar&& visitar) {
  if (log2_bytes < 2 || log2_bytes > 4) return false;
  if (!bx || !by) return true;
  const uint64_t macros_fila = (uint64_t(pitch) + 31) >> 5;
  const uint64_t x_fin = (uint64_t(ox) + bx + 31) >> 5;
  const uint64_t y_fin = (uint64_t(oy) + by + 31) >> 5;
  const uint64_t bytes = uint64_t(1024) << log2_bytes;
  for (uint64_t y = oy >> 5; y < y_fin; ++y) {
    for (uint64_t x = ox >> 5; x < x_fin; ++x) {
      const uint64_t desplazamiento = (x + y * macros_fila) * bytes;
      if (desplazamiento > extension || bytes > extension - desplazamiento) return false;
      visitar(desplazamiento, bytes);
    }
  }
  return true;
}
}  // namespace rex::x360::teselas

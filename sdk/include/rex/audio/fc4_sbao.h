// Far Cry 4 (Xbox 360): finds one streamed sound inside sound.fat / sound.dat and splits it into XMA2 frames.
// Only the standard library, so that the same code is checked on the PC.
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

namespace rex::audio::fc4 {

inline uint32_t Le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
inline uint32_t Be32(const uint8_t* p) { return p[3] | p[2] << 8 | p[1] << 16 | uint32_t(p[0]) << 24; }

struct EntradaSonido { uint64_t inicio = 0; uint32_t bytes = 0; };

// Index of the archive: "2TAF", version 9; 20 bytes per entry, uncompressed.
inline bool BuscarSonido(const std::vector<uint8_t>& fat, uint64_t hash, EntradaSonido& out) {
  if (fat.size() < 24 || Le32(fat.data()) != 0x46415432u || Le32(fat.data() + 4) != 9u) return false;
  const uint64_t n = Le32(fat.data() + 20);
  if (24 + n * 20 > fat.size()) return false;
  for (uint64_t i = 0; i < n; ++i) {
    const uint8_t* e = fat.data() + 24 + i * 20;
    if (((uint64_t(Le32(e + 4)) << 32) | Le32(e)) != hash) continue;
    if (Le32(e + 8) & 3u) return false;  // compressed: not a stream
    out.inicio = (uint64_t(Le32(e + 12)) << 2) | (Le32(e + 16) >> 30);
    out.bytes = Le32(e + 16) & 0x3FFFFFFFu;
    return out.bytes != 0;
  }
  return false;
}

// A file in the root of an Xbox 360 disc image (GDFX). leer(offset, bytes, destination) -> bool.
template <typename Leer>
bool BuscarEnIso(Leer&& leer, const char* nombre, uint64_t& inicio, uint32_t& bytes) {
  constexpr uint64_t kSector = 2048;
  static constexpr uint64_t kInicios[] = {0x0, 0xFB20, 0x20600, 0x2080000, 0xFD90000};
  for (const uint64_t base : kInicios) {
    uint8_t v[28];
    if (!leer(base + 32 * kSector, size_t{28}, v) || std::memcmp(v, "MICROSOFT*XBOX*MEDIA", 20) != 0) continue;
    const uint64_t raiz = base + uint64_t(Le32(v + 20)) * kSector;
    const uint32_t largo = Le32(v + 24);
    if (largo < 14 || largo > (1u << 20)) return false;
    std::vector<uint8_t> d(largo);
    if (!leer(raiz, size_t{largo}, d.data())) return false;
    // Binary tree: left, right (in units of 4 bytes, 0 = none), sector, bytes, attributes, length of the name, name.
    std::vector<uint32_t> pila{0};
    const size_t n = std::strlen(nombre);
    for (size_t vistos = 0; !pila.empty() && vistos < largo / 16 + 1; ++vistos) {
      const size_t p = size_t(pila.back()) * 4;
      pila.pop_back();
      if (p + 14 > largo) continue;
      const uint8_t* e = &d[p];
      if (p + 14 + e[13] <= largo && e[13] == n && !(e[12] & 0x10)) {
        size_t i = 0;
        while (i < n && (e[14 + i] | 0x20) == (uint8_t(nombre[i]) | 0x20)) ++i;
        if (i == n) {
          inicio = base + uint64_t(Le32(e + 4)) * kSector;
          bytes = Le32(e + 8);
          return bytes != 0;
        }
      }
      const uint32_t izq = e[0] | e[1] << 8, der = e[2] | e[3] << 8;
      if (izq && izq != 0xFFFF) pila.push_back(izq);
      if (der && der != 0xFFFF) pila.push_back(der);
    }
    return false;
  }
  return false;
}

// Two layers in blocks. 0x1C: 00100009, 0, layers, blocks; from 0x80 the blocks: 3, size of the next one, bytes of
// each layer, data. Every layer is one stream of XMA2 packets of 2048 bytes.
inline bool SepararCapas(const std::vector<uint8_t>& b, std::vector<uint8_t> (&capas)[2]) {
  if (b.size() < 0x80 || Be32(&b[0x1C]) != 0x00100009u || Be32(&b[0x24]) != 2u) return false;
  size_t p = 0x80;
  while (p + 16 <= b.size() && Be32(&b[p]) == 3u) {
    const size_t l0 = Be32(&b[p + 8]), l1 = Be32(&b[p + 12]);
    p += 16;
    if (l0 > b.size() - p || l1 > b.size() - p - l0) return false;
    capas[0].insert(capas[0].end(), b.begin() + p, b.begin() + p + l0);
    capas[1].insert(capas[1].end(), b.begin() + p + l0, b.begin() + p + l0 + l1);
    p += l0 + l1;
  }
  return p == b.size() && !capas[0].empty() && !capas[1].empty() && capas[0].size() % 2048 == 0 &&
         capas[1].size() % 2048 == 0;
}

// Hands out the frames of a stream one by one, ready for the FFmpeg "xmaframes" decoder (one byte with the bits of
// padding, then the frame).
class LectorTramas {
 public:
  explicit LectorTramas(const std::vector<uint8_t>& s) : s_(s) {}
  void Reiniciar() { paquete_ = 0; quedan_ = -1; }

  bool Siguiente(std::vector<uint8_t>& trama) {
    const size_t total = s_.size() / 2048;
    while (quedan_ <= 0) {
      if (quedan_ == 0) ++paquete_;
      if (paquete_ >= total) return false;
      const uint8_t* q = &s_[paquete_ * 2048];
      if (q[3] != 0) return false;  // one stream only
      bit_ = paquete_ * kBits + (((q[0] & 3u) << 13) | (q[1] << 5) | (q[2] >> 3));
      quedan_ = q[0] >> 2;
    }
    const uint64_t fin = total * kBits;
    if (bit_ + 15 > fin) return false;
    uint32_t largo = 0;
    for (int i = 0; i < 15; ++i) largo = largo << 1 | Bit(bit_ + i);
    if (largo < 15 || largo == 0x7FFF || bit_ + largo > fin) return false;
    trama.assign(1 + (largo + 7) / 8, 0);
    trama[0] = static_cast<uint8_t>(((8 - largo % 8) % 8) << 2);
    for (uint32_t i = 0; i < largo; i += 8) {
      uint32_t v = 0;
      const uint32_t k = largo - i < 8 ? largo - i : 8;
      for (uint32_t j = 0; j < k; ++j) v |= Bit(bit_ + i + j) << (7 - j);
      trama[1 + i / 8] = static_cast<uint8_t>(v);
    }
    bit_ += largo;
    --quedan_;
    return true;
  }

 private:
  static constexpr uint64_t kBits = 2044 * 8;  // payload of a packet
  uint32_t Bit(uint64_t b) const {
    const uint64_t byte = b / 8;
    return (s_[byte / 2044 * 2048 + 4 + byte % 2044] >> (7 - b % 8)) & 1u;
  }
  const std::vector<uint8_t>& s_;
  size_t paquete_ = 0;
  int quedan_ = -1;
  uint64_t bit_ = 0;
};

}  // namespace rex::audio::fc4

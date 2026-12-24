#pragma once
#include <array>
#include <cstdint>
#include <cstring>

// The upload contains only bytes read by a vertex shader. Quantities shared
// between meshes (including bone palettes when present) have no CPU consumers.
struct VertexConstantUploads {
  struct Entry {
    uint64_t work = 0, address = 0;
    uint32_t length = 0;
    std::array<uint8_t, 4096> words;
  };
  std::array<Entry, 8> entries{};

  template<class Allocate>
  uint64_t resolve(uint64_t work, uint64_t hash, const void* data, uint32_t length, Allocate allocate) {
    Entry& entry = entries[hash % entries.size()];
    if (entry.address && entry.work == work && entry.length == length &&
        length <= entry.words.size() && std::memcmp(data, entry.words.data(), length) == 0)
      return entry.address;
    auto out = allocate();
    if (!out) return 0;
    std::memcpy(out.cpu, data, length);
    if (length <= entry.words.size()) {
      std::memcpy(entry.words.data(), data, length);
      entry.work = work;
      entry.length = length;
      entry.address = out.gpu;
    }
    return out.gpu;
  }
};

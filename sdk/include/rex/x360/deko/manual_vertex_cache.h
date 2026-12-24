// Experimental manual vertex upload cache. Every hit compares ALL source bytes
// against an immutable CPU snapshot paired with the GPU upload. No hash or guest
// synchronization assumption. Both copies expire with the monotonic upload work.
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>

namespace rex::x360 {
class ManualVertexCache {
 public:
  static constexpr uint32_t kBudget = 32u << 20;
  static constexpr size_t kEntries = 1024;
  void NuevoFotograma(uint64_t work) { work_=work; used_=0; ++generation_; }
  void Olvidar() { ++generation_; used_=0; }
  bool Buscar(uint64_t address,uint32_t bytes,uint32_t endian,const uint8_t* source,uint64_t& gpu) const {
    const auto& e=entries_[Index(address,bytes,endian)];
    if(e.generation!=generation_ || e.work!=work_ || e.address!=address || e.bytes!=bytes || e.endian!=endian) return false;
    if(std::memcmp(source,arena_.get()+e.offset,bytes)!=0) return false;
    gpu=e.gpu;return true;
  }
  // A miss snapshots only if there is room. Never wrap/recycle bytes while live
  // entries can refer to them; budget exhaustion retains the ordinary copy path.
  const uint8_t* Congelar(const uint8_t* source,uint32_t bytes,uint32_t& offset) {
    if(!bytes || bytes>kBudget) return nullptr;
    offset=(used_+15u)&~15u;
    if(uint64_t(offset)+bytes>kBudget) return nullptr;
    std::memcpy(arena_.get()+offset,source,bytes);used_=offset+bytes;
    return arena_.get()+offset;
  }
  void Anotar(uint64_t address,uint32_t bytes,uint32_t endian,uint64_t gpu,uint32_t offset) {
    entries_[Index(address,bytes,endian)]={address,gpu,work_,bytes,endian,offset,generation_};
  }
 private:
  struct Entry {
    uint64_t address=0,gpu=0,work=0;
    uint32_t bytes=0,endian=0,offset=0;
    uint64_t generation=0;
  };
  static size_t Index(uint64_t address,uint32_t bytes,uint32_t endian) {
    uint64_t x=address^(uint64_t(bytes)<<29)^uint64_t(endian);
    x^=x>>30;x*=0xbf58476d1ce4e5b9ULL;x^=x>>27;x*=0x94d049bb133111ebULL;x^=x>>31;
    return size_t(x)&(kEntries-1);
  }
  std::unique_ptr<uint8_t[]> arena_{new uint8_t[kBudget]}; // no zero fill; written before every read
  std::array<Entry,kEntries> entries_{};
  uint64_t work_=0,generation_=1;
  uint32_t used_=0;
};
} // namespace rex::x360

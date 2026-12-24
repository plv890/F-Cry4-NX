/**
 * @file        rex/filesystem/xbox_image.cpp
 * @brief       GDFX disc images and STFS packages, read in place (see xbox_image.h)
 */

#include <rex/filesystem/xbox_image.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <system_error>
#include <unordered_set>

namespace rex::filesystem::xbox_image {

namespace {

constexpr uint64_t kSector = 2048;
// Where the game partition starts in the image formats in use: a game-partition-only image (extract tools,
// "XISO"), and full dumps of XGD2 / XGD3 / XGD1 discs. The same list as DiscImageDevice::Verify.
constexpr uint64_t kGameOffsets[] = {0x00000000, 0x0FD90000, 0x02080000, 0x18300000};
constexpr char kMagic[] = "MICROSOFT*XBOX*MEDIA";
constexpr size_t kMagicSize = 20;
constexpr size_t kMaxFiles = 100000;
constexpr uint32_t kMaxDirectorySize = 64u << 20;

uint16_t Le16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t Le24(const uint8_t* p) { return uint32_t(p[0] | p[1] << 8 | p[2] << 16); }
uint32_t Le32(const uint8_t* p) { return uint32_t(p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24); }
uint32_t Be16(const uint8_t* p) { return uint32_t(p[0] << 8 | p[1]); }
uint32_t Be24(const uint8_t* p) { return uint32_t(p[0] << 16 | p[1] << 8 | p[2]); }
uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1] << 16 | p[2] << 8 | p[3]); }

bool AllDigits(const std::string& s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c); });
}

std::string Lower(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool ValidName(const std::string& name) {
  if (name.empty() || name == "." || name == "..") return false;
  return name.find_first_of("/\\:") == std::string::npos && name.find('\0') == std::string::npos;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Images: one file, or a concatenation folder of parts

std::filesystem::path ImageBaseName(const std::filesystem::path& name) {
  const std::string lower = Lower(name.filename().string());
  if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".iso") == 0) return name;
  return {};
}

std::vector<std::filesystem::path> FindParts(const std::filesystem::path& path) {
  std::error_code ec;
  std::vector<std::pair<uint64_t, std::filesystem::path>> numbered;
  if (std::filesystem::is_regular_file(path, ec)) return {path};
  if (!std::filesystem::is_directory(path, ec)) return {};
  // A FAT32 concatenation folder (DBI's layout for a file of 4 GB or more, copied over MTP) seen as a folder:
  // archive bit not set, or a PC copy of the card. Its parts are 00, 01, ... inside.
  for (const auto& entry : std::filesystem::directory_iterator(path, ec)) {
    const std::string name = entry.path().filename().string();
    if (entry.is_regular_file(ec) && AllDigits(name)) numbered.emplace_back(std::stoull(name), entry.path());
  }
  std::sort(numbered.begin(), numbered.end());
  // The parts must be numbered without a gap, from 0 or 1: a missing part would shift every file after it.
  for (size_t i = 0; i < numbered.size(); ++i) {
    if (numbered[i].first != numbered[0].first + i || numbered[0].first > 1) return {};
  }
  std::vector<std::filesystem::path> parts;
  for (auto& [number, part] : numbered) parts.push_back(part);
  return parts;
}

ReadFn JoinParts(std::vector<uint64_t> part_sizes,
                 std::function<bool(size_t part, uint64_t offset, void* buffer, size_t size)> read_part) {
  std::vector<uint64_t> starts;
  uint64_t total = 0;
  for (uint64_t size : part_sizes) {
    starts.push_back(total);
    total += size;
  }
  return [starts, part_sizes, total, read_part](uint64_t offset, void* buffer, size_t size) {
    if (offset > total || size > total - offset) return false;
    auto* out = static_cast<uint8_t*>(buffer);
    size_t part = size_t(std::upper_bound(starts.begin(), starts.end(), offset) - starts.begin()) - 1;
    while (size) {
      if (part >= part_sizes.size()) return false;
      const uint64_t within = offset - starts[part];
      const size_t take = size_t(std::min<uint64_t>(size, part_sizes[part] - within));
      if (take && !read_part(part, within, out, take)) return false;
      out += take;
      offset += take;
      size -= take;
      ++part;
    }
    return true;
  };
}

// ---------------------------------------------------------------------------------------------------------------
// GDFX

bool HasGdfx(const ReadFn& read, uint64_t image_size, uint64_t* game_offset) {
  for (uint64_t base : kGameOffsets) {
    char magic[kMagicSize];
    if (base + 33 * kSector > image_size || !read(base + 32 * kSector, magic, kMagicSize)) continue;
    if (std::memcmp(magic, kMagic, kMagicSize) == 0) {
      if (game_offset) *game_offset = base;
      return true;
    }
  }
  return false;
}

bool ParseGdfx(const ReadFn& read, uint64_t image_size, std::vector<ImageFile>* files, std::string* error) {
  files->clear();
  uint64_t base = 0;
  if (!HasGdfx(read, image_size, &base)) return *error = "no Xbox 360 disc file system (GDFX) in the image", false;
  uint8_t descriptor[kMagicSize + 8];
  if (!read(base + 32 * kSector, descriptor, sizeof(descriptor))) return *error = "the image cannot be read", false;

  struct Directory {
    uint32_t sector, size;
    std::string prefix;
  };
  std::vector<Directory> pending = {{Le32(descriptor + 20), Le32(descriptor + 24), ""}};
  std::unordered_set<uint32_t> seen;  // a damaged image must not send the walk round in a loop
  std::vector<uint8_t> buffer;
  while (!pending.empty()) {
    const Directory dir = std::move(pending.back());
    pending.pop_back();
    if (!dir.size) continue;  // an empty folder
    const uint64_t at = base + uint64_t(dir.sector) * kSector;
    if (dir.size > kMaxDirectorySize || at + dir.size > image_size || !seen.insert(dir.sector).second) {
      return *error = "a folder of the disc is damaged (" + dir.prefix + ")", false;
    }
    buffer.resize(dir.size);
    if (!read(at, buffer.data(), buffer.size())) return *error = "the image cannot be read", false;
    // The entries of one folder form a binary tree; offsets count 4-byte units from the start of the folder.
    std::vector<uint32_t> nodes = {0};
    std::unordered_set<uint32_t> visited;
    while (!nodes.empty()) {
      const uint64_t o = uint64_t(nodes.back()) * 4;
      nodes.pop_back();
      if (o + 14 > buffer.size()) return *error = "a folder entry is out of bounds (" + dir.prefix + ")", false;
      const uint8_t* e = buffer.data() + o;
      const uint16_t left = Le16(e), right = Le16(e + 2);
      if (left == 0xFFFF && right == 0xFFFF) continue;  // padding: an empty folder's single entry
      if (!visited.insert(uint32_t(o)).second || o + 14 + e[13] > buffer.size()) {
        return *error = "a folder entry is damaged (" + dir.prefix + ")", false;
      }
      const uint32_t sector = Le32(e + 4), size = Le32(e + 8);
      const uint8_t attributes = e[12];
      const std::string name(reinterpret_cast<const char*>(e + 14), e[13]);
      if (!ValidName(name)) return *error = "a file name on the disc is invalid (" + dir.prefix + ")", false;
      if (left) nodes.push_back(left);
      if (right) nodes.push_back(right);
      const std::string path = dir.prefix + name;
      if (attributes & 0x10) {
        pending.push_back({sector, size, path + "/"});
        continue;
      }
      const uint64_t offset = base + uint64_t(sector) * kSector;
      if (offset > image_size || size > image_size - offset) {
        return *error = "the image is shorter than the disc says (" + path + "): an incomplete copy or a missing part",
               false;
      }
      if (files->size() >= kMaxFiles) return *error = "the disc lists too many files", false;
      files->push_back({path, offset, size});
    }
  }
  if (files->empty()) return *error = "the disc has no files", false;
  std::sort(files->begin(), files->end(), [](const ImageFile& a, const ImageFile& b) { return a.path < b.path; });
  return true;
}

// ---------------------------------------------------------------------------------------------------------------
// STFS

bool ReadStfsInfo(const std::vector<uint8_t>& d, StfsInfo* info) {
  if (d.size() < 0x1000) return false;
  info->magic.assign(reinterpret_cast<const char*>(d.data()), 4);
  if (info->magic != "LIVE" && info->magic != "PIRS") return false;
  info->media_id = Be32(&d[0x354]);
  info->title_id = Be32(&d[0x360]);
  return true;
}

// The read-only STFS layout, as prepare_update.py reads it (the same arithmetic, checked against its output).
bool ReadStfsFiles(const std::vector<uint8_t>& d, const std::vector<std::string>& wanted,
                   std::vector<StfsFile>* files, std::string* error) {
  constexpr uint64_t kBlock = 0x1000;
  files->clear();
  StfsInfo info;
  if (!ReadStfsInfo(d, &info)) return *error = "not a LIVE/PIRS package", false;
  const uint64_t start = (uint64_t(Be32(&d[0x340])) + kBlock - 1) & ~(kBlock - 1);
  const uint64_t tables = (d[0x37B] & 1) ? 1 : 2;  // hash tables per level
  const uint32_t table_blocks = Le16(&d[0x37C]);
  const uint32_t table_start = Le24(&d[0x37E]);
  const auto phys = [&](uint64_t n) {
    uint64_t q = n + (n / 0xAA + 1) * tables;
    if (n >= 0xAA) q += (n / 0x70E4 + 1) * tables;
    return start + q * kBlock;
  };
  bool bounds_ok = true;
  const auto block = [&](uint64_t n) -> const uint8_t* {
    const uint64_t at = phys(n);
    if (at + kBlock > d.size()) {
      bounds_ok = false;
      return nullptr;
    }
    return d.data() + at;
  };
  const auto next_block = [&](uint64_t n) -> uint32_t {
    const uint64_t group = n - n % 0xAA;
    const uint64_t e = phys(group) - tables * kBlock + (n % 0xAA) * 0x18;
    if (phys(group) < tables * kBlock || e + 0x18 > d.size()) {
      bounds_ok = false;
      return 0;
    }
    return Be24(&d[e + 0x15]);
  };

  std::vector<uint8_t> entries;
  if (table_blocks == 0 || table_blocks > 1024) return *error = "the package's file table is damaged", false;
  for (uint32_t i = 0, n = table_start; i < table_blocks; ++i) {
    const uint8_t* b = block(n);
    if (!b) return *error = "the package's file table is out of bounds", false;
    entries.insert(entries.end(), b, b + kBlock);
    n = next_block(n);
  }
  for (size_t o = 0; o + 0x40 <= entries.size(); o += 0x40) {
    const uint8_t* e = entries.data() + o;
    const uint8_t flags = e[0x28];
    const std::string name(reinterpret_cast<const char*>(e), flags & 0x3F);
    if (name.empty()) break;
    if (flags & 0x80) continue;  // a folder
    if (Be16(e + 0x32) != 0xFFFF) continue;  // not in the root folder
    if (!wanted.empty() && std::find(wanted.begin(), wanted.end(), name) == wanted.end()) continue;
    const uint64_t size = Be32(e + 0x34);
    uint32_t current = Le24(e + 0x2F);
    StfsFile file;
    file.name = name;
    file.data.reserve(size_t(size));
    const uint64_t count = (size + kBlock - 1) / kBlock;
    if (count > d.size() / kBlock) return *error = "a file of the package is larger than the package: " + name, false;
    for (uint64_t i = 0; i < count; ++i) {
      const uint8_t* b = block((flags & 0x40) ? current + i : current);
      if (!b) return *error = "a file of the package is out of bounds: " + name, false;
      const size_t take = size_t(std::min<uint64_t>(kBlock, size - file.data.size()));
      file.data.insert(file.data.end(), b, b + take);
      if (!(flags & 0x40)) current = next_block(current);
      if (!bounds_ok) return *error = "a block chain of the package is damaged: " + name, false;
    }
    files->push_back(std::move(file));
  }
  return true;
}

}  // namespace rex::filesystem::xbox_image

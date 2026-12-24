// Installing from the user's own files (see fc3_install.h).

#include "fc3_install.h"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include <rex/filesystem.h>
#include <rex/filesystem/devices/image_device.h>
#include <rex/filesystem/devices/pack_device.h>
#include <rex/filesystem/xbox_image.h>
#include <rex/logging.h>
#include <rex/string.h>

namespace fc3::install {
namespace {

namespace xi = rex::filesystem::xbox_image;

// The disc this port's code was recompiled from, and its Title Update 5 (prepare_update.py: MEDIA, TITLE).
constexpr uint32_t kTitleId = 0x5553088C;
constexpr uint32_t kMediaId = 0x003B8D49;
constexpr uint64_t kMaxPackage = 64ull << 20;
// Written next to the patch files taken from a package: "<package name> <package size>". Without it, patch files
// in update/ were put there by hand (prepare_update.py, maybe with --icons) and are never replaced.
constexpr char kStamp[] = "patch.source";

struct Note {
  bool error;
  std::string text;
};
std::vector<Note> notes;

void Info(std::string text) { notes.push_back({false, std::move(text)}); }
void Error(std::string text) { notes.push_back({true, std::move(text)}); }

bool ReadAll(const std::filesystem::path& path, std::vector<uint8_t>* data) {
  std::error_code ec;
  const uint64_t size = std::filesystem::file_size(path, ec);
  if (ec || size > kMaxPackage) return false;
  data->resize(size_t(size));
  std::FILE* f = rex::filesystem::OpenFile(path, "rb");
  if (!f) return false;
  const bool ok = std::fread(data->data(), 1, data->size(), f) == data->size();
  std::fclose(f);
  return ok;
}

bool WriteAll(const std::filesystem::path& path, const void* data, size_t size) {
  std::FILE* f = rex::filesystem::OpenFile(path, "wb");
  if (!f) return false;
  const bool ok = std::fwrite(data, 1, size, f) == size;
  return std::fclose(f) == 0 && ok;
}

bool LooksLikePackage(const std::filesystem::path& path) {
  std::error_code ec;
  const std::string name = rex::path_to_utf8(path.filename());
  if (!std::filesystem::is_regular_file(path, ec) || name.rfind("patch.", 0) == 0) return false;
  const uint64_t size = std::filesystem::file_size(path, ec);
  if (ec || size < 0x1000 || size > kMaxPackage) return false;
  char magic[4] = {};
  std::FILE* f = rex::filesystem::OpenFile(path, "rb");
  if (!f) return false;
  const bool read = std::fread(magic, 1, 4, f) == 4;
  std::fclose(f);
  const std::string m(magic, 4);
  return read && (m == "LIVE" || m == "PIRS");
}

#if defined(FC3_GAME_FC4)
// The disc the code was recompiled from (docs/HANDOFF-ARCHIVE.md: header of game.xex).
constexpr uint32_t kDiscTitle = 0x555308CA;
constexpr uint32_t kDiscMedia = 0x09D5655A;
constexpr uint32_t kDiscVersion = 0x00000003;  // 0.0.0.3

uint32_t Be32(const uint8_t* p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
}

// Compares the execution info in the header of the image's game.xex with the disc above. Another edition (or the
// Far Cry 3 ISO) mounts fine but cannot run on this code.
bool IsOurDisc(const std::filesystem::path& image, std::string* why) {
  const auto parts = xi::FindParts(image);
  std::vector<std::unique_ptr<rex::filesystem::PackStorage>> storages;
  std::vector<uint64_t> sizes;
  uint64_t total = 0;
  for (const auto& part : parts) {
    std::error_code ec;
    const uint64_t size = std::filesystem::file_size(part, ec);
    auto storage = rex::filesystem::PackStorage::Open(part);
    if (ec || !storage) return *why = "cannot be opened", false;
    storages.push_back(std::move(storage));
    sizes.push_back(size);
    total += size;
  }
  const xi::ReadFn read = xi::JoinParts(sizes, [&](size_t part, uint64_t offset, void* buffer, size_t size) {
    return storages[part]->ReadAt(offset, buffer, size);
  });
  std::vector<xi::ImageFile> files;
  if (!xi::ParseGdfx(read, total, &files, why)) return false;
  for (const auto& file : files) {
    if (file.path != "game.xex") continue;
    std::vector<uint8_t> header(size_t(std::min<uint64_t>(file.size, 64 * 1024)));
    if (header.size() < 0x18 || !read(file.offset, header.data(), header.size())) break;
    if (std::string(header.begin(), header.begin() + 4) != "XEX2") break;
    const uint32_t count = Be32(&header[0x14]);
    for (uint32_t i = 0; i < count && 0x18 + (size_t(i) + 1) * 8 <= header.size(); ++i) {
      const uint8_t* entry = &header[0x18 + size_t(i) * 8];
      if (Be32(entry) != 0x00040006) continue;  // execution info: media, version, base version, title
      const size_t at = Be32(entry + 4);
      if (at + 16 > header.size()) break;
      const uint32_t media = Be32(&header[at]), version = Be32(&header[at + 4]), title = Be32(&header[at + 12]);
      if (title == kDiscTitle && media == kDiscMedia && version == kDiscVersion) return true;
      char text[160];
      std::snprintf(text, sizeof(text), "title %08X, media %08X, version %08X; this port needs %08X, %08X, %08X",
                    title, media, version, kDiscTitle, kDiscMedia, kDiscVersion);
      return *why = text, false;
    }
    break;
  }
  return *why = "no readable game.xex on the disc", false;
}
#endif

}  // namespace

std::filesystem::path FindGameImage(const std::filesystem::path& folder) {
  const auto images = rex::filesystem::ImageDevice::FindImages(folder);
  for (const auto& image : images) {
    if (rex::filesystem::ImageDevice::IsImage(image)) {
#if defined(FC3_GAME_FC4)
      std::string why;
      if (!IsOurDisc(image, &why)) {
        Error("disc image skipped: " + rex::path_to_utf8(image) + " (" + why + ")");
        continue;
      }
#endif
      Info("game disc image: " + rex::path_to_utf8(image) + " (read in place)");
      if (images.size() > 1) Info("more than one image in the folder; using the first one by name");
      return image;
    }
    Error("not an Xbox 360 disc image, or a part is missing: " + rex::path_to_utf8(image));
  }
  return {};
}

void PrepareTitleUpdate(const std::filesystem::path& exe_folder) {
  if (exe_folder.empty()) return;
  const auto out = exe_folder / "update";
  std::error_code ec;
  std::vector<std::filesystem::path> candidates;
  for (const auto& folder : {exe_folder, out}) {
    for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
      if (LooksLikePackage(entry.path())) candidates.push_back(entry.path());
    }
  }
  if (candidates.empty()) return;  // nothing to do: update/patch.* as before, or no title update at all

  std::vector<uint8_t> package;
  for (const auto& path : candidates) {
    const std::string name = rex::path_to_utf8(path.filename());
    xi::StfsInfo info;
    if (!ReadAll(path, &package) || !xi::ReadStfsInfo(package, &info)) {
      Error("title update " + name + ": cannot be read");
      continue;
    }
    if (info.title_id != kTitleId || info.media_id != kMediaId) {
      char ids[64];
      std::snprintf(ids, sizeof(ids), "title %08X, media %08X", info.title_id, info.media_id);
      Info("title update " + name + " is for another disc (" + ids + "; this port needs media 003B8D49): skipped");
      continue;
    }
    const std::string source = name + " " + std::to_string(package.size());
    const bool have = std::filesystem::is_regular_file(out / "patch.dat", ec) &&
                      std::filesystem::is_regular_file(out / "patch.fat", ec);
    std::vector<uint8_t> stamp;
    const bool stamped = ReadAll(out / kStamp, &stamp);
    if (have && !stamped) {
      Info("update/patch.dat + patch.fat were prepared on a PC: kept, package " + name + " not used");
      return;
    }
    if (have && std::string(stamp.begin(), stamp.end()) == source) {
      Info("title update: update/patch.* already taken from " + name);
      return;
    }
    std::vector<xi::StfsFile> files;
    std::string error;
    if (!xi::ReadStfsFiles(package, {"patch.dat", "patch.fat"}, &files, &error) || files.size() != 2) {
      Error("title update " + name + ": " + (error.empty() ? "no patch.dat/patch.fat inside" : error));
      continue;
    }
    std::filesystem::create_directories(out, ec);
    // Written under temporary names, then renamed: a power cut leaves the old files or none, never half a file.
    bool ok = true;
    for (const auto& file : files) {
      auto temp = out / (file.name + ".tmp");
      ok = ok && WriteAll(temp, file.data.data(), file.data.size());
    }
    for (const auto& file : files) {
      if (!ok) break;
      std::filesystem::remove(out / file.name, ec);
      std::filesystem::rename(out / (file.name + ".tmp"), out / file.name, ec);
      ok = !ec;
    }
    ok = ok && WriteAll(out / kStamp, source.data(), source.size());
    if (!ok) {
      Error("title update: update/patch.* could not be written (SD card full or read-only?)");
      return;
    }
    Info("title update: update/patch.dat (" + std::to_string(files[0].data.size()) + " B) and patch.fat taken from " +
         name);
    return;
  }
}

void FlushLog() {
  for (const auto& note : notes) {
    if (note.error) {
      REXLOG_ERROR("[install] {}", note.text);
    } else {
      REXLOG_INFO("[install] {}", note.text);
    }
  }
  notes.clear();
}

}  // namespace fc3::install

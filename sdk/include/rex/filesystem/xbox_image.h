/**
 * @file        rex/filesystem/xbox_image.h
 * @brief       Xbox 360 disc images (GDFX/XISO) and title update packages (STFS), read in place
 *
 * fc3-switch (2026-12-21): the port reads the game straight from the user's ISO and takes the title update's
 * patch.dat/patch.fat straight from the update package, instead of asking for both to be unpacked on a PC.
 *
 * Kept free of ReXGlue types (only the standard library) so tools/test_xbox_image.cpp can check it on a PC against
 * the real ISO and the extracted copy, byte for byte.
 *
 *  - GDFX: the file system of Xbox 360 game discs. A volume descriptor ("MICROSOFT*XBOX*MEDIA" at sector 32 of the
 *    game partition) points to the root directory; a directory is a binary tree of entries (left, right, start
 *    sector, size, attributes, name). Every file is one contiguous run of 2 KB sectors, so a file is just an
 *    (offset, size) range of the image. Same layout xenia's / ReXGlue's DiscImageDevice reads, but here through
 *    positional reads instead of a memory map of the whole image (Horizon has no file mmap: mapped_memory_switch.cpp).
 *  - FAT32 cannot hold a file of 4 GB or more, and the Far Cry 3 ISO is 8.7 GB. The one supported install is the
 *    ISO copied as one file with DBI over MTP: on FAT32 DBI stores it as a folder X.iso/ holding 00, 01, ...
 *    (Horizon's concatenation-file layout). With the folder's archive bit set the system shows it as one file;
 *    without it this code reads the parts as one. Other split layouts are not accepted.
 *  - STFS (LIVE/PIRS): the title update package. Read-only layout only, as prepare_update.py reads it
 *    (Gibbed.Dunia2 / Free60 notes): a file is a chain of 4 KB blocks with hash tables between groups of blocks.
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace rex::filesystem::xbox_image {

// Exactly `size` bytes at `offset` of the image, or false.
using ReadFn = std::function<bool(uint64_t offset, void* buffer, size_t size)>;

struct ImageFile {
  std::string path;  // '/'-separated, relative to the disc root
  uint64_t offset = 0;  // byte offset in the whole (joined) image
  uint64_t size = 0;
};

// The parts of an image, in order: {path} for a file, 00, 01, ... for a concatenation folder; empty otherwise.
std::vector<std::filesystem::path> FindParts(const std::filesystem::path& path);

// One image read across its parts: `part_sizes` in order, `read_part` reads within one part. Reads that cross a
// part boundary are split. The returned function is as thread-safe as `read_part`.
ReadFn JoinParts(std::vector<uint64_t> part_sizes,
                 std::function<bool(size_t part, uint64_t offset, void* buffer, size_t size)> read_part);

// `name` if it names a disc image ("X.iso", a file or a concatenation folder), empty otherwise.
std::filesystem::path ImageBaseName(const std::filesystem::path& name);

// True if the image's game partition carries a GDFX volume descriptor (reads 2 KB).
bool HasGdfx(const ReadFn& read, uint64_t image_size, uint64_t* game_offset = nullptr);

// Every file of the disc (directories are implied by the paths). False with `error` set on a damaged image.
bool ParseGdfx(const ReadFn& read, uint64_t image_size, std::vector<ImageFile>* files, std::string* error);

struct StfsFile {
  std::string name;
  std::vector<uint8_t> data;
};
struct StfsInfo {
  std::string magic;     // "LIVE" / "PIRS"
  uint32_t title_id = 0;
  uint32_t media_id = 0;
};

// Reads the package header only (title and media ID); false if it is not a LIVE/PIRS package.
bool ReadStfsInfo(const std::vector<uint8_t>& package, StfsInfo* info);
// The files of the package's root folder whose names are in `wanted` (all files if `wanted` is empty).
bool ReadStfsFiles(const std::vector<uint8_t>& package, const std::vector<std::string>& wanted,
                   std::vector<StfsFile>* files, std::string* error);

}  // namespace rex::filesystem::xbox_image

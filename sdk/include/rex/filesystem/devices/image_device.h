/**
 * @file        rex/filesystem/devices/image_device.h
 * @brief       Read-only game data served straight from an Xbox 360 disc image (ISO), one file or a FAT32 concatenation folder
 *
 * fc3-switch (2026-12-21). The game's disc is read in place: no extraction on a PC, no copy on the console.
 * A disc image already is what the asset pack (pack_device.h) builds on first boot: every file is one contiguous
 * range of one big file, so the pack's entry and file classes serve it as they are, with the GDFX directory
 * (xbox_image.h) in place of the .nxidx index. Each open file keeps the pack's 64 KB read window, and the image
 * stays open, so a file open costs no SD card access at all.
 *
 * The ISO is copied with DBI over MTP; on FAT32 (no file of 4 GB or more) that is a folder of parts 00, 01, ...:
 * see xbox_image.h FindParts.
 */

#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include <rex/filesystem/devices/pack_device.h>

namespace rex::filesystem {

class ImageDevice : public PackDevice {
 public:
  ImageDevice(const std::string_view mount_path, const std::filesystem::path& image);

  // True if `path` (a file or a concatenation folder) is an Xbox 360 disc image:
  // all its parts are there and the game partition has a GDFX volume descriptor. Reads 2 KB.
  static bool IsImage(const std::filesystem::path& path);
  // The disc images in `folder` (by name: *.iso, a file or a concatenation folder), sorted.
  static std::vector<std::filesystem::path> FindImages(const std::filesystem::path& folder);

  bool Initialize() override;

 private:
  std::filesystem::path image_;
};

}  // namespace rex::filesystem

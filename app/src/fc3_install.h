// Installing from the user's own files with nothing to prepare on a PC (fc3-switch, 2026-12-21).
//
// - The game disc: the ISO next to the executable, copied as one file with DBI over MTP (on FAT32 DBI stores it as
//   a folder of parts 00, 01, ...), is read in place by the SDK's ImageDevice. Nothing is extracted or copied.
// - The title update: the game reads TU5's patch.dat/patch.fat from UPDATE:\. They are taken out of the title
//   update package itself (tu00000004_00000000, an STFS package) into update/ on first start, once (3.4 MB).
//   This replaces prepare_update.py; its optional --icons step is not done here.
//
// Both run in OnConfigurePaths, before logging starts; what they did is logged by FlushLog().

#pragma once

#include <filesystem>

namespace fc3::install {

// The game's disc image in `folder` (see ImageDevice::FindImages), or empty. Far Cry 4: only the disc this port was
// recompiled from (title, media and version in game.xex); any other image is skipped with an error in the log.
std::filesystem::path FindGameImage(const std::filesystem::path& folder);

// Finds the Title Update 5 package for our disc (title 5553088C, media 003B8D49) in `exe_folder` or
// `exe_folder`/update and writes update/patch.dat + patch.fat from it if they are not there yet. Existing patch
// files that did not come from a package (prepare_update.py's) are kept as they are.
void PrepareTitleUpdate(const std::filesystem::path& exe_folder);

// Logs what the two above did (call once logging is up).
void FlushLog();

}  // namespace fc3::install

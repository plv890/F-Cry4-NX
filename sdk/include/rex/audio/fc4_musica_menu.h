// Music of the startup menu: the main menu theme of Far Cry 4, played straight from the user's own sound.dat.
#pragma once

#include <atomic>
#include <filesystem>
#include <memory>

namespace rex::audio::fc4 {

// Plays from construction to destruction, looping. Without the files (or with another edition of them) it stays silent.
// The destructor fades out, waits for the thread and closes audout, so that the game can open it afterwards.
class MusicaMenu {
 public:
  explicit MusicaMenu(const std::filesystem::path& juego);
  ~MusicaMenu();
  void Apagar();  // starts the fade out and returns at once
  MusicaMenu(const MusicaMenu&) = delete;
  MusicaMenu& operator=(const MusicaMenu&) = delete;

 private:
  void Hilo();
  struct Interno;
  std::unique_ptr<Interno> d_;
};

}  // namespace rex::audio::fc4

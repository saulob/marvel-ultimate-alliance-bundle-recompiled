#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "mods.h"
#include "zip_overlay.h"

// Puts mod files into the games' ZIP archives without changing them. MUA1 and Gold Edition keep most files twice or
// more: as entries of the archive and inside its .fb packages, which hold everything a level or a hero loads at once.
// A mod names the file; every copy of it is replaced here.
namespace mua::mods {

// An .fb package is a plain sequence of files: name[128], type[64], little-endian size, data.
inline constexpr size_t kPackageNameSize = 128;
inline constexpr size_t kPackageHeaderSize = kPackageNameSize + 64 + 4;

// The names of the files in a package, lower case; empty when it isn't one.
std::optional<std::vector<std::string>> PackageNames(std::span<const uint8_t> package);

// The package with the files in `replacements` (by lower-case name) in place of its own.
std::optional<std::vector<uint8_t>> RebuildPackage(std::span<const uint8_t> package,
                                                   const std::map<std::string, std::vector<uint8_t>>& replacements);

struct ArchiveResult {
  // The replacement for the end of the archive: read [0, prefix_size) from the archive and the rest from `tail`.
  std::filesystem::path tail;
  uint64_t prefix_size = 0;
  uint64_t tail_size = 0;
  size_t entries = 0;   // entries replaced
  size_t packages = 0;  // .fb packages rebuilt
  size_t added = 0;     // new entries
  bool reused = false;  // built on an earlier start
  std::string error;

  bool changed() const { return !tail.empty(); }
};

// An archive's directory and the files of its packages. Reading the packages takes seconds the first time; the list is
// kept in `cache_dir` as long as the archive stays the same.
class Archive {
 public:
  // `error` is set when this returns nothing.
  static std::optional<Archive> Open(const std::filesystem::path& file, const std::filesystem::path& cache_dir,
                                     std::string& error);

  bool Holds(const std::string& path) const;

  // Replaces every copy of `files` this archive holds and adds the ones in `added`.
  ArchiveResult Apply(std::span<const ModFile* const> files, std::span<const ModFile* const> added) const;

 private:
  std::filesystem::path file_;
  std::filesystem::path cache_dir_;
  std::string identity_;
  zip::Directory directory_;
  std::map<std::string, size_t> entries_;                  // folded name -> directory entry
  std::map<std::string, std::vector<size_t>> packaged_;    // file in a package -> the packages' directory entries
};

}  // namespace mua::mods

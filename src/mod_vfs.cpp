#include "mod_vfs.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <rex/filesystem.h>
#include <rex/filesystem/entry.h>
#include <rex/filesystem/file.h>
#include <rex/filesystem/vfs.h>
#include <rex/logging.h>

#include "mod_archive.h"
#include "path_utf8.h"

namespace mua::mods {
namespace {

namespace fs = std::filesystem;
using rex::X_STATUS;
using rex::filesystem::Entry;
using rex::filesystem::File;
using rex::filesystem::FileAccess;

constexpr uint32_t kWriteAccess = FileAccess::kGenericWrite | FileAccess::kFileWriteData | FileAccess::kFileAppendData;
constexpr uint32_t kReadAccess = FileAccess::kGenericRead | FileAccess::kFileReadData;

// Every archive a game loads its files from; new files go into the first.
std::vector<std::string_view> ArchivesOf(GameId game) {
  switch (game) {
    case GameId::kMua1:
      return {"z/assetsfb.wad"};
    case GameId::kMua1Gold:
      return {"z/assetsfb.zip", "muadlc_content.zip", "muadlc_titleupdate.zip"};
    case GameId::kMua2:
      break;
  }
  return {};
}

// What the game reads: the first `first_size` bytes of one file on the PC, then all of another.
struct Source {
  fs::path first;
  uint64_t first_size = 0;
  fs::path second;
  uint64_t second_size = 0;

  uint64_t size() const { return first_size + second_size; }
};

class SourceFile final : public File {
 public:
  SourceFile(uint32_t file_access, Entry* entry, const Source& source)
      : File(file_access, entry), source_(source), first_(source.first, std::ios::binary) {
    if (source.second_size > 0) {
      second_.open(source.second, std::ios::binary);
    }
  }

  bool ok() const { return first_.is_open() && (source_.second_size == 0 || second_.is_open()); }

  void Destroy() override { delete this; }

  X_STATUS ReadSync(std::span<uint8_t> buffer, size_t byte_offset, size_t* out_bytes_read) override {
    *out_bytes_read = 0;
    if (!(file_access_ & kReadAccess)) {
      return X_STATUS_ACCESS_DENIED;
    }
    if (byte_offset >= source_.size()) {
      return X_STATUS_END_OF_FILE;
    }
    buffer = buffer.first(size_t(std::min<uint64_t>(buffer.size(), source_.size() - byte_offset)));
    size_t head = 0;
    if (byte_offset < source_.first_size) {
      head = size_t(std::min<uint64_t>(buffer.size(), source_.first_size - byte_offset));
    }
    const std::lock_guard lock(mutex_);
    if (!Read(first_, byte_offset, buffer.first(head)) ||
        !Read(second_, byte_offset + head - source_.first_size, buffer.subspan(head))) {
      return X_STATUS_UNSUCCESSFUL;
    }
    *out_bytes_read = buffer.size();
    return X_STATUS_SUCCESS;
  }

  X_STATUS WriteSync(std::span<const uint8_t>, size_t, size_t* out_bytes_written) override {
    *out_bytes_written = 0;
    return X_STATUS_ACCESS_DENIED;
  }

 private:
  static bool Read(std::ifstream& file, uint64_t offset, std::span<uint8_t> out) {
    if (out.empty()) {
      return true;
    }
    file.clear();
    file.seekg(std::streamoff(offset));
    file.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size()));
    return size_t(file.gcount()) == out.size();
  }

  const Source source_;
  std::mutex mutex_;
  std::ifstream first_;
  std::ifstream second_;
};

class SourceEntry final : public Entry {
 public:
  // `like` gives the attributes and times: the entry this one replaces, or any file of the game for a new one.
  SourceEntry(Entry* parent, std::string_view path, const Entry& like, Source source)
      : Entry(like.device(), parent, path), source_(std::move(source)) {
    attributes_ = like.attributes();
    size_ = size_t(source_.size());
    allocation_size_ = size_;
    create_timestamp_ = like.create_timestamp();
    access_timestamp_ = like.access_timestamp();
    write_timestamp_ = like.write_timestamp();
  }

  X_STATUS Open(uint32_t desired_access, File** out_file) override {
    if (desired_access & kWriteAccess) {
      return X_STATUS_ACCESS_DENIED;
    }
    auto file = std::make_unique<SourceFile>(desired_access, this, source_);
    if (!file->ok()) {
      REXLOG_ERROR("Mods: {} is gone", Utf8(source_.second_size ? source_.second : source_.first));
      return X_STATUS_NO_SUCH_FILE;
    }
    *out_file = file.release();
    return X_STATUS_SUCCESS;
  }

 private:
  const Source source_;
};

// Entry::children_ is protected; see hd_text_vfs.cpp.
struct ChildrenAccess : Entry {
  static std::vector<std::unique_ptr<Entry>> Entry::*Member() { return &ChildrenAccess::children_; }
};

class GameVolume {
 public:
  explicit GameVolume(rex::filesystem::VirtualFileSystem* vfs)
      : vfs_(vfs), xex_(vfs->ResolvePath("game:\\default.xex")) {}

  bool ok() const { return xex_ && xex_->parent(); }

  Entry* Find(std::string_view path) const {
    std::string guest = "game:\\" + std::string(path);
    std::ranges::replace(guest, '/', '\\');
    return vfs_->ResolvePath(guest);
  }

  bool Replace(Entry* entry, Source source) {
    if (!entry->parent()) {
      return false;
    }
    auto& siblings = entry->parent()->*ChildrenAccess::Member();
    const auto slot = std::ranges::find_if(siblings, [&](const std::unique_ptr<Entry>& e) { return e.get() == entry; });
    if (slot == siblings.end()) {
      return false;
    }
    auto replacement = std::make_unique<SourceEntry>(entry->parent(), entry->path(), *entry, std::move(source));
    *slot = std::move(replacement);
    return true;
  }

  // The folder must be one the game has.
  bool Add(std::string_view path, Source source) {
    const size_t slash = path.rfind('/');
    Entry* folder = slash == std::string_view::npos ? nullptr : Find(path.substr(0, slash));
    if (!folder || !(folder->attributes() & rex::filesystem::kFileAttributeDirectory)) {
      return false;
    }
    const std::string full = folder->path() + "\\" + std::string(path.substr(slash + 1));
    auto entry = std::make_unique<SourceEntry>(folder, full, *xex_, std::move(source));
    (folder->*ChildrenAccess::Member()).push_back(std::move(entry));
    return true;
  }

 private:
  rex::filesystem::VirtualFileSystem* vfs_;
  Entry* xex_;
};

Source WholeFile(const fs::path& file) {
  std::error_code ec;
  const uint64_t size = fs::file_size(file, ec);
  return {file, ec ? 0 : size, {}, 0};
}

long long MillisecondsSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace

void InstallMods(rex::filesystem::VirtualFileSystem* vfs, GameId game, const fs::path& game_dir,
                 const fs::path& cache_dir, std::span<const Mod> mods) {
  std::string on;
  for (const Mod& mod : mods) {
    if (mod.enabled) {
      on += (on.empty() ? "" : ", ") + mod.name + (mod.version.empty() ? "" : " " + mod.version);
    }
  }
  REXLOG_INFO("Mods: {} installed | on, highest priority first: {}", mods.size(), on.empty() ? "none" : on);
  size_t overridden = 0;
  const std::vector<ModFile> files = ActiveFiles(mods, &overridden);
  if (files.empty() || !vfs) {
    std::error_code ec;
    fs::remove_all(cache_dir, ec);
    return;
  }
  const auto start = std::chrono::steady_clock::now();
  GameVolume volume(vfs);
  if (!volume.ok()) {
    REXLOG_ERROR("Mods: the game volume is not mounted; no mod files loaded");
    return;
  }

  // Loose files first. A new file is loose when its folder is on the disc, as sounds and movies are.
  size_t loose = 0;
  std::vector<const ModFile*> packed;
  const std::vector<std::string_view> archive_names = ArchivesOf(game);
  for (const ModFile& file : files) {
    Entry* entry = volume.Find(file.path);
    const bool done = entry ? !(entry->attributes() & rex::filesystem::kFileAttributeDirectory) &&
                                  volume.Replace(entry, WholeFile(file.file))
                            : volume.Add(file.path, WholeFile(file.file));
    if (done) {
      ++loose;
    } else {
      packed.push_back(&file);
    }
  }

  struct Opened {
    std::string_view name;
    Archive archive;
  };
  std::vector<Opened> archives;
  if (!packed.empty()) {
    for (const std::string_view name : archive_names) {
      std::string error;
      if (auto archive = Archive::Open(game_dir / name, cache_dir, error)) {
        archives.push_back({name, std::move(*archive)});
      } else {
        REXLOG_WARN("Mods: {} {}; its files stay the game's", name, error);
      }
    }
  }
  std::vector<const ModFile*> added;
  for (const ModFile* file : packed) {
    if (std::ranges::none_of(archives, [&](const Opened& opened) { return opened.archive.Holds(file->path); })) {
      added.push_back(file);
      REXLOG_INFO("Mods: {} from {} is not a file of this game{}", file->path, file->mod,
                  archives.empty() ? "; left out" : "; added as a new one");
    }
  }
  for (size_t i = 0; i < archives.size(); ++i) {
    const auto& [name, archive] = archives[i];
    const ArchiveResult result =
        archive.Apply(packed, i == 0 ? std::span<const ModFile* const>(added) : std::span<const ModFile* const>());
    if (!result.error.empty()) {
      REXLOG_ERROR("Mods: {}: {}; its files stay the game's", name, result.error);
      continue;
    }
    if (!result.changed()) {
      continue;
    }
    Entry* entry = volume.Find(name);
    if (!entry || !volume.Replace(entry, {game_dir / name, result.prefix_size, result.tail, result.tail_size})) {
      REXLOG_ERROR("Mods: {} is not on the game volume; its files stay the game's", name);
      continue;
    }
    REXLOG_INFO("Mods: {}: {} files replaced, {} packages rebuilt, {} new files, {} KB{}", name, result.entries,
                result.packages, result.added, result.tail_size / 1024, result.reused ? " (from the last start)" : "");
  }
  REXLOG_INFO("Mods: {} files, {} of them loose, {} overridden by a mod with a higher priority | {} ms", files.size(),
              loose, overridden, MillisecondsSince(start));
}

}  // namespace mua::mods

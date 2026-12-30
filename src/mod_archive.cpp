#include "mod_archive.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <utility>

#include "path_utf8.h"
#include "updater/third_party/miniz/miniz.h"

namespace mua::mods {
namespace {

namespace fs = std::filesystem;

// Part of every cache file's first line: raise it when what is written changes.
constexpr char kCacheVersion[] = "mua-mods-1";

uint32_t Get32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

struct PackageFile {
  std::string name;
  std::span<const uint8_t> header;
  std::span<const uint8_t> data;
};

std::optional<std::vector<PackageFile>> ParsePackage(std::span<const uint8_t> package) {
  std::vector<PackageFile> files;
  while (!package.empty()) {
    if (package.size() < kPackageHeaderSize) {
      return std::nullopt;
    }
    const uint32_t size = Get32(package.data() + kPackageHeaderSize - 4);
    const auto* name = reinterpret_cast<const char*>(package.data());
    const size_t length = strnlen(name, kPackageNameSize);
    if (length == 0 || length == kPackageNameSize || size > package.size() - kPackageHeaderSize) {
      return std::nullopt;
    }
    files.push_back({zip::FoldedName({name, length}), package.first(kPackageHeaderSize),
                     package.subspan(kPackageHeaderSize, size)});
    package = package.subspan(kPackageHeaderSize + size);
  }
  return files;
}

zip::ReadAt FileReader(std::ifstream& file) {
  return [&file](uint64_t offset, std::span<uint8_t> out) {
    file.clear();
    file.seekg(std::streamoff(offset));
    file.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size()));
    return size_t(file.gcount()) == out.size();
  };
}

std::optional<std::vector<uint8_t>> ReadWhole(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return std::nullopt;
  }
  std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  return in.bad() ? std::nullopt : std::optional(std::move(data));
}

// Runs work(index, reader) for every index on several threads, each with its own handle on the archive. Stops early
// when one returns false.
bool ForEachParallel(const fs::path& archive, size_t count,
                     const std::function<bool(size_t, const zip::ReadAt&)>& work) {
  std::atomic<size_t> next{0};
  std::atomic<bool> ok{true};
  const auto run = [&] {
    std::ifstream file(archive, std::ios::binary);
    const zip::ReadAt read = FileReader(file);
    for (size_t index = next++; ok && index < count; index = next++) {
      if (!file.is_open() || !work(index, read)) {
        ok = false;
      }
    }
  };
  const size_t threads = std::min<size_t>(count, std::clamp(std::thread::hardware_concurrency(), 1u, 8u));
  std::vector<std::thread> workers;
  for (size_t i = 1; i < threads; ++i) {
    workers.emplace_back(run);
  }
  run();
  for (std::thread& worker : workers) {
    worker.join();
  }
  return ok;
}

bool IsPackage(const std::string& folded_name) {
  return folded_name.ends_with(".fb");
}

// Written beside its final name and moved there once complete, so a start that is cut short leaves no half file.
bool WriteText(const fs::path& path, const std::string& text) {
  const fs::path part = path.parent_path() / (path.filename().native() + fs::path(".part").native());
  std::ofstream out(part, std::ios::binary | std::ios::trunc);
  out << text;
  out.close();
  std::error_code ec;
  if (out.fail()) {
    fs::remove(part, ec);
    return false;
  }
  fs::rename(part, path, ec);
  return !ec;
}

std::map<std::string, std::vector<size_t>> ReadIndex(const fs::path& path, const std::string& identity,
                                                     const std::map<std::string, size_t>& entries, bool& found) {
  std::map<std::string, std::vector<size_t>> packaged;
  std::ifstream in(path, std::ios::binary);
  std::string line;
  found = std::getline(in, line) && line == identity;
  bool complete = false;
  while (found && std::getline(in, line)) {
    const size_t tab = line.find('\t');
    if (tab == std::string::npos) {
      complete = line == "end";
      break;
    }
    const auto entry = entries.find(line.substr(0, tab));
    if (entry == entries.end()) {
      break;
    }
    packaged[line.substr(tab + 1)].push_back(entry->second);
  }
  found = found && complete;
  return packaged;
}

}  // namespace

std::optional<std::vector<std::string>> PackageNames(std::span<const uint8_t> package) {
  const auto files = ParsePackage(package);
  if (!files) {
    return std::nullopt;
  }
  std::vector<std::string> names;
  for (const PackageFile& file : *files) {
    names.push_back(file.name);
  }
  return names;
}

std::optional<std::vector<uint8_t>> RebuildPackage(std::span<const uint8_t> package,
                                                   const std::map<std::string, std::vector<uint8_t>>& replacements) {
  const auto files = ParsePackage(package);
  if (!files) {
    return std::nullopt;
  }
  std::vector<uint8_t> out;
  out.reserve(package.size());
  for (const PackageFile& file : *files) {
    const auto it = replacements.find(file.name);
    const std::span<const uint8_t> data = it == replacements.end() ? file.data : std::span(it->second);
    const size_t header = out.size();
    out.insert(out.end(), file.header.begin(), file.header.end());
    for (int byte = 0; byte < 4; ++byte) {
      out[header + kPackageHeaderSize - 4 + size_t(byte)] = uint8_t(data.size() >> (8 * byte));
    }
    out.insert(out.end(), data.begin(), data.end());
  }
  return out;
}

std::optional<Archive> Archive::Open(const fs::path& file, const fs::path& cache_dir, std::string& error) {
  Archive archive;
  archive.file_ = file;
  archive.cache_dir_ = cache_dir;
  std::error_code ec;
  const uint64_t size = fs::file_size(file, ec);
  std::ifstream in(file, std::ios::binary);
  if (ec || !in) {
    error = "cannot be read";
    return std::nullopt;
  }
  std::optional<zip::Directory> directory = zip::ReadDirectory(FileReader(in), size);
  if (!directory) {
    error = "is not a ZIP this port can read";
    return std::nullopt;
  }
  archive.directory_ = std::move(*directory);
  const std::vector<uint8_t>& central = archive.directory_.central;
  archive.identity_ = std::string(kCacheVersion) + " " + std::to_string(size) + " " +
                      std::to_string(mz_crc32(MZ_CRC32_INIT, central.data(), central.size()));
  std::vector<size_t> packages;
  for (size_t i = 0; i < archive.directory_.entries.size(); ++i) {
    const std::string name = zip::FoldedName(archive.directory_.entries[i].name);
    if (archive.entries_.emplace(name, i).second && IsPackage(name)) {
      packages.push_back(i);
    }
  }
  if (packages.empty()) {
    return archive;
  }

  fs::create_directories(cache_dir, ec);
  const fs::path index = cache_dir / (file.filename().native() + fs::path(".index").native());
  bool found = false;
  archive.packaged_ = ReadIndex(index, archive.identity_, archive.entries_, found);
  if (found) {
    return archive;
  }
  archive.packaged_.clear();
  std::vector<std::vector<std::string>> names(packages.size());
  const bool read = ForEachParallel(file, packages.size(), [&](size_t i, const zip::ReadAt& read_at) {
    const auto data = zip::ReadEntry(read_at, archive.directory_.entries[packages[i]]);
    if (!data) {
      return false;
    }
    // A package in another format keeps its own files.
    names[i] = PackageNames(*data).value_or(std::vector<std::string>());
    return true;
  });
  if (!read) {
    error = "holds a damaged package";
    return std::nullopt;
  }
  std::string text = archive.identity_ + "\n";
  for (size_t i = 0; i < packages.size(); ++i) {
    const std::string package = zip::FoldedName(archive.directory_.entries[packages[i]].name);
    for (const std::string& name : std::set<std::string>(names[i].begin(), names[i].end())) {
      archive.packaged_[name].push_back(packages[i]);
      text += package + "\t" + name + "\n";
    }
  }
  WriteText(index, text + "end\n");  // without it the next start reads the packages again
  return archive;
}

bool Archive::Holds(const std::string& path) const {
  return entries_.contains(path) || packaged_.contains(path);
}

ArchiveResult Archive::Apply(std::span<const ModFile* const> files, std::span<const ModFile* const> added) const {
  // One job per entry written: a file as it is, or a package with the files to replace in it.
  struct Job {
    std::string name;
    const ModFile* whole = nullptr;
    size_t package = 0;
    std::vector<const ModFile*> parts;
  };
  ArchiveResult result;
  result.prefix_size = directory_.central_offset;
  std::vector<Job> jobs;
  std::map<size_t, std::vector<const ModFile*>> packages;
  std::set<size_t> replaced;
  std::string key = identity_ + "\n";
  const auto describe = [&](const ModFile& file) {
    std::error_code ec;
    key += file.path + "|" + std::to_string(fs::file_size(file.file, ec)) + "|" +
           std::to_string(fs::last_write_time(file.file, ec).time_since_epoch().count()) + "|" + Utf8(file.file) + "\n";
  };
  for (const ModFile* file : files) {
    if (!Holds(file->path)) {
      continue;
    }
    describe(*file);
    if (const auto entry = entries_.find(file->path); entry != entries_.end()) {
      jobs.push_back({directory_.entries[entry->second].name, file, 0, {}});
      replaced.insert(entry->second);
      ++result.entries;
    }
    if (const auto packaged = packaged_.find(file->path); packaged != packaged_.end()) {
      for (const size_t package : packaged->second) {
        packages[package].push_back(file);
      }
    }
  }
  for (const ModFile* file : added) {
    describe(*file);
    jobs.push_back({file->path, file, 0, {}});
    ++result.added;
  }
  for (auto& [package, parts] : packages) {
    // A mod that brings the whole package has the last word on it.
    if (!replaced.contains(package)) {
      jobs.push_back({directory_.entries[package].name, nullptr, package, std::move(parts)});
      ++result.packages;
    }
  }

  std::error_code ec;
  const fs::path tail = cache_dir_ / (file_.filename().native() + fs::path(".tail").native());
  const fs::path key_file = cache_dir_ / (file_.filename().native() + fs::path(".key").native());
  if (jobs.empty()) {
    fs::remove(key_file, ec);
    fs::remove(tail, ec);
    return result;
  }
  if (const auto saved = ReadWhole(key_file)) {
    const uint64_t size = fs::file_size(tail, ec);
    if (!ec && std::string(saved->begin(), saved->end()) == key + std::to_string(size) + "\n") {
      result.tail = tail;
      result.tail_size = size;
      result.reused = true;
      return result;
    }
  }
  fs::create_directories(cache_dir_, ec);
  fs::remove(key_file, ec);
  std::ofstream out(tail, std::ios::binary | std::ios::trunc);
  zip::OverlayWriter writer(directory_, [&](std::span<const uint8_t> bytes) {
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    return bool(out);
  });
  std::mutex mutex;
  const auto fail = [&](std::string error) {
    const std::lock_guard lock(mutex);
    if (result.error.empty()) {
      result.error = std::move(error);
    }
    return false;
  };
  const bool built = ForEachParallel(file_, jobs.size(), [&](size_t index, const zip::ReadAt& read) {
    const Job& job = jobs[index];
    std::optional<std::vector<uint8_t>> data;
    if (job.whole) {
      data = ReadWhole(job.whole->file);
      if (!data) {
        return fail("cannot read " + Utf8(job.whole->file));
      }
    } else {
      std::map<std::string, std::vector<uint8_t>> replacements;
      for (const ModFile* part : job.parts) {
        auto bytes = ReadWhole(part->file);
        if (!bytes) {
          return fail("cannot read " + Utf8(part->file));
        }
        replacements.emplace(part->path, std::move(*bytes));
      }
      const auto original = zip::ReadEntry(read, directory_.entries[job.package]);
      data = original ? RebuildPackage(*original, replacements) : std::nullopt;
      if (!data) {
        return fail("cannot rebuild " + job.name);
      }
    }
    if (data->size() > UINT32_MAX) {
      return fail(job.name + " is larger than 4 GB");
    }
    const zip::PackedData packed = zip::Pack(std::move(*data), true);
    const std::lock_guard lock(mutex);
    if (!writer.Put(job.name, packed)) {
      if (result.error.empty()) {
        result.error =
            out ? "the mods make it larger than the 4 GB a ZIP can hold" : "cannot write to the cache folder";
      }
      return false;
    }
    return true;
  });
  const bool finished = built && writer.Finish();
  out.close();
  if (!finished || out.fail()) {
    if (result.error.empty()) {
      result.error = "cannot write to the cache folder";
    }
    fs::remove(tail, ec);
    return result;
  }
  result.tail = tail;
  result.tail_size = writer.tail_size();
  WriteText(key_file, key + std::to_string(result.tail_size) + "\n");
  return result;
}

}  // namespace mua::mods

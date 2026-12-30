#include "mods.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <system_error>
#include <utility>

#include <toml++/toml.hpp>

#include "path_utf8.h"
#include "updater/third_party/miniz/miniz.h"
#include "updater/update_paths.h"
#include "updater/update_zip.h"

namespace mua::mods {
namespace {

namespace fs = std::filesystem;

constexpr char kInfoFile[] = "mod.toml";
constexpr char kStagingFolder[] = ".installing";
constexpr char kReplacedFolder[] = ".replaced";

// The top folders of the games' own files. A ZIP that has one of them at its top is the mod itself.
constexpr std::array<std::string_view, 20> kGameFolders = {
    "actors", "automaps",    "conversations", "data",     "dialogs", "effects", "hud",
    "maps",   "models",      "motionpaths",   "movies",   "packages", "plugins", "scripts",
    "shaders", "sounds",     "subtitles",     "textures", "ui",      "z"};

std::string Lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) { return c < 0x80 ? char(std::tolower(c)) : char(c); });
  return text;
}

bool IsGameFolder(std::string_view name) {
  return std::ranges::find(kGameFolders, Lower(std::string(name))) != kGameFolders.end();
}

// Every file of a mod with its path inside it, lower case. Links are left out: they could name anything on the PC.
std::vector<std::pair<std::string, fs::path>> FilesOf(const fs::path& dir) {
  std::vector<std::pair<std::string, fs::path>> files;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
       !ec && it != end; it.increment(ec)) {
    std::error_code file_error;
    if (it->symlink_status(file_error).type() == fs::file_type::regular) {
      files.emplace_back(Lower(Utf8(it->path().lexically_relative(dir).generic_u8string())), it->path());
    }
  }
  std::ranges::sort(files);
  return files;
}

bool IsPlugin(std::string_view path) {
  return path.starts_with(std::string(kPluginFolder) + "/");
}

// Files at a mod's top are its notes and pictures: nothing worth replacing is at the top of the games' own folders.
bool IsGameFile(std::string_view path) {
  return !IsPlugin(path) && !path.starts_with('.') && path.find('/') != std::string_view::npos;
}

std::string_view PluginExtension(PluginPlatform platform) {
  return platform == PluginPlatform::kWindows ? ".dll" : ".so";
}

bool IsPluginFor(std::string_view path, PluginPlatform platform) {
  return IsPlugin(path) && path.find('/', sizeof kPluginFolder) == std::string_view::npos &&
         path.ends_with(PluginExtension(platform));
}

void ReadInfo(Mod& mod) {
  mod.name = mod.id;
  std::ifstream in(mod.dir / kInfoFile, std::ios::binary);
  if (!in) {
    return;
  }
  try {
    const toml::table table = toml::parse(in);
    const auto text = [&](std::string_view key) { return table[key].value_or(std::string()); };
    if (std::string name = text("name"); !name.empty()) {
      mod.name = std::move(name);
    }
    mod.version = text("version");
    mod.author = text("author");
    mod.description = text("description");
    mod.game = text("game");
  } catch (const toml::parse_error&) {
    mod.description = "mod.toml could not be read.";
  }
}

Mod ReadMod(const fs::path& dir) {
  Mod mod;
  mod.id = Utf8(dir.filename());
  mod.dir = dir;
  ReadInfo(mod);
  for (const auto& [path, file] : FilesOf(dir)) {
    mod.files += IsGameFile(path);
    mod.has_plugins = mod.has_plugins || IsPluginFor(path, PluginPlatform::kWindows) ||
                      IsPluginFor(path, PluginPlatform::kLinux);
  }
  return mod;
}

// A folder name every supported system accepts, which also cannot be mistaken for one of the setting's separators.
std::string FolderName(std::string_view name) {
  std::string clean;
  for (const char c : name) {
    const bool bad = static_cast<unsigned char>(c) < 0x20 || std::string_view("<>:\"/\\|?*").contains(c);
    clean += bad ? ' ' : c;
  }
  const size_t first = clean.find_first_not_of(" .");
  const size_t last = clean.find_last_not_of(" .");
  clean = first == std::string::npos ? std::string() : clean.substr(first, last - first + 1);
  if (clean.size() > 80) {
    size_t end = 80;
    while (end > 0 && (static_cast<unsigned char>(clean[end]) & 0xC0) == 0x80) {
      --end;
    }
    clean.resize(end);
  }
  return clean;
}

class ZipReader {
 public:
  ZipReader() = default;
  ZipReader(const ZipReader&) = delete;
  ZipReader& operator=(const ZipReader&) = delete;
  ~ZipReader() {
    if (open_) {
      mz_zip_reader_end(&zip_);
    }
  }

  // Read through a stream: miniz opens files by their ANSI name on Windows, and a mod can be larger than memory.
  bool Open(const fs::path& path) {
    std::error_code ec;
    const uint64_t size = fs::file_size(path, ec);
    file_.open(path, std::ios::binary);
    if (ec || !file_) {
      return false;
    }
    zip_.m_pRead = [](void* self, mz_uint64 offset, void* out, size_t count) -> size_t {
      std::ifstream& file = static_cast<ZipReader*>(self)->file_;
      file.clear();
      file.seekg(std::streamoff(offset));
      file.read(static_cast<char*>(out), std::streamsize(count));
      return size_t(file.gcount());
    };
    zip_.m_pIO_opaque = this;
    open_ = mz_zip_reader_init(&zip_, size, 0) != MZ_FALSE;
    return open_;
  }

  mz_zip_archive* get() { return &zip_; }

 private:
  std::ifstream file_;
  mz_zip_archive zip_{};
  bool open_ = false;
};

struct ZipItem {
  mz_uint index = 0;
  std::string path;
  uint64_t size = 0;
};

std::string ReadZipItems(ZipReader& zip, std::vector<ZipItem>& items) {
  constexpr uint64_t kMaxBytes = 8ull << 30;
  std::set<std::string> names;
  uint64_t total = 0;
  const mz_uint count = mz_zip_reader_get_num_files(zip.get());
  for (mz_uint index = 0; index < count; ++index) {
    mz_zip_archive_file_stat stat{};
    const mz_uint name_size = mz_zip_reader_get_filename(zip.get(), index, nullptr, 0);
    if (name_size <= 1 || !mz_zip_reader_file_stat(zip.get(), index, &stat)) {
      return "The ZIP is damaged.";
    }
    std::string name(name_size, '\0');
    mz_zip_reader_get_filename(zip.get(), index, name.data(), name_size);
    name.resize(name_size - 1);
    if (stat.m_is_directory || name.ends_with('/') || name.ends_with('\\')) {
      continue;
    }
    ZipItem item{index, {}, stat.m_uncomp_size};
    if (!trg::update::NormalizeRelativePath(name, item.path) || trg::update::IsSymlinkZipEntry(stat.m_external_attr)) {
      return "The ZIP holds a file that would land outside the mod's folder: " + name;
    }
    if (item.path.starts_with("__MACOSX/")) {
      continue;
    }
    if (stat.m_is_encrypted || !stat.m_is_supported) {
      return "The ZIP is encrypted or uses a compression this port cannot read.";
    }
    if (!names.insert(Lower(item.path)).second) {
      return "The ZIP holds the same file twice: " + item.path;
    }
    if (item.size > kMaxBytes - total) {
      return "The ZIP is too large.";
    }
    total += item.size;
    items.push_back(std::move(item));
  }
  return items.empty() ? "The ZIP is empty." : std::string();
}

// The folders around the mod inside its ZIP, "" or "Some mod/": every file is in one folder that is not the game's own.
std::string WrapperOf(const std::vector<ZipItem>& items) {
  std::string wrapper;
  for (;;) {
    std::optional<std::string> only;
    for (const ZipItem& item : items) {
      const std::string rest = item.path.substr(wrapper.size());
      const size_t slash = rest.find('/');
      const std::string top = slash == std::string::npos ? std::string() : rest.substr(0, slash);
      if (top.empty() || IsGameFolder(top) || (only && *only != top)) {
        return wrapper;
      }
      only = top;
    }
    wrapper += *only + "/";
  }
}

bool ExtractItem(ZipReader& zip, const ZipItem& item, const fs::path& target) {
  std::error_code ec;
  fs::create_directories(target.parent_path(), ec);
  std::ofstream out(target, std::ios::binary | std::ios::trunc);
  if (!out) {
    return false;
  }
  const auto write = [](void* self, mz_uint64, const void* data, size_t count) -> size_t {
    auto& file = *static_cast<std::ofstream*>(self);
    file.write(static_cast<const char*>(data), std::streamsize(count));
    return file ? count : 0;
  };
  const bool ok = mz_zip_reader_extract_to_callback(zip.get(), item.index, write, &out, 0) != MZ_FALSE;
  out.close();
  return ok && !out.fail();
}

}  // namespace

std::vector<Choice> ParseChoices(std::string_view setting) {
  std::vector<Choice> choices;
  while (!setting.empty()) {
    const size_t slash = setting.find('/');
    const std::string_view item = setting.substr(0, slash);
    setting = slash == std::string_view::npos ? std::string_view() : setting.substr(slash + 1);
    if (item.size() > 1 && (item[0] == '+' || item[0] == '-')) {
      choices.push_back({std::string(item.substr(1)), item[0] == '+'});
    }
  }
  return choices;
}

std::string FormatChoices(std::span<const Choice> choices) {
  std::string text;
  for (const Choice& choice : choices) {
    text += text.empty() ? "" : "/";
    text += (choice.on ? '+' : '-') + choice.id;
  }
  return text;
}

std::string FormatChoices(std::span<const Mod> mods) {
  std::vector<Choice> choices;
  for (const Mod& mod : mods) {
    choices.push_back({mod.id, mod.enabled});
  }
  return FormatChoices(choices);
}

fs::path ModsFolder(const fs::path& port_folder, const GameDefinition& game) {
  return port_folder / "mods" / std::string(game.key);
}

std::vector<Mod> ListMods(const fs::path& folder, std::string_view setting) {
  std::map<std::string, Mod> found;
  std::error_code ec;
  for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code entry_error;
    if (it->is_directory(entry_error) && !Utf8(it->path().filename()).starts_with('.')) {
      Mod mod = ReadMod(it->path());
      found.emplace(mod.id, std::move(mod));
    }
  }
  std::vector<Mod> chosen;
  for (const Choice& choice : ParseChoices(setting)) {
    if (const auto it = found.find(choice.id); it != found.end()) {
      it->second.enabled = choice.on;
      chosen.push_back(std::move(it->second));
      found.erase(it);
    }
  }
  std::vector<Mod> mods;
  for (auto& [id, mod] : found) {
    mod.enabled = !mod.has_plugins;
    mods.push_back(std::move(mod));
  }
  std::ranges::move(chosen, std::back_inserter(mods));
  return mods;
}

std::vector<ModFile> ActiveFiles(std::span<const Mod> mods, size_t* overridden) {
  std::vector<ModFile> files;
  std::set<std::string> taken;
  size_t lost = 0;
  for (const Mod& mod : mods) {
    if (!mod.enabled) {
      continue;
    }
    for (auto& [path, file] : FilesOf(mod.dir)) {
      if (!IsGameFile(path)) {
        continue;
      }
      if (taken.insert(path).second) {
        files.push_back({path, file, mod.id});
      } else {
        ++lost;
      }
    }
  }
  if (overridden) {
    *overridden = lost;
  }
  return files;
}

std::vector<fs::path> PluginsOf(const Mod& mod, PluginPlatform platform) {
  std::vector<fs::path> plugins;
  for (const auto& [path, file] : FilesOf(mod.dir)) {
    if (IsPluginFor(path, platform)) {
      plugins.push_back(file);
    }
  }
  return plugins;
}

InstallResult InstallFromZip(const fs::path& zip_path, const fs::path& folder, const GameDefinition& game,
                             const InstallProgress& progress) {
  InstallResult result;
  const auto fail = [&](std::string error) {
    result.error = std::move(error);
    std::error_code ec;
    fs::remove_all(folder / kStagingFolder, ec);
    return result;
  };
  ZipReader zip;
  if (!zip.Open(zip_path)) {
    return fail("This is not a ZIP file. Unpack other archives into the mods folder yourself.");
  }
  std::vector<ZipItem> items;
  if (std::string error = ReadZipItems(zip, items); !error.empty()) {
    return fail(std::move(error));
  }
  const std::string wrapper = WrapperOf(items);

  std::error_code ec;
  const fs::path staging = folder / kStagingFolder;
  fs::remove_all(staging, ec);
  fs::create_directories(staging, ec);
  if (ec) {
    return fail("The mods folder cannot be written to: " + Utf8(folder));
  }
  uint64_t total = 0;
  for (const ZipItem& item : items) {
    total += item.size;
  }
  uint64_t done = 0;
  for (const ZipItem& item : items) {
    if (progress.cancelled && progress.cancelled()) {
      return fail("Cancelled.");
    }
    if (!ExtractItem(zip, item, staging / PathFromUtf8(item.path.substr(wrapper.size())))) {
      return fail("Could not unpack " + item.path + ". The ZIP is damaged or the disk is full.");
    }
    done += item.size;
    if (progress.report) {
      progress.report(done, total);
    }
  }

  Mod mod = ReadMod(staging);
  if (mod.files == 0 && !mod.has_plugins) {
    return fail("No game files or plugins in this ZIP. A mod holds folders such as actors, data, textures or plugins.");
  }
  if (!mod.game.empty() && mod.game != game.key) {
    const GameDefinition* other = FindGame(mod.game);
    return fail("This mod is for " + (other ? std::string(other->display_name) : mod.game) + ".");
  }
  // Without a name of its own the mod takes its folder's, or the ZIP's.
  if (mod.name == mod.id) {
    std::string inner = wrapper.empty() ? std::string() : wrapper.substr(0, wrapper.size() - 1);
    inner = inner.substr(inner.rfind('/') + 1);
    mod.name = inner.empty() ? Utf8(zip_path.stem()) : inner;
  }
  result.id = FolderName(mod.name);
  if (result.id.empty()) {
    result.id = "Mod";
  }
  result.name = mod.name;
  result.has_plugins = mod.has_plugins;

  const fs::path target = folder / PathFromUtf8(result.id);
  const fs::path old = folder / kReplacedFolder;
  fs::remove_all(old, ec);
  ec.clear();
  result.replaced = fs::exists(target, ec);
  if (result.replaced) {
    fs::rename(target, old, ec);
    if (ec) {
      return fail("The installed version is in use. Close the game and try again.");
    }
  }
  fs::rename(staging, target, ec);
  if (ec) {
    std::error_code restore;
    if (result.replaced) {
      fs::rename(old, target, restore);
    }
    return fail("The mod could not be moved into the mods folder: " + ec.message());
  }
  fs::remove_all(old, ec);
  return result;
}

std::string Remove(const Mod& mod, const fs::path& folder) {
  if (mod.id.empty() || mod.dir != folder / PathFromUtf8(mod.id)) {
    return "This mod is not in the mods folder.";
  }
  std::error_code ec;
  // A mods folder can hold links to folders kept elsewhere: only the link goes.
  if (fs::is_symlink(mod.dir, ec)) {
    fs::remove(mod.dir, ec);
  } else {
    fs::remove_all(mod.dir, ec);
  }
  return ec ? "The mod's folder could not be deleted: " + ec.message() : std::string();
}

}  // namespace mua::mods

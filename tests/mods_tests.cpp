// Mods: the setting, the folder, installing from a ZIP, files inside archives and packages, and the wiring. The real
// MUA1 and Gold archives too when game/ holds them. No runtime. Run: mua_mods_tests

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mod_api.h"
#include "mod_archive.h"
#include "mods.h"
#include "updater/third_party/miniz/miniz.h"
#include "zip_overlay.h"

using namespace mua;
using namespace mua::mods;
namespace fs = std::filesystem;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                 \
  do {                                                              \
    ++g_checks;                                                     \
    if (!(cond)) {                                                  \
      ++g_failures;                                                 \
      std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
    }                                                               \
  } while (0)

using Bytes = std::vector<uint8_t>;
using Files = std::vector<std::pair<std::string, std::string>>;

const fs::path kSrcDir = MUA_SRC_DIR;

fs::path Scratch() {
  static const fs::path root = [] {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path path = fs::temp_directory_path() / ("mua-mods-tests-" + std::to_string(stamp));
    fs::create_directories(path);
    return path;
  }();
  return root;
}

fs::path Fresh(const std::string& name) {
  const fs::path path = Scratch() / name;
  fs::remove_all(path);
  fs::create_directories(path);
  return path;
}

void Write(const fs::path& path, std::string_view text) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << text;
}

std::string ReadText(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool Has(const std::string& text, std::string_view needle) {
  return text.find(needle) != std::string::npos;
}

Bytes ToBytes(std::string_view text) {
  return Bytes(text.begin(), text.end());
}

std::string ToText(const Bytes& bytes) {
  return std::string(bytes.begin(), bytes.end());
}

std::string ZipBytes(const Files& files) {
  mz_zip_archive zip{};
  mz_zip_writer_init_heap(&zip, 0, 0);
  for (const auto& [name, text] : files) {
    mz_zip_writer_add_mem(&zip, name.c_str(), text.data(), text.size(), MZ_BEST_SPEED);
  }
  void* data = nullptr;
  size_t size = 0;
  mz_zip_writer_finalize_heap_archive(&zip, &data, &size);
  std::string bytes(static_cast<const char*>(data), size);
  mz_free(data);
  mz_zip_writer_end(&zip);
  return bytes;
}

std::string Package(const Files& files) {
  std::string package;
  for (const auto& [name, text] : files) {
    std::string header(kPackageHeaderSize, '\0');
    header.replace(0, name.size(), name);
    header.replace(kPackageNameSize, 4, "type");
    for (int byte = 0; byte < 4; ++byte) {
      header[kPackageHeaderSize - 4 + size_t(byte)] = char(text.size() >> (8 * byte));
    }
    package += header + text;
  }
  return package;
}

const Mod* FindMod(const std::vector<Mod>& mods, std::string_view id) {
  const auto it = std::ranges::find(mods, id, &Mod::id);
  return it == mods.end() ? nullptr : &*it;
}

void TestChoices() {
  std::printf("the setting keeps order and state\n");
  const std::vector<Choice> choices = {{"Red suit", true}, {"-odd+name", false}, {"\"Quoted\"", true}};
  CHECK(FormatChoices(choices) == "+Red suit/--odd+name/+\"Quoted\"");
  CHECK(ParseChoices(FormatChoices(choices)) == choices);
  CHECK(ParseChoices("").empty());
  CHECK(ParseChoices("/+/x/-/+ok/") == (std::vector<Choice>{{"ok", true}}));
}

void TestList() {
  std::printf("the folder: order, defaults, notes and plugins\n");
  const fs::path folder = Fresh("list");
  Write(folder / "Suit" / "Actors" / "0301.IGB", "suit");
  Write(folder / "Suit" / "readme.txt", "notes");
  Write(folder / "Suit" / "mod.toml",
        "name = \"Better suit\"\nversion = \"1.2\"\nauthor = \"Someone\"\ndescription = \"Red.\"\n");
  Write(folder / "Other" / "actors" / "0301.igb", "other");
  Write(folder / "Other" / "data" / "items.engb", "items");
  Write(folder / "Camera" / "plugins" / "camera.dll", "");
  Write(folder / "Camera" / "plugins" / "camera.so", "");
  Write(folder / "Camera" / "plugins" / "lib" / "helper.so", "");
  Write(folder / "Broken" / "mod.toml", "name = ");
  Write(folder / ".installing" / "data" / "x.engb", "");
  Write(folder / "loose.txt", "");

  std::vector<Mod> mods = ListMods(folder, "");
  CHECK(mods.size() == 4);
  const Mod* suit = FindMod(mods, "Suit");
  const Mod* camera = FindMod(mods, "Camera");
  CHECK(suit && suit->name == "Better suit" && suit->version == "1.2" && suit->author == "Someone" &&
        suit->description == "Red.");
  CHECK(suit && suit->files == 1 && suit->enabled && !suit->has_plugins);
  CHECK(camera && camera->has_plugins && !camera->enabled && camera->files == 0);
  CHECK(camera && PluginsOf(*camera, PluginPlatform::kWindows).size() == 1 &&
        PluginsOf(*camera, PluginPlatform::kLinux).size() == 1);
  CHECK(FindMod(mods, "Broken") && FindMod(mods, "Broken")->name == "Broken");

  // A mod the setting doesn't name comes first; one that is gone is dropped.
  mods = ListMods(folder, "+Gone/-Broken/+Suit/+Other");
  CHECK(FormatChoices(mods) == "-Camera/-Broken/+Suit/+Other");
  size_t overridden = 0;
  std::vector<ModFile> files = ActiveFiles(mods, &overridden);
  CHECK(files.size() == 2 && overridden == 1);
  CHECK(files.size() == 2 && files[0].path == "actors/0301.igb" && files[0].mod == "Suit" &&
        ReadText(files[0].file) == "suit" && files[1].path == "data/items.engb");
  files = ActiveFiles(ListMods(folder, "+Other/+Suit"), &overridden);
  CHECK(!files.empty() && files[0].mod == "Other");
  CHECK(ActiveFiles(ListMods(folder, "-Other/-Suit")).empty());
  CHECK(ListMods(folder / "missing", "+Suit").empty());

  CHECK(ModsFolder("port", Game(GameId::kMua1Gold)) == fs::path("port") / "mods" / "mua1-gold");
}

void TestInstall() {
  std::printf("installing from a ZIP\n");
  const fs::path folder = Scratch() / "install" / "mods";
  const fs::path zips = Fresh("zips");
  const GameDefinition& gold = Game(GameId::kMua1Gold);
  const auto install = [&](const std::string& zip_name, const Files& files) {
    Write(zips / zip_name, ZipBytes(files));
    return InstallFromZip(zips / zip_name, folder, gold);
  };
  const auto clean = [&] { return !fs::exists(folder / ".installing") && !fs::exists(folder / ".replaced"); };

  InstallResult result = install("Red suit.zip", {{"actors/0301.igb", "one"}, {"old.txt", ""}, {"data/", ""}});
  CHECK(result.ok() && result.id == "Red suit" && !result.replaced && !result.has_plugins && clean());
  CHECK(ReadText(folder / "Red suit" / "actors" / "0301.igb") == "one");

  // The same mod again: nothing of the old version stays.
  result = install("Red suit.zip", {{"actors/0301.igb", "two"}});
  CHECK(result.ok() && result.replaced && ReadText(folder / "Red suit" / "actors" / "0301.igb") == "two");
  CHECK(!fs::exists(folder / "Red suit" / "old.txt") && clean());

  // One folder around the mod, also with backslashes and a macOS copy.
  result = install("download-1234.zip", {{"Blue suit/Data\\items.engb", "x"}, {"__MACOSX/Blue suit/._x", ""}});
  CHECK(result.ok() && result.id == "Blue suit" && fs::exists(folder / "Blue suit" / "Data" / "items.engb"));
  result = install("wrapped.zip", {{"a/b/mod.toml", "name = \"Cam: 1/2?\""}, {"a/b/plugins/cam.so", "x"}});
  CHECK(result.ok() && result.id == "Cam  1 2" && result.name == "Cam: 1/2?" && result.has_plugins);
  // A single game folder is not a wrapper.
  result = install("Only data.zip", {{"data/items.engb", "x"}});
  CHECK(result.ok() && result.id == "Only data" && fs::exists(folder / "Only data" / "data" / "items.engb"));

  const size_t installed = ListMods(folder, "").size();
  CHECK(installed == 4);
  CHECK(Has(install("evil.zip", {{"data/ok.engb", "x"}, {"../../evil.txt", "x"}}).error, "outside"));
  CHECK(!fs::exists(Scratch() / "evil.txt") && !fs::exists(Scratch() / "install" / "evil.txt"));
  CHECK(!install("notes.zip", {{"readme.txt", "x"}}).ok());
  CHECK(!install("empty.zip", {}).ok());
  CHECK(!install("twice.zip", {{"data/a.engb", "x"}, {"Data/A.engb", "y"}}).ok());
  CHECK(Has(install("mua2.zip", {{"mod.toml", "game = \"mua2\""}, {"sounds/a.pak", "x"}}).error, "Alliance 2"));
  Write(zips / "not.zip", "Rar!");
  CHECK(Has(InstallFromZip(zips / "not.zip", folder, gold).error, "not a ZIP"));
  InstallProgress cancel;
  cancel.cancelled = [] { return true; };
  CHECK(!InstallFromZip(zips / "Red suit.zip", folder, gold, cancel).ok());
  std::string damaged = ZipBytes({{"data/a.engb", std::string(4000, 'a') + "b"}});
  damaged[60] = char(damaged[60] ^ 0x55);
  Write(zips / "damaged.zip", damaged);
  CHECK(!InstallFromZip(zips / "damaged.zip", folder, gold).ok());
  CHECK(ListMods(folder, "").size() == installed && clean());

  std::vector<Mod> mods = ListMods(folder, "");
  const Mod* red = FindMod(mods, "Red suit");
  CHECK(red && Remove(*red, folder).empty() && !fs::exists(folder / "Red suit"));
  Mod outside;
  outside.id = "zips";
  outside.dir = zips;
  CHECK(!Remove(outside, folder).empty() && fs::exists(zips));
}

void TestPackage() {
  std::printf(".fb packages\n");
  const Bytes package = ToBytes(Package({{"Actors/A.igb", "aaa"}, {"data/b.xmlb", ""}, {"actors/a.igb", "second"}}));
  const auto names = PackageNames(package);
  CHECK(names && *names == (std::vector<std::string>{"actors/a.igb", "data/b.xmlb", "actors/a.igb"}));
  const auto same = RebuildPackage(package, {});
  CHECK(same && *same == package);
  const auto rebuilt = RebuildPackage(package, {{"actors/a.igb", ToBytes("longer than it was")}});
  CHECK(rebuilt && ToText(*rebuilt) == Package({{"Actors/A.igb", "longer than it was"},
                                                {"data/b.xmlb", ""},
                                                {"actors/a.igb", "longer than it was"}}));
  CHECK(!PackageNames(Bytes(package.begin(), package.end() - 1)));
  CHECK(!PackageNames(ToBytes("not a package")));
  CHECK(!RebuildPackage(ToBytes(std::string(kPackageHeaderSize, 'x')), {}));
}

struct ServedArchive {
  fs::path archive;
  ArchiveResult result;
  zip::Directory directory;

  bool Read(uint64_t offset, std::span<uint8_t> out) const {
    const bool tail = offset >= result.prefix_size;
    const size_t count = tail ? out.size() : size_t(std::min<uint64_t>(out.size(), result.prefix_size - offset));
    std::ifstream in(tail ? result.tail : archive, std::ios::binary);
    in.seekg(std::streamoff(tail ? offset - result.prefix_size : offset));
    in.read(reinterpret_cast<char*>(out.data()), std::streamsize(count));
    return size_t(in.gcount()) == count && (count == out.size() || Read(offset + count, out.subspan(count)));
  }

  zip::ReadAt reader() const {
    return [this](uint64_t offset, std::span<uint8_t> out) { return Read(offset, out); };
  }

  bool Open() {
    auto read = zip::ReadDirectory(reader(), result.prefix_size + result.tail_size);
    if (read) {
      directory = std::move(*read);
    }
    return read.has_value();
  }

  std::string Entry(std::string_view name) const {
    const zip::CentralEntry* entry = zip::Find(directory, name);
    const auto data = entry ? zip::ReadEntry(reader(), *entry) : std::nullopt;
    return data ? ToText(*data) : "<missing>";
  }
};

void TestArchive() {
  std::printf("files inside an archive and its packages\n");
  const fs::path dir = Fresh("archive");
  const fs::path cache = dir / "cache";
  const fs::path file = dir / "assets.zip";
  const std::string big(300000, 'z');
  const std::string two = Package({{"Actors/A.igb", "a"}, {"data/items.engb", "i"}});
  const std::string original = ZipBytes({{"data/items.engb", "items"},
                                         {"packages/one.fb", Package({{"actors/a.igb", "a"}, {"data/b.xmlb", "b"}})},
                                         {"packages/two.fb", two},
                                         {"packages/three.fb", Package({{"data/c.xmlb", "c"}})},
                                         {"packages/odd.fb", "not a package"}}) +
                               "PK\x05\x06";
  Write(file, original);
  Write(dir / "mod" / "a.igb", "new a");
  Write(dir / "mod" / "items.engb", big);
  Write(dir / "mod" / "three.fb", "whole");
  Write(dir / "mod" / "c.xmlb", "new c");
  Write(dir / "mod" / "new.igb", "new");
  const std::vector<ModFile> files = {{"actors/a.igb", dir / "mod" / "a.igb", "m"},
                                      {"data/items.engb", dir / "mod" / "items.engb", "m"},
                                      {"packages/three.fb", dir / "mod" / "three.fb", "m"},
                                      {"data/c.xmlb", dir / "mod" / "c.xmlb", "m"},
                                      {"actors/new.igb", dir / "mod" / "new.igb", "m"}};
  const std::vector<const ModFile*> used = {&files[0], &files[1], &files[2], &files[3], &files[4]};
  const std::vector<const ModFile*> added = {&files[4]};

  std::string error;
  auto archive = Archive::Open(file, cache, error);
  CHECK(archive && error.empty() && fs::exists(cache / "assets.zip.index"));
  if (!archive) {
    return;
  }
  CHECK(archive->Holds("actors/a.igb") && archive->Holds("data/items.engb") && !archive->Holds("actors/new.igb"));
  ServedArchive served{file, archive->Apply(used, added), {}};
  CHECK(served.result.error.empty() && served.result.changed() && !served.result.reused);
  CHECK(served.result.entries == 2 && served.result.packages == 2 && served.result.added == 1);
  CHECK(served.Open() && served.directory.entries.size() == 6);
  CHECK(served.Entry("data/items.engb") == big);
  CHECK(served.Entry("packages/one.fb") == Package({{"actors/a.igb", "new a"}, {"data/b.xmlb", "b"}}));
  CHECK(served.Entry("packages/two.fb") == Package({{"Actors/A.igb", "new a"}, {"data/items.engb", big}}));
  CHECK(served.Entry("packages/three.fb") == "whole");
  CHECK(served.Entry("packages/odd.fb") == "not a package");
  CHECK(served.Entry("actors\\NEW.igb") == "new");
  CHECK(served.result.tail_size < big.size());  // deflated
  CHECK(ReadText(file) == original);

  // The next start reuses both files; a change in a mod or the archive does not.
  archive = Archive::Open(file, cache, error);
  CHECK(archive && archive->Holds("actors/a.igb") && archive->Apply(used, added).reused);
  Write(dir / "mod" / "a.igb", "newer a");
  served.result = archive->Apply(used, added);
  CHECK(!served.result.reused && served.Open() &&
        served.Entry("packages/one.fb") == Package({{"actors/a.igb", "newer a"}, {"data/b.xmlb", "b"}}));
  Write(cache / "assets.zip.tail", "cut short");
  CHECK(!archive->Apply(used, added).reused);
  std::string index = ReadText(cache / "assets.zip.index");
  Write(cache / "assets.zip.index", index.substr(0, index.size() - 4));
  archive = Archive::Open(file, cache, error);
  CHECK(archive && archive->Holds("data/c.xmlb") && ReadText(cache / "assets.zip.index") == index);

  // Without files for it the archive is the game's own and the cache goes.
  CHECK(!archive->Apply({}, {}).changed() && !fs::exists(cache / "assets.zip.tail"));
  fs::remove(dir / "mod" / "a.igb");
  const ArchiveResult gone = archive->Apply(used, added);
  CHECK(!gone.changed() && Has(gone.error, "cannot read") && !fs::exists(cache / "assets.zip.tail"));
  CHECK(!Archive::Open(dir / "missing.zip", cache, error) && !error.empty());
  Write(dir / "text.zip", "text");
  CHECK(!Archive::Open(dir / "text.zip", cache, error));
}

void TestRealArchives() {
  const std::pair<fs::path, const char*> archives[] = {
      {kSrcDir.parent_path() / "game" / "mua1" / "z" / "assetsfb.wad", "MUA1"},
      {kSrcDir.parent_path() / "game" / "mua1-gold" / "z" / "assetsfb.zip", "Gold Edition"}};
  for (const auto& [file, name] : archives) {
    if (!fs::exists(file)) {
      std::printf("%s's archive is not in game/: skipped\n", name);
      continue;
    }
    std::printf("%s's own archive\n", name);
    const fs::path dir = Fresh("real");
    Write(dir / "0301.igb", "replacement");
    const ModFile suit{"actors/0301.igb", dir / "0301.igb", "m"};
    const ModFile* const used[] = {&suit};
    std::string error;
    const auto archive = Archive::Open(file, dir / "cache", error);
    CHECK(archive && archive->Holds(suit.path));
    if (!archive) {
      continue;
    }
    ServedArchive served{file, archive->Apply(used, {}), {}};
    CHECK(served.result.error.empty() && served.result.packages >= 2 && served.Open());
    for (const zip::CentralEntry& entry : served.directory.entries) {
      if (entry.local_offset < served.result.prefix_size) {
        continue;
      }
      const auto package = zip::ReadEntry(served.reader(), entry);
      const auto names = package ? PackageNames(*package) : std::nullopt;
      CHECK(names && std::ranges::find(*names, suit.path) != names->end());
    }
  }
}

void TestWiring() {
  std::printf("wiring\n");
  const std::string app = ReadText(kSrcDir / "marvel_ultimate_alliance_app.h");
  const size_t load = app.find("mua::mods::LoadPlugins(");
  const size_t install = app.find("mua::mods::InstallMods(");
  const size_t hd_text = app.find("mua::hd_text::InstallHdText(");
  const size_t start = app.find("mua::mods::StartPlugins(");
  CHECK(load != std::string::npos && load > app.find("void OnPreSetup(") && load < app.find("OnFinalizePaths("));
  CHECK(install != std::string::npos && install > app.find("void OnPostSetup() override") && install < hd_text);
  CHECK(start != std::string::npos && hd_text < start);
  const std::string launcher = ReadText(kSrcDir / "launcher.cpp");
  CHECK(Has(launcher, "{\"Mods\", ") && launcher.find("{\"Cheats\"") < launcher.find("{\"Mods\"") &&
        launcher.find("{\"Mods\"") < launcher.find("{\"Achievements\""));
  CHECK(Has(ReadText(kSrcDir / "settings.cpp"), "REXCVAR_DEFINE_STRING(mua_mods, \"\""));
  for (const GameDefinition& game : AllGames()) {
    CHECK(game.HasPage(LauncherPage::kMods));
  }
  // Plugins built against the first version depend on these places.
  CHECK(MUA_MOD_API_VERSION == 1 && offsetof(MuaModHost, size) == 4 && offsetof(MuaModHost, game) == 16 &&
        offsetof(MuaModHost, guest_memory) == 40 && offsetof(MuaModHost, log) == 56 && sizeof(MuaModHost) == 64);
}

}  // namespace

int main() {
  TestChoices();
  TestList();
  TestInstall();
  TestPackage();
  TestArchive();
  TestRealArchives();
  TestWiring();
  std::error_code ec;
  fs::remove_all(Scratch(), ec);
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}

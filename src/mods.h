#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "game_definition.h"

// Mods: each is a folder in mods/<game> next to the program, holding files at the same paths the game uses and, for
// mods that change code, native plugins in plugins/. docs/mods.md describes the format.
namespace mua::mods {

inline constexpr char kSettingKey[] = "mua_mods";
inline constexpr char kPluginFolder[] = "plugins";

enum class PluginPlatform { kWindows, kLinux };

#if defined(_WIN32)
inline constexpr PluginPlatform kHostPluginPlatform = PluginPlatform::kWindows;
#else
inline constexpr PluginPlatform kHostPluginPlatform = PluginPlatform::kLinux;
#endif

struct Mod {
  std::string id;  // the folder's name, which the setting stores
  std::filesystem::path dir;
  std::string name;
  std::string version;
  std::string author;
  std::string description;
  std::string game;  // from mod.toml, empty when it names none
  size_t files = 0;  // the game files it brings
  bool has_plugins = false;     // for any system
  bool enabled = false;
};

struct Choice {
  std::string id;
  bool on = false;

  bool operator==(const Choice&) const = default;
};

// The setting is the player's choices from highest to lowest priority: "+Mod one/-Mod two". A folder name never holds a
// slash.
std::vector<Choice> ParseChoices(std::string_view setting);
std::string FormatChoices(std::span<const Choice> choices);
std::string FormatChoices(std::span<const Mod> mods);

std::filesystem::path ModsFolder(const std::filesystem::path& port_folder, const GameDefinition& game);

// The mods in `folder`, highest priority first. A mod the setting doesn't name yet comes first and starts on, unless it
// has plugins: those run code of their own, so the player turns them on.
std::vector<Mod> ListMods(const std::filesystem::path& folder, std::string_view setting);

struct ModFile {
  std::string path;  // the game's path for it, lower case with forward slashes
  std::filesystem::path file;
  std::string mod;
};

// The files of the mods that are on, one per path: the mod with the higher priority wins. `overridden` counts the rest.
std::vector<ModFile> ActiveFiles(std::span<const Mod> mods, size_t* overridden = nullptr);

// The plugins of one mod for a system, in name order.
std::vector<std::filesystem::path> PluginsOf(const Mod& mod, PluginPlatform platform = kHostPluginPlatform);

struct InstallResult {
  std::string error;  // empty when it worked
  std::string id;
  std::string name;
  bool replaced = false;
  bool has_plugins = false;

  bool ok() const { return error.empty(); }
};

struct InstallProgress {
  std::function<void(uint64_t done, uint64_t total)> report;
  std::function<bool()> cancelled;
};

// Unpacks a mod's ZIP into `folder`. The ZIP may hold the mod directly or inside one folder of its own. An installed
// mod with the same name is replaced once the new one is complete.
InstallResult InstallFromZip(const std::filesystem::path& zip, const std::filesystem::path& folder,
                             const GameDefinition& game, const InstallProgress& progress = {});

// Deletes a mod's folder. Returns an error text, empty when it worked.
std::string Remove(const Mod& mod, const std::filesystem::path& folder);

}  // namespace mua::mods

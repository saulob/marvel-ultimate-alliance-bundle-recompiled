#pragma once

#include <cstdint>
#include <filesystem>
#include <span>

#include "game_definition.h"
#include "mods.h"

struct PPCFuncMapping;

namespace mua::mods {

// Loads the libraries of the mods that are on, highest priority first. Call before the runtime is created.
void LoadPlugins(std::span<const Mod> mods);

struct PluginEnvironment {
  GameId game;
  uint8_t* guest_memory = nullptr;
  const PPCFuncMapping* functions = nullptr;
  std::filesystem::path data_dir;  // each mod gets a folder in it
};

// Calls mua_mod_start in the loaded plugins. Call when guest memory is mapped and before the title starts.
void StartPlugins(const PluginEnvironment& environment);

}  // namespace mua::mods

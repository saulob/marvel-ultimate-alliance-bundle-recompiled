#pragma once

#include <filesystem>
#include <span>

#include "game_definition.h"
#include "mods.h"

namespace rex::filesystem {
class VirtualFileSystem;
}

namespace mua::mods {

// Makes the game read the files of the mods that are on instead of its own; the game folder is only read. Call once
// the game volume is mounted and before the title opens its archives.
void InstallMods(rex::filesystem::VirtualFileSystem* vfs, GameId game, const std::filesystem::path& game_dir,
                 const std::filesystem::path& cache_dir, std::span<const Mod> mods);

}  // namespace mua::mods

#pragma once

#include <filesystem>
#include <string_view>
#include <vector>

namespace mua {

// Two tools of the player's own system that the launcher can turn on for the games on Linux. Neither is part of the
// port: without them, or with the settings off, nothing changes.
inline constexpr char kGameModeSetting[] = "mua_gamemode";
inline constexpr char kMangoHudSetting[] = "mua_mangohud";

#if defined(__linux__)

// Feral GameMode's client library (libgamemode.so.0) can be loaded.
bool GameModeInstalled();

// MangoHud's Vulkan layer is registered in one of the folders the Vulkan loader reads.
bool MangoHudInstalled();

// The folders where the Vulkan loader looks for implicit layers.
std::vector<std::filesystem::path> ImplicitLayerFolders();

// Whether one of the folders holds a layer manifest for this system's 64-bit programs whose name starts with `name`.
bool HasLayerManifest(const std::vector<std::filesystem::path>& folders, std::string_view name);

// Turns on what the settings ask for in this game's process. Call once the player settings are loaded and before the
// first Vulkan instance, where the loader reads MANGOHUD. The GameMode daemon drops the request when the process ends.
void ApplyLinuxTools();

#endif

}  // namespace mua

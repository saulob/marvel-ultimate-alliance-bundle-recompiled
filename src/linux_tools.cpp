// GameMode and MangoHud for the games on Linux. Both are asked for from inside the game's own process, not through the
// gamemoderun and mangohud wrappers: it works the same from an AppImage, needs no LD_PRELOAD and leaves the launcher out.

#include "linux_tools.h"

#if defined(__linux__)

#include <cstdlib>
#include <string>
#include <system_error>
#include <thread>

#include <dlfcn.h>

#include <rex/logging.h>

#include "settings.h"

namespace mua {
namespace {

void* GameModeLibrary() {
  static void* const library = dlopen("libgamemode.so.0", RTLD_NOW | RTLD_LOCAL);
  return library;
}

// The library's own entry points; gamemode_client.h is only a wrapper around them.
void RequestGameMode() {
  void* const library = GameModeLibrary();
  if (!library) {
    REXLOG_WARN("GameMode: on in the settings, but libgamemode.so.0 is not installed");
    return;
  }
  const auto request = reinterpret_cast<int (*)()>(dlsym(library, "real_gamemode_request_start"));
  const auto status = reinterpret_cast<int (*)()>(dlsym(library, "real_gamemode_query_status"));
  const auto error = reinterpret_cast<const char* (*)()>(dlsym(library, "real_gamemode_error_string"));
  if (!request) {
    REXLOG_WARN("GameMode: this libgamemode.so.0 has no request function");
    return;
  }
  if (status && status() == 2) {  // started through gamemoderun
    REXLOG_INFO("GameMode: already on for this game");
    return;
  }
  if (request() != 0) {
    REXLOG_WARN("GameMode: the request failed: {}", error ? error() : "no reason given");
    return;
  }
  REXLOG_INFO("GameMode: on");
}

}  // namespace

bool GameModeInstalled() {
  return GameModeLibrary() != nullptr;
}

std::vector<std::filesystem::path> ImplicitLayerFolders() {
  std::vector<std::filesystem::path> folders;
  const auto add_all = [&](std::string_view list) {
    while (!list.empty()) {
      const size_t end = list.find(':');
      if (const std::string_view folder = list.substr(0, end); !folder.empty()) {
        folders.push_back(std::filesystem::path(folder) / "vulkan" / "implicit_layer.d");
      }
      list = end == std::string_view::npos ? std::string_view() : list.substr(end + 1);
    }
  };
  const auto variable = [](const char* name, const std::string& fallback) {
    const char* const value = std::getenv(name);
    return value && *value ? std::string(value) : fallback;
  };
  const std::string home = variable("HOME", "");
  add_all(variable("XDG_CONFIG_HOME", home.empty() ? "" : home + "/.config"));
  add_all(variable("XDG_CONFIG_DIRS", "/etc/xdg"));
  add_all("/etc");
  add_all(variable("XDG_DATA_HOME", home.empty() ? "" : home + "/.local/share"));
  add_all(variable("XDG_DATA_DIRS", "/usr/local/share:/usr/share"));
  return folders;
}

bool HasLayerManifest(const std::vector<std::filesystem::path>& folders, std::string_view name) {
  for (const std::filesystem::path& folder : folders) {
    std::error_code error;
    for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
      const std::string file = it->path().filename().string();
      if (file.starts_with(name) && file.ends_with(".json") && !file.ends_with(".x86.json")) {
        return true;
      }
    }
  }
  return false;
}

bool MangoHudInstalled() {
  static const bool installed = HasLayerManifest(ImplicitLayerFolders(), "MangoHud");
  return installed;
}

void ApplyLinuxTools() {
  if (REXCVAR_GET(mua_mangohud)) {
    if (MangoHudInstalled()) {
      setenv("MANGOHUD", "1", 0);  // a value the player set outside wins
      REXLOG_INFO("MangoHud: on (MANGOHUD={})", std::getenv("MANGOHUD"));
    } else {
      REXLOG_WARN("MangoHud: on in the settings, but its Vulkan layer is not installed");
    }
  }
  if (REXCVAR_GET(mua_gamemode)) {
    std::thread(RequestGameMode).detach();  // a D-Bus call: the game doesn't wait for the answer
  }
}

}  // namespace mua

#endif

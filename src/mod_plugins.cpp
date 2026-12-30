#include "mod_plugins.h"

#include <memory>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <rex/logging.h>
#include <rex/ppc/func.h>

#include "mod_api.h"
#include "path_utf8.h"
#include "port_version.h"

namespace mua::mods {
namespace {

namespace fs = std::filesystem;

struct Plugin {
  MuaModHost host{};  // first: the log callback gets back to the plugin from it
  MuaModStart start = nullptr;
  std::string mod_id;
  std::string file;
  std::string mod_dir;
  std::string data_dir;
};

std::vector<std::unique_ptr<Plugin>> g_plugins;
std::unordered_map<uint32_t, void*> g_functions;

void* Load(const fs::path& path, std::string& error) {
#if defined(_WIN32)
  // The plugin's own folder is searched for the libraries it brings.
  HMODULE module = LoadLibraryExW(path.c_str(), nullptr,
                                  LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
  if (!module) {
    error = "error " + std::to_string(GetLastError());
  }
  return module;
#else
  void* module = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!module) {
    const char* text = dlerror();
    error = text ? text : "unknown error";
  }
  return module;
#endif
}

void* Symbol(void* module, const char* name) {
#if defined(_WIN32)
  return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(module), name));
#else
  return dlsym(module, name);
#endif
}

void* GuestFunction(uint32_t guest_address) {
  const auto it = g_functions.find(guest_address);
  return it == g_functions.end() ? nullptr : it->second;
}

void Log(const MuaModHost* host, const char* text) {
  if (host && text) {
    REXLOG_INFO("[{}] {}", reinterpret_cast<const Plugin*>(host)->mod_id, text);
  }
}

}  // namespace

void LoadPlugins(std::span<const Mod> mods) {
  for (const Mod& mod : mods) {
    if (!mod.enabled || !mod.has_plugins) {
      continue;
    }
    const std::vector<fs::path> files = PluginsOf(mod);
    if (files.empty()) {
      REXLOG_WARN("Mods: {} has no plugin for this system", mod.name);
    }
    for (const fs::path& file : files) {
      std::string error;
      void* module = Load(file, error);
      if (!module) {
        REXLOG_ERROR("Mods: {}: {} did not load: {}", mod.name, Utf8(file.filename()), error);
        continue;
      }
      const auto start = reinterpret_cast<MuaModStart>(Symbol(module, "mua_mod_start"));
      if (!start) {
        // Libraries a plugin brings along have no entry point of their own.
        REXLOG_INFO("Mods: {}: {} has no mua_mod_start", mod.name, Utf8(file.filename()));
        continue;
      }
      auto plugin = std::make_unique<Plugin>();
      plugin->start = start;
      plugin->mod_id = mod.id;
      plugin->file = Utf8(file.filename());
      plugin->mod_dir = Utf8(mod.dir);
      g_plugins.push_back(std::move(plugin));
    }
  }
}

void StartPlugins(const PluginEnvironment& environment) {
  if (g_plugins.empty()) {
    return;
  }
  for (const PPCFuncMapping* mapping = environment.functions;
       mapping && (mapping->guest != 0 || mapping->host != nullptr); ++mapping) {
    g_functions.emplace(uint32_t(mapping->guest), reinterpret_cast<void*>(mapping->host));
  }
  static const std::string version = PortVersion();
  static const std::string game(Game(environment.game).key);
  for (const std::unique_ptr<Plugin>& plugin : g_plugins) {
    const fs::path data = environment.data_dir / PathFromUtf8(plugin->mod_id);
    std::error_code ec;
    fs::create_directories(data, ec);
    plugin->data_dir = Utf8(data);
    plugin->host = {.api_version = MUA_MOD_API_VERSION,
                    .size = sizeof(MuaModHost),
                    .port_version = version.c_str(),
                    .game = game.c_str(),
                    .mod_dir = plugin->mod_dir.c_str(),
                    .data_dir = plugin->data_dir.c_str(),
                    .guest_memory = environment.guest_memory,
                    .guest_function = GuestFunction,
                    .log = Log};
    // Logged first, so a plugin that crashes here is the last thing in the log.
    REXLOG_INFO("Mods: starting plugin {} of {}", plugin->file, plugin->mod_id);
    if (const int result = plugin->start(&plugin->host); result != 0) {
      REXLOG_WARN("Mods: {} of {} does not run here ({})", plugin->file, plugin->mod_id, result);
    }
  }
}

}  // namespace mua::mods

// GameMode and MangoHud tests: how MangoHud's layer is found, and where the settings are saved, shown and applied.
// Run: mua_linux_tools_tests

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <rex/cvar.h>

#include "linux_tools.h"

// settings.cpp defines them in the programs.
REXCVAR_DEFINE_BOOL(mua_gamemode, false, "Tests", "");
REXCVAR_DEFINE_BOOL(mua_mangohud, false, "Tests", "");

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

std::string ReadSource(const char* name) {
  std::ifstream in(std::string(MUA_SRC_DIR) + "/" + name, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}

bool Has(const std::string& text, const char* needle) {
  return text.find(needle) != std::string::npos;
}

void TestWiring() {
  std::printf("the settings are off by default, saved, shown on Linux only and applied before Vulkan starts\n");
  const std::string settings = ReadSource("settings.cpp");
  CHECK(Has(settings, "REXCVAR_DEFINE_BOOL(mua_gamemode, false"));
  CHECK(Has(settings, "REXCVAR_DEFINE_BOOL(mua_mangohud, false"));
  CHECK(Has(settings, "#if defined(__linux__)\n      kGameModeSetting,\n      kMangoHudSetting,\n#endif"));

  const std::string launcher = ReadSource("launcher.cpp");
  CHECK(Has(launcher, "#if defined(__linux__)\n    LinuxToolRows(ui);\n#endif"));

  const std::string app = ReadSource("marvel_ultimate_alliance_app.h");
  const size_t loaded = app.find("mua::LoadPlayerSettings(");
  const size_t applied = app.find("mua::ApplyLinuxTools();");
  const size_t vulkan = app.find("mua::ApplyGraphicsAdapter();");
  CHECK(loaded != std::string::npos && applied != std::string::npos && vulkan != std::string::npos);
  CHECK(loaded < applied && applied < vulkan);
  CHECK(Has(app, "if (image.game) {  // not the launcher\n      mua::ApplyLinuxTools();"));
}

#if defined(__linux__)

void TestLayerManifest() {
  std::printf("a 64-bit MangoHud manifest is found, other layers and the 32-bit one are not\n");
  namespace fs = std::filesystem;
  const fs::path root = fs::temp_directory_path() / ("mua_linux_tools_" + std::to_string(std::rand()));
  const fs::path layers = root / "vulkan" / "implicit_layer.d";
  fs::create_directories(layers);
  const std::vector<fs::path> folders = {root / "missing", layers};
  CHECK(!mua::HasLayerManifest(folders, "MangoHud"));
  std::ofstream(layers / "vkBasalt.json") << "{}";
  std::ofstream(layers / "MangoHud.x86.json") << "{}";
  CHECK(!mua::HasLayerManifest(folders, "MangoHud"));
  std::ofstream(layers / "MangoHud.x86_64.json") << "{}";
  CHECK(mua::HasLayerManifest(folders, "MangoHud"));
  fs::remove(layers / "MangoHud.x86_64.json");
  std::ofstream(layers / "MangoHud.json") << "{}";  // the name of older packages
  CHECK(mua::HasLayerManifest(folders, "MangoHud"));

  setenv("XDG_DATA_DIRS", ("/nowhere::" + root.string()).c_str(), 1);
  bool listed = false;
  for (const fs::path& folder : mua::ImplicitLayerFolders()) {
    CHECK(folder.is_absolute());
    listed = listed || folder == layers;
  }
  CHECK(listed);
  fs::remove_all(root);
}

#endif

}  // namespace

int main() {
  TestWiring();
#if defined(__linux__)
  TestLayerManifest();
#endif
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}

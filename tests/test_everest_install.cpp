// tiramisu/tests/test_everest_install.cpp
// Everest installer core: detection, version parse, zip extraction with
// single-folder unwrapping, and zip-slip rejection.
#include "../src/host/everest_install.h"
#include "../src/host/mod_manager.h"
#include "../src/host/vendor/miniz.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#  include <direct.h>
#  include <windows.h>
#else
#  include <sys/stat.h>
#  include <unistd.h>
#endif

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                     \
  do {                                                       \
    if (cond) {                                              \
      ++g_pass;                                              \
      std::printf("  PASS %s\n", msg);                        \
    } else {                                                 \
      ++g_fail;                                              \
      std::printf("  FAIL %s\n", msg);                        \
    }                                                        \
  } while (0)

static bool file_exists(const std::string& p) {
  FILE* f = std::fopen(p.c_str(), "rb");
  if (!f) return false;
  std::fclose(f);
  return true;
}

static std::string read_file(const std::string& p) {
  FILE* f = std::fopen(p.c_str(), "rb");
  if (!f) return {};
  std::string out;
  char buf[4096];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
  std::fclose(f);
  return out;
}

// Build a zip from (name, payload) entries.
static bool make_zip(const std::string& path,
                     const std::vector<std::pair<std::string, std::string>>& entries) {
  mz_zip_archive zip{};
  if (!mz_zip_writer_init_file(&zip, path.c_str(), 0)) return false;
  bool ok = true;
  for (const auto& e : entries) {
    if (!mz_zip_writer_add_mem(&zip, e.first.c_str(), e.second.data(),
                              e.second.size(), MZ_DEFAULT_COMPRESSION)) {
      ok = false;
      break;
    }
  }
  ok = mz_zip_writer_finalize_archive(&zip) && ok;
  mz_zip_writer_end(&zip);
  return ok;
}

int main() {
  std::printf("test_everest_install\n");
  const std::string root = "tests/out/everest_test_tmp";
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  std::filesystem::create_directories("tests/out", ec);
  const std::string game = root + "/game";
  const std::string zip_ok = root + "/everest_ok.zip";
  const std::string zip_evil = root + "/everest_evil.zip";
#if defined(_WIN32)
  _mkdir(root.c_str());
  _mkdir(game.c_str());
#else
  mkdir(root.c_str(), 0755);
  mkdir(game.c_str(), 0755);
#endif

  CHECK(!longan::everest_is_installed(game), "empty dir is not an Everest install");
  CHECK(longan::everest_version(game).empty(), "no version without everest.yaml");
  CHECK(!longan::everest_has_installer(game), "empty dir has no installer");
  CHECK(!longan::everest_has_celeste_exe(game), "empty dir has no Celeste exe");
  CHECK(longan::everest_legacy_release_api_url() ==
            "https://api.github.com/repos/EverestAPI/Everest/releases/tags/"
            "stable-1.4436.0",
        "release lookup is pinned to the last Mono-compatible tag");

  // The real legacy main.zip layout (stable-1.4436.0): an extracted
  // installer payload, not an applied install.
  const std::vector<std::pair<std::string, std::string>> entries = {
      {"main/MiniInstaller.exe", "EXE"},
      {"main/MiniInstaller.exe.config", "<configuration/>"},
      {"main/Celeste.Mod.mm.dll", "MM"},
      {"main/MonoMod.exe", "MONOMOD"},
  };
  CHECK(make_zip(zip_ok, entries), "built legacy release zip");

  std::string note;
  const int n = longan::everest_extract_zip(zip_ok, game, &note);
  CHECK(n == 4, "extracted 4 files from the legacy release zip");
  CHECK(file_exists(game + "/MiniInstaller.exe"), "MiniInstaller.exe landed in the game dir");
  CHECK(file_exists(game + "/Celeste.Mod.mm.dll"), "Celeste.Mod.mm.dll landed in the game dir");
  CHECK(!file_exists(game + "/main/MiniInstaller.exe"),
        "wrapper folder was unwrapped");
  CHECK(!longan::everest_is_installed(game),
        "an extracted installer payload is not an applied install");
  CHECK(longan::everest_has_installer(game),
        "legacy installer detected after extraction");
  const std::string installer_path = longan::everest_installer_path(game);
  const std::string installer_name = "MiniInstaller.exe";
  CHECK(installer_path.size() >= installer_name.size() &&
            installer_path.compare(installer_path.size() -
                                       installer_name.size(),
                                   installer_name.size(), installer_name) == 0,
        "installer path points at MiniInstaller.exe");
  CHECK(longan::everest_payload_present(game),
        "payload present before it is applied");
  CHECK(longan::everest_version(game).empty(),
        "legacy layout carries no everest.yaml version");

  // The desktop zip also carries FNA/FNA3D/FAudio/SDL2 and macOS/Linux
  // natives. The console runtime DLLs must survive (the host's FNA3D handoff
  // is built against them), while non-Windows natives are skipped and the
  // installer's own files are refreshed.
  const std::vector<std::pair<std::string, std::string>> desktop_entries = {
      {"main/MiniInstaller.exe", "EXE2"},
      {"main/Celeste.Mod.mm.dll", "MM2"},
      {"main/FNA.dll", "DESKTOP-FNA"},
      {"main/FNA3D.dll", "DESKTOP-FNA3D"},
      {"main/FAudio.dll", "DESKTOP-FAUDIO"},
      {"main/SDL2.dll", "DESKTOP-SDL2"},
      {"main/libtheorafile.dll", "DESKTOP-THEORA"},
      {"main/lua53.dll", "LUA"},
      {"main/libFAudio.so.0", "LINUX"},
      {"main/libFNA3D.0.dylib", "MAC"},
  };
  const std::string zip_desktop = root + "/everest-desktop.zip";
  CHECK(make_zip(zip_desktop, desktop_entries), "built desktop bundle zip");

  const std::string preserve = root + "/preserve";
  std::filesystem::create_directories(preserve, ec);
  {
    FILE* f = std::fopen((preserve + "/FNA3D.dll").c_str(), "wb");
    if (f) { std::fputs("CONSOLE-FNA3D", f); std::fclose(f); }
    f = std::fopen((preserve + "/FNA.dll").c_str(), "wb");
    if (f) { std::fputs("CONSOLE-FNA", f); std::fclose(f); }
  }
  const int preserved =
      longan::everest_extract_zip(zip_desktop, preserve, &note);
  CHECK(preserved == 6,
        "desktop zip writes installer, loader, Lua and missing runtime libs");
  CHECK(read_file(preserve + "/FNA3D.dll") == "CONSOLE-FNA3D",
        "existing FNA3D.dll is not overwritten by the desktop build");
  CHECK(read_file(preserve + "/FNA.dll") == "CONSOLE-FNA",
        "existing FNA.dll is not overwritten by the desktop build");
  CHECK(read_file(preserve + "/MiniInstaller.exe") == "EXE2",
        "installer payload is refreshed over the old one");
  CHECK(read_file(preserve + "/Celeste.Mod.mm.dll") == "MM2",
        "loader DLL is refreshed over the old one");
  CHECK(file_exists(preserve + "/FAudio.dll") &&
            file_exists(preserve + "/SDL2.dll") &&
            file_exists(preserve + "/libtheorafile.dll"),
        "absent console runtime DLLs are extracted");
  CHECK(file_exists(preserve + "/lua53.dll"),
        "installer Lua native is extracted");
  CHECK(!file_exists(preserve + "/libFAudio.so.0") &&
            !file_exists(preserve + "/libFNA3D.0.dylib"),
        "macOS/Linux natives are not extracted");

  const std::string fresh = root + "/fresh";
  std::filesystem::create_directories(fresh, ec);
  const int fresh_n = longan::everest_extract_zip(zip_desktop, fresh, &note);
  CHECK(fresh_n == 8, "every Windows file is written when none exists");
  CHECK(read_file(fresh + "/FNA3D.dll") == "DESKTOP-FNA3D",
        "FNA3D.dll is extracted when the game has none");

  // MiniInstaller's Backup() copies (not moves) Celeste.exe into the orig
  // folder before MonoMod patches it. If the patch never completes, the folder
  // still holds orig\Celeste.exe, Celeste.Mod.mm.dll and an unchanged
  // Celeste.exe; that must not read as a working Everest install.
  std::filesystem::create_directories(game + "/orig", ec);
  {
    FILE* f = std::fopen((game + "/orig/Celeste.exe").c_str(), "wb");
    if (f) { std::fputs("SAME", f); std::fclose(f); }
    f = std::fopen((game + "/Celeste.exe").c_str(), "wb");
    if (f) { std::fputs("SAME", f); std::fclose(f); }
  }
  CHECK(!longan::everest_is_installed(game),
        "a copied backup with an unpatched Celeste.exe is not installed");

  // What a successful legacy MiniInstaller run leaves behind: the original
  // Celeste.exe backed up under orig\ and the MonoMod loader next to the
  // patched Celeste.exe.
  {
    FILE* f = std::fopen((game + "/orig/Celeste.exe").c_str(), "wb");
    if (f) { std::fputs("ORIGINAL", f); std::fclose(f); }
    f = std::fopen((game + "/Celeste.exe").c_str(), "wb");
    if (f) { std::fputs("PATCHED", f); std::fclose(f); }
  }
  CHECK(longan::everest_is_installed(game),
        "legacy applied install is detected (orig backup + mm loader)");
  CHECK(longan::everest_has_celeste_exe(game),
        "Celeste.exe identifies a Celeste folder even if the shelf name differs");

  // A modern .NET install has Celeste.dll; that layout is not bootable
  // here, so it must not be reported as an installed legacy copy, and the
  // installer must refuse to patch over it. Root Everest.dll/everest.yaml
  // markers left by the rewrite must not override the Celeste.dll check.
  {
    FILE* f = std::fopen((game + "/Celeste.dll").c_str(), "wb");
    if (f) { std::fputs("NETCORE", f); std::fclose(f); }
    f = std::fopen((game + "/Everest.dll").c_str(), "wb");
    if (f) { std::fputs("MODERN", f); std::fclose(f); }
  }
  CHECK(longan::everest_modern_layout(game),
        "modern .NET rewrite is detected by Celeste.dll");
  CHECK(!longan::everest_is_installed(game),
        "modern .NET rewrite is not a bootable install");
  CHECK(!longan::everest_is_installed(game),
        "root markers do not override the modern .NET layout");
  std::remove((game + "/Celeste.dll").c_str());
  std::remove((game + "/Everest.dll").c_str());
  CHECK(!longan::everest_modern_layout(game),
        "legacy folder is not the modern layout");
  CHECK(longan::everest_is_installed(game),
        "legacy install still detected after the modern probe");

  // Alternate/older layouts still count: root Everest.dll or everest.yaml.
  {
    FILE* f = std::fopen((game + "/everest.yaml").c_str(), "wb");
    if (f) { std::fputs("Version: 1.4436.0\n", f); std::fclose(f); }
  }
  CHECK(longan::everest_is_installed(game),
        "everest.yaml remains a valid install marker");
  CHECK(longan::everest_version(game) == "1.4436.0",
        "version parsed from everest.yaml");
  std::remove((game + "/everest.yaml").c_str());

  // A bare MiniInstaller.exe used to be reported as installed; it is only
  // the extracted payload and must stay "not installed".
  {
    const std::string bare = root + "/bare";
    std::filesystem::create_directories(bare, ec);
    FILE* f = std::fopen((bare + "/MiniInstaller.exe").c_str(), "wb");
    if (f) { std::fputs("EXE", f); std::fclose(f); }
    CHECK(!longan::everest_is_installed(bare),
          "payload without an applied patch is not installed");
    CHECK(longan::everest_has_installer(bare),
          "bare payload is still installable");
  }

  // A MonoMod crash between deleting and replacing Celeste.exe leaves the
  // game exe missing while orig\Celeste.exe is the untouched backup. The
  // host restores it (never overwriting an existing exe) so a retry works.
  {
    const std::string restore = root + "/restore";
    std::filesystem::create_directories(restore + "/orig", ec);
    FILE* f = std::fopen((restore + "/orig/Celeste.exe").c_str(), "wb");
    if (f) { std::fputs("ORIGINAL", f); std::fclose(f); }
    CHECK(!longan::everest_has_celeste_exe(restore),
          "restore fixture starts without Celeste.exe");
    CHECK(longan::everest_restore_missing_exe(restore),
          "missing Celeste.exe restored from the orig backup");
    CHECK(longan::everest_has_celeste_exe(restore),
          "restored Celeste.exe is present");
    CHECK(read_file(restore + "/Celeste.exe") == "ORIGINAL",
          "restored exe matches the backup");
    CHECK(!longan::everest_restore_missing_exe(restore),
          "an existing Celeste.exe is never overwritten");
    CHECK(read_file(restore + "/Celeste.exe") == "ORIGINAL",
          "existing exe content is unchanged");
    const std::string no_backup = root + "/no_backup";
    std::filesystem::create_directories(no_backup, ec);
    CHECK(!longan::everest_restore_missing_exe(no_backup),
          "no backup means no restore");
  }

  // Zip-slip: an entry escaping the target must be rejected, nothing written.
  const std::string evil_target = root + "/evil.txt";
  std::remove(evil_target.c_str());
  CHECK(make_zip(zip_evil,
                 {{"../evil.txt", "owned"}, {"Everest.dll", "DLL"}}),
        "built traversal zip");
  const int bad = longan::everest_extract_zip(zip_evil, game, &note);
  CHECK(bad == -1, "traversal zip refused");
  CHECK(!file_exists(evil_target), "no file written outside the game dir");

  // Mod manager: Everest content is classified as loader kind "everest".
  const std::string state = root + "/state";
  const std::string celeste = root + "/celeste";
#if defined(_WIN32)
  _mkdir(state.c_str());
  _mkdir(celeste.c_str());
  const std::string sep = "\\";
#else
  mkdir(state.c_str(), 0755);
  mkdir(celeste.c_str(), 0755);
  const std::string sep = "/";
#endif
  const std::string moddir =
      longan::mod_mgr_ensure_mod_dir(state, celeste, "Celeste", "MyEverestMod");
  CHECK(!moddir.empty(), "mod manager created the mod directory");
  FILE* mf = std::fopen((moddir + sep + "everest.yaml").c_str(), "wb");
  if (mf) {
    std::fputs("Name: Test\nVersion: 1.0.0\n", mf);
    std::fclose(mf);
  }
  longan::mod_game_state st;
  CHECK(longan::mod_mgr_load_state(state, celeste, "Celeste", &st),
        "mod manager loads state");
  bool everest_kind = false;
  for (const auto& m : st.mods) {
    if (m.name == "MyEverestMod") everest_kind = (m.loader_kind == "everest");
  }
  CHECK(everest_kind, "Everest content classified as loader kind everest");

  // Release asset selection against the real stable-1.6722.0 layout.
  const std::string release_json =
      "{\"tag_name\":\"stable-1.6722.0\",\"assets\":["
      "{\"name\":\"lib-stripped.zip\",\"browser_download_url\":\"https://github.com/EverestAPI/Everest/releases/download/stable-1.6722.0/lib-stripped.zip\"},"
      "{\"name\":\"main.zip\",\"browser_download_url\":\"https://github.com/EverestAPI/Everest/releases/download/stable-1.6722.0/main.zip\"},"
      "{\"name\":\"olympus-build.zip\",\"browser_download_url\":\"https://github.com/EverestAPI/Everest/releases/download/stable-1.6722.0/olympus-build.zip\"},"
      "{\"name\":\"olympus-meta.zip\",\"browser_download_url\":\"https://github.com/EverestAPI/Everest/releases/download/stable-1.6722.0/olympus-meta.zip\"}"
      "]}";
  CHECK(longan::everest_pick_main_zip_url(release_json) ==
            "https://github.com/EverestAPI/Everest/releases/download/stable-1.6722.0/main.zip",
        "main.zip picked from the real release asset layout");

  // GitHub's REST API pretty-prints its JSON: there is a space after the
  // colon. The on-console lookup used to match the minified spelling only,
  // so it found no asset on the real response and the tab could never
  // download anything. Keep the exact pretty-printed shape as a regression.
  const std::string pretty_json =
      "{\n"
      "  \"tag_name\": \"stable-1.4436.0\",\n"
      "  \"assets\": [\n"
      "    {\n"
      "      \"name\": \"lib-stripped.zip\",\n"
      "      \"browser_download_url\": \"https://github.com/EverestAPI/Everest/releases/download/stable-1.4436.0/lib-stripped.zip\"\n"
      "    },\n"
      "    {\n"
      "      \"name\": \"main.zip\",\n"
      "      \"browser_download_url\": \"https://github.com/EverestAPI/Everest/releases/download/stable-1.4436.0/main.zip\"\n"
      "    }\n"
      "  ]\n"
      "}\n";
  CHECK(longan::everest_pick_main_zip_url(pretty_json) ==
            "https://github.com/EverestAPI/Everest/releases/download/stable-1.4436.0/main.zip",
        "main.zip picked from GitHub's pretty-printed release JSON");
  CHECK(longan::everest_pick_main_zip_url("{}").empty(),
        "empty json yields no asset");
  CHECK(longan::everest_pick_main_zip_url(
            "{\"assets\":[{\"browser_download_url\":\"https://x/main.zip.sig\"}]}")
            .empty(),
        "main.zip.sig is not the installer");

  std::printf("%d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}

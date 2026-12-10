// tiramisu/src/host/mod_manager_vfs.cpp
// VFS overlay arming bridge for Tiramisu Universal Mod Manager.
#include "mod_manager.h"
#include "../trt/trt.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
  static constexpr char VFS_MOD_SEP = '\\';
#else
  #include <dirent.h>
  #include <sys/stat.h>
  static constexpr char VFS_MOD_SEP = '/';
#endif

namespace longan {

namespace {

std::string to_lower_v(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

bool ieq_v(const std::string& a, const std::string& b) {
  return to_lower_v(a) == to_lower_v(b);
}

bool ends_with_ci_v(const std::string& s, const char* suf) {
  const size_t n = strlen(suf);
  if (s.size() < n) return false;
  return ieq_v(s.substr(s.size() - n), suf);
}

std::string join_v(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  if (b.empty()) return a;
  std::string na = a;
  std::string nb = b;
  for (char& c : na) {
#ifdef _WIN32
    if (c == '/') c = '\\';
#else
    if (c == '\\') c = '/';
#endif
  }
  for (char& c : nb) {
#ifdef _WIN32
    if (c == '/') c = '\\';
#else
    if (c == '\\') c = '/';
#endif
  }
  while (!nb.empty() && (nb.front() == '/' || nb.front() == '\\')) nb.erase(nb.begin());
  if (!na.empty() && na.back() != '/' && na.back() != '\\') na.push_back(VFS_MOD_SEP);
  return na + nb;
}

bool dir_exists_v(const std::string& p) {
  int is_dir = 0;
  return trt_vfs_stat(p.c_str(), &is_dir, nullptr) == 0 && is_dir != 0;
}

struct ent_v {
  std::string name;
  bool is_dir = false;
};

void list_v(const std::string& dir, std::vector<ent_v>* out) {
  out->clear();
  std::string ndir = join_v(dir, "");
#ifdef _WIN32
  WIN32_FIND_DATAA fd{};
  HANDLE h = FindFirstFileA((ndir + "\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (fd.cFileName[0] == '.' &&
        (fd.cFileName[1] == 0 || (fd.cFileName[1] == '.' && fd.cFileName[2] == 0)))
      continue;
    out->push_back({fd.cFileName, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
  } while (FindNextFileA(h, &fd));
  FindClose(h);
#else
  DIR* d = opendir(ndir.c_str());
  if (!d) return;
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] == '.' &&
        (e->d_name[1] == 0 || (e->d_name[1] == '.' && e->d_name[2] == 0)))
      continue;
    struct stat st{};
    std::string full = ndir + "/" + e->d_name;
    bool isd = (e->d_type == DT_DIR);
    if (stat(full.c_str(), &st) == 0) isd = S_ISDIR(st.st_mode);
    out->push_back({e->d_name, isd});
  }
  closedir(d);
#endif
}

int count_files_v(const std::string& dir, int depth = 0) {
  if (depth > 8) return 0;
  std::vector<ent_v> ents;
  list_v(dir, &ents);
  int total = 0;
  for (const auto& e : ents) {
    if (e.is_dir) total += count_files_v(join_v(dir, e.name), depth + 1);
    else if (!ends_with_ci_v(e.name, ".shim-removed")) ++total;
  }
  return total;
}

std::string find_unreal_paks_prefix(const std::string& game_dir) {
  if (game_dir.empty()) return {};
  if (dir_exists_v(join_v(game_dir, "Content/Paks"))) {
    return "Content/Paks/~mods";
  }
  std::vector<ent_v> top;
  list_v(game_dir, &top);
  for (const auto& it : top) {
    if (!it.is_dir) continue;
    if (dir_exists_v(join_v(game_dir, it.name + "/Content/Paks"))) {
      return it.name + "/Content/Paks/~mods";
    }
  }
  return {};
}

bool mod_has_loose_root_paks(const std::string& mod_dir) {
  std::vector<ent_v> top;
  list_v(mod_dir, &top);
  for (const auto& it : top) {
    if (it.is_dir) continue;
    const std::string l = to_lower_v(it.name);
    if (ends_with_ci_v(l, ".pak") || ends_with_ci_v(l, ".utoc") || ends_with_ci_v(l, ".ucas")) {
      return true;
    }
  }
  return false;
}

}  // namespace

int mod_mgr_arm_vfs(const std::string& local_state,
                    const std::string& game_dir,
                    const std::string& game_name,
                    bool is_disc_image,
                    bool settings_mods_enabled,
                    const std::string& legacy_mod_profile,
                    const std::string& legacy_mod_path,
                    std::string* summary_out) {
  trt_vfs_clear_mod_overlays();

  mod_game_state st;
  mod_mgr_load_state(local_state, game_dir, game_name, &st);

  std::string eff_profile = st.active_profile.empty() ? "default" : st.active_profile;
  if (!legacy_mod_profile.empty() && ieq_v(eff_profile, "default")) {
    eff_profile = legacy_mod_profile;
  }
  trt_vfs_set_mod_profile(eff_profile.c_str());

  const bool master_on = settings_mods_enabled && st.mods_enabled && !ieq_v(eff_profile, "vanilla");
  if (!master_on) {
    if (summary_out) {
      *summary_out = std::string("none for ") + game_name;
    }
    return 0;
  }

  int armed_mods = 0;
  int armed_files = 0;
  const std::string ue_paks_prefix = find_unreal_paks_prefix(game_dir);

  for (const auto& mod : st.mods) {
    if (!mod.enabled || mod.path.empty()) continue;
    if (trt_vfs_mount_mod_overlay("z:", mod.path.c_str(), 0) == 0) {
      ++armed_mods;
      armed_files += mod.file_count;
    }
    if (is_disc_image) {
      trt_vfs_mount_mod_overlay("d:", mod.path.c_str(), 0);
    }
    if (!ue_paks_prefix.empty() && mod_has_loose_root_paks(mod.path) &&
        !dir_exists_v(join_v(mod.path, "Content"))) {
      const std::string pref = std::string("z:/") + ue_paks_prefix;
      trt_vfs_mount_mod_overlay(pref.c_str(), mod.path.c_str(), 1);
    }
  }

  if (!legacy_mod_path.empty() && dir_exists_v(legacy_mod_path)) {
    if (trt_vfs_mount_mod_overlay("z:", legacy_mod_path.c_str(), 0) == 0) {
      ++armed_mods;
      armed_files += count_files_v(legacy_mod_path);
    }
    if (is_disc_image) {
      trt_vfs_mount_mod_overlay("d:", legacy_mod_path.c_str(), 0);
    }
    static const char* const k_subdirs[] = {
      "Mods", "LogicMods", "BepInEx", "MelonLoader", "Content/Paks/~mods", "Data"
    };
    for (const char* sub : k_subdirs) {
      const std::string full_sub = join_v(legacy_mod_path, sub);
      if (dir_exists_v(full_sub)) {
        const std::string gp = std::string("z:/") + sub;
        trt_vfs_mount_mod_overlay(gp.c_str(), full_sub.c_str(), 1);
      }
    }
  } else if (armed_mods == 0 && !st.mods_root.empty() && dir_exists_v(st.mods_root)) {
    std::vector<ent_v> root_ents;
    list_v(st.mods_root, &root_ents);
    bool has_loose = false;
    for (const auto& e : root_ents) {
      if (ieq_v(e.name, "mods.ini") || ieq_v(e.name, "items")) continue;
      has_loose = true;
      if (e.is_dir) armed_files += count_files_v(join_v(st.mods_root, e.name));
      else if (!ends_with_ci_v(e.name, ".shim-removed")) ++armed_files;
    }
    if (has_loose) {
      if (trt_vfs_mount_mod_overlay("z:", st.mods_root.c_str(), 0) == 0) {
        ++armed_mods;
      }
      if (is_disc_image) {
        trt_vfs_mount_mod_overlay("d:", st.mods_root.c_str(), 0);
      }
    }
  }

  if (summary_out) {
    if (armed_mods > 0) {
      char buf[512];
      snprintf(buf, sizeof(buf), "armed %d overlay(s) for %s profile=%s files=%d",
               armed_mods, game_name.c_str(), eff_profile.c_str(), armed_files);
      *summary_out = buf;
    } else {
      *summary_out = std::string("none for ") + game_name;
    }
  }
  return armed_mods;
}

std::string mod_mgr_resolve_guest_path(const std::string& guest_path,
                                       const std::string& fallback_host_path) {
  if (guest_path.empty()) return fallback_host_path;
  std::vector<u16> w;
  w.reserve(guest_path.size() + 1);
  for (unsigned char ch : guest_path) {
    w.push_back(static_cast<u16>(ch));
  }
  w.push_back(0);
  char resolved[1200] = {};
  if (trt_vfs_resolve_utf16(w.data(), resolved, sizeof(resolved)) == 0 && resolved[0]) {
    int is_dir = 0;
    if (trt_vfs_stat(resolved, &is_dir, nullptr) == 0 && !is_dir) {
      return std::string(resolved);
    }
  }
  return fallback_host_path;
}

static std::string parse_doorstop_target(const std::string& ini_path) {
  FILE* f = fopen(ini_path.c_str(), "rb");
  if (!f) return {};
  char buf[4096] = {};
  const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = 0;
  bool enabled = true;
  std::string target;
  const char* p = buf;
  while (*p) {
    const char* nl = strchr(p, '\n');
    std::string line = nl ? std::string(p, static_cast<size_t>(nl - p)) : std::string(p);
    p = nl ? (nl + 1) : (p + strlen(p));
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string k = to_lower_v(line.substr(0, eq));
    std::string v = line.substr(eq + 1);
    while (!k.empty() && static_cast<unsigned char>(k.back()) <= ' ') k.pop_back();
    while (!k.empty() && static_cast<unsigned char>(k.front()) <= ' ') k.erase(k.begin());
    while (!v.empty() && static_cast<unsigned char>(v.back()) <= ' ') v.pop_back();
    while (!v.empty() && static_cast<unsigned char>(v.front()) <= ' ') v.erase(v.begin());
    if (k == "enabled") {
      std::string lv = to_lower_v(v);
      enabled = (lv != "false" && lv != "0" && lv != "no");
    } else if (k == "target_assembly" || k == "targetassembly") {
      target = v;
    }
  }
  return enabled ? target : std::string();
}

void mod_mgr_collect_mono_config(const std::string& local_state,
                                 const std::string& game_dir,
                                 const std::string& game_name,
                                 const std::string& guest_exe,
                                 const std::string& host_exe,
                                 std::vector<std::string>* mod_dirs_out,
                                 std::string* preloader_out,
                                 std::string* resolved_exe_out) {
  if (mod_dirs_out) mod_dirs_out->clear();
  if (preloader_out) preloader_out->clear();
  if (resolved_exe_out) *resolved_exe_out = mod_mgr_resolve_guest_path(guest_exe, host_exe);

  mod_game_state st;
  if (!mod_mgr_load_state(local_state, game_dir, game_name, &st)) return;
  if (!st.mods_enabled || ieq_v(st.active_profile, "vanilla")) return;

  // Highest priority first so Mono preload hook matches highest-priority mod first.
  for (int i = static_cast<int>(st.mods.size()) - 1; i >= 0; --i) {
    const auto& mod = st.mods[static_cast<size_t>(i)];
    if (!mod.enabled || mod.path.empty()) continue;
    if (mod_dirs_out) mod_dirs_out->push_back(mod.path);
  }
  if (preloader_out) {
    const std::string ds = mod_mgr_resolve_guest_path("Z:\\doorstop_config.ini", "");
    if (!ds.empty()) {
      const std::string tgt = parse_doorstop_target(ds);
      if (!tgt.empty()) {
        std::string gpath = tgt;
        if (gpath.size() < 2 || gpath[1] != ':') gpath = std::string("Z:\\") + gpath;
        *preloader_out = mod_mgr_resolve_guest_path(gpath, "");
      }
    }
    if (preloader_out->empty()) {
      preloader_out->assign(mod_mgr_resolve_guest_path("Z:\\Everest.dll", ""));
    }
    if (preloader_out->empty()) {
      *preloader_out = mod_mgr_resolve_guest_path(
          "Z:\\BepInEx\\core\\BepInEx.Preloader.dll", "");
    }
  }
}

}  // namespace longan

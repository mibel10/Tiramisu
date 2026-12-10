// tiramisu/src/host/mod_manager.cpp
// Universal per-game Xbox Mod Manager implementation.
#include "mod_manager.h"
#include "vendor/miniz.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
  static constexpr char MOD_SEP = '\\';
#else
  #include <dirent.h>
  #include <sys/stat.h>
  #include <unistd.h>
  static constexpr char MOD_SEP = '/';
#endif

namespace longan {

namespace {

std::mutex g_mod_mgr_mu;

std::string to_lower(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

bool ieq(const std::string& a, const std::string& b) {
  return to_lower(a) == to_lower(b);
}

std::string trim_str(const std::string& s) {
  size_t a = 0;
  size_t b = s.size();
  while (a < b && static_cast<unsigned char>(s[a]) <= ' ') ++a;
  while (b > a && static_cast<unsigned char>(s[b - 1]) <= ' ') --b;
  return s.substr(a, b - a);
}

std::string norm_os_path(std::string p) {
  for (char& c : p) {
#ifdef _WIN32
    if (c == '/') c = '\\';
#else
    if (c == '\\') c = '/';
#endif
  }
  while (p.size() > 1 && (p.back() == '/' || p.back() == '\\')) {
    if (p.size() == 3 && p[1] == ':' && (p[2] == '\\' || p[2] == '/')) break;
    p.pop_back();
  }
  return p;
}

std::string join_path(const std::string& a, const std::string& b) {
  if (a.empty()) return norm_os_path(b);
  if (b.empty()) return norm_os_path(a);
  std::string na = norm_os_path(a);
  std::string nb = norm_os_path(b);
  while (!nb.empty() && (nb.front() == '/' || nb.front() == '\\')) nb.erase(nb.begin());
  if (!na.empty() && na.back() != '/' && na.back() != '\\') na.push_back(MOD_SEP);
  return na + nb;
}

bool os_stat_path(const std::string& p, int* is_dir_out, uint64_t* size_out) {
  std::string np = norm_os_path(p);
#ifdef _WIN32
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExA(np.c_str(), GetFileExInfoStandard, &fad)) return false;
  if (is_dir_out) *is_dir_out = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
  if (size_out) *size_out = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
  return true;
#else
  struct stat st{};
  if (stat(np.c_str(), &st) != 0) return false;
  if (is_dir_out) *is_dir_out = S_ISDIR(st.st_mode) ? 1 : 0;
  if (size_out) *size_out = static_cast<uint64_t>(st.st_size);
  return true;
#endif
}

bool os_mkdir_p(const std::string& p) {
  std::string np = norm_os_path(p);
  if (np.empty()) return false;
  int is_dir = 0;
  if (os_stat_path(np, &is_dir, nullptr)) return is_dir != 0;
  for (size_t i = 0; i < np.size(); ++i) {
    if (np[i] == '/' || np[i] == '\\') {
      if (i == 0 || (i == 2 && np[1] == ':')) continue;
      std::string sub = np.substr(0, i);
#ifdef _WIN32
      CreateDirectoryA(sub.c_str(), nullptr);
#else
      mkdir(sub.c_str(), 0755);
#endif
    }
  }
#ifdef _WIN32
  CreateDirectoryA(np.c_str(), nullptr);
#else
  mkdir(np.c_str(), 0755);
#endif
  return os_stat_path(np, &is_dir, nullptr) && is_dir != 0;
}

bool os_ensure_parents(const std::string& file_path) {
  const std::string np = norm_os_path(file_path);
  const size_t sl = np.find_last_of("/\\");
  if (sl == std::string::npos) return true;
  return os_mkdir_p(np.substr(0, sl));
}

bool path_is_dir(const std::string& p) {
  int is_dir = 0;
  return os_stat_path(p, &is_dir, nullptr) && is_dir != 0;
}

bool path_exists_any(const std::string& p) {
  return os_stat_path(p, nullptr, nullptr);
}

struct dir_item {
  std::string name;
  bool is_dir = false;
  uint64_t size = 0;
};

void list_dir_once(const std::string& dir, std::vector<dir_item>* out) {
  out->clear();
  std::string ndir = norm_os_path(dir);
#ifdef _WIN32
  std::string pat = ndir + "\\*";
  WIN32_FIND_DATAA fd{};
  HANDLE h = FindFirstFileA(pat.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (fd.cFileName[0] == '.' &&
        (fd.cFileName[1] == 0 || (fd.cFileName[1] == '.' && fd.cFileName[2] == 0)))
      continue;
    dir_item it;
    it.name = fd.cFileName;
    it.is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    it.size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
    out->push_back(std::move(it));
  } while (FindNextFileA(h, &fd));
  FindClose(h);
#else
  DIR* d = opendir(ndir.c_str());
  if (!d) return;
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] == '.' &&
        (e->d_name[1] == 0 || (e->d_name[1] == '.' && e->d_name[2] == 0)))
      continue;
    dir_item it;
    it.name = e->d_name;
    struct stat st{};
    std::string full = ndir + "/" + it.name;
    if (stat(full.c_str(), &st) == 0) {
      it.is_dir = S_ISDIR(st.st_mode);
      it.size = static_cast<uint64_t>(st.st_size);
    } else {
      it.is_dir = (e->d_type == DT_DIR);
    }
    out->push_back(std::move(it));
  }
  closedir(d);
#endif
}

bool remove_tree_os(const std::string& p) {
  std::string np = norm_os_path(p);
  if (!path_exists_any(np)) return false;
  if (!path_is_dir(np)) {
#ifdef _WIN32
    return DeleteFileA(np.c_str()) != 0;
#else
    return unlink(np.c_str()) == 0;
#endif
  }
  std::vector<dir_item> items;
  list_dir_once(np, &items);
  for (const auto& it : items) {
    remove_tree_os(join_path(np, it.name));
  }
#ifdef _WIN32
  return RemoveDirectoryA(np.c_str()) != 0;
#else
  return rmdir(np.c_str()) == 0;
#endif
}

bool sanitize_zip_rel(const std::string& raw, std::string* out) {
  std::string s = raw;
  for (char& c : s) {
    if (c == '\\') c = '/';
  }
  std::vector<std::string> parts;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && s[i] == '/') ++i;
    if (i >= s.size()) break;
    size_t j = s.find('/', i);
    if (j == std::string::npos) j = s.size();
    std::string seg = s.substr(i, j - i);
    i = j;
    if (seg == "." || seg.empty()) continue;
    if (seg == ".." || seg.find(':') != std::string::npos) return false;
    for (unsigned char ch : seg) {
      if (ch < 0x20 || ch == '<' || ch == '>' || ch == '"' || ch == '|' ||
          ch == '?' || ch == '*')
        return false;
    }
    parts.push_back(std::move(seg));
  }
  if (parts.empty()) return false;
  std::string joined;
  for (size_t k = 0; k < parts.size(); ++k) {
    if (k) joined.push_back('/');
    joined += parts[k];
  }
  *out = std::move(joined);
  return true;
}

bool is_known_loader_top_dir(const std::string& seg) {
  const std::string l = to_lower(seg);
  return l == "bepinex" || l == "melonloader" || l == "mods" || l == "logicmods" ||
         l == "plugins" || l == "scripts" || l == "content" || l == "data" ||
         l == "assets" || l == "textures" || l == "bin" || l == "x64" ||
         l == "x86" || l == "saved" || l == "mod" || l == "dlc";
}

bool ends_with_ci(const std::string& s, const char* suf) {
  const size_t n = strlen(suf);
  if (s.size() < n) return false;
  return ieq(s.substr(s.size() - n), suf);
}

bool is_proxy_dll_name(const std::string& fname_lower) {
  return fname_lower == "version.dll" || fname_lower == "winhttp.dll" ||
         fname_lower == "dinput8.dll" || fname_lower == "xinput1_3.dll" ||
         fname_lower == "xinput1_4.dll" || fname_lower == "xinput9_1_0.dll" ||
         fname_lower == "winmm.dll" || fname_lower == "dsound.dll" ||
         fname_lower == "binkw32.dll" || fname_lower == "bink2w64.dll" ||
         fname_lower == "dxgi.dll" || fname_lower == "d3d11.dll" ||
         fname_lower == "d3d9.dll" || fname_lower == "opengl32.dll";
}

struct walked_file {
  std::string rel_lower;
  std::string host_path;
  uint64_t size = 0;
};

void walk_mod_files_rec(const std::string& dir, const std::string& rel_prefix,
                        int depth, std::vector<walked_file>* files) {
  if (depth > 8) return;
  std::vector<dir_item> items;
  list_dir_once(dir, &items);
  for (const auto& it : items) {
    const std::string full = join_path(dir, it.name);
    const std::string rel = rel_prefix.empty() ? to_lower(it.name)
                                               : (rel_prefix + "/" + to_lower(it.name));
    if (it.is_dir) {
      walk_mod_files_rec(full, rel, depth + 1, files);
    } else {
      files->push_back({rel, full, it.size});
    }
  }
}

std::string classify_mod_entry(const std::string& mod_dir,
                               std::vector<walked_file>* files_out,
                               mod_entry* entry) {
  files_out->clear();
  walk_mod_files_rec(mod_dir, "", 0, files_out);
  entry->file_count = 0;
  entry->size_bytes = 0;
  entry->has_asi = false;
  entry->has_proxy_dll = false;
  entry->has_tombstones = false;

  bool has_bepinex = false;
  bool has_melon = false;
  bool has_unreal = false;
  bool has_bethesda = false;
  bool has_smapi = false;
  bool has_everest = false;

  for (const auto& wf : *files_out) {
    if (ends_with_ci(wf.rel_lower, ".shim-removed")) {
      entry->has_tombstones = true;
      continue;
    }
    ++entry->file_count;
    entry->size_bytes += wf.size;

    const size_t sl = wf.rel_lower.rfind('/');
    const std::string base = (sl == std::string::npos) ? wf.rel_lower
                                                       : wf.rel_lower.substr(sl + 1);
    if (wf.rel_lower.rfind("bepinex/", 0) == 0 || base == "doorstop_config.ini") {
      has_bepinex = true;
    }
    if (wf.rel_lower.rfind("melonloader/", 0) == 0 || base == "melonloader.dll") {
      has_melon = true;
    }
    if (ends_with_ci(base, ".pak") || ends_with_ci(base, ".utoc") ||
        ends_with_ci(base, ".ucas") || wf.rel_lower.find("/~mods/") != std::string::npos ||
        wf.rel_lower.rfind("logicmods/", 0) == 0) {
      has_unreal = true;
    }
    if (ends_with_ci(base, ".asi")) {
      entry->has_asi = true;
    }
    if (is_proxy_dll_name(base)) {
      entry->has_proxy_dll = true;
      if (base == "winhttp.dll") has_bepinex = true;
      if (base == "version.dll") has_melon = true;
    }
    if (wf.rel_lower.rfind("data/", 0) == 0 || ends_with_ci(base, ".esp") ||
        ends_with_ci(base, ".esm") || ends_with_ci(base, ".esl") ||
        ends_with_ci(base, ".bsa") || ends_with_ci(base, ".ba2")) {
      has_bethesda = true;
    }
    if (wf.rel_lower.rfind("mods/", 0) == 0 && base == "manifest.json") {
      has_smapi = true;
    }
    // Everest (Celeste): mods carry everest.yaml; the loader itself ships
    // Everest.dll + MiniInstaller.exe.
    if (base == "everest.yaml" || base == "everest.yml" ||
        base == "everest.dll" || base == "miniinstaller.exe") {
      has_everest = true;
    }
  }

  if (has_everest) return "everest";
  if (has_bepinex) return "bepinex";
  if (has_melon) return "melonloader";
  if (has_unreal) return "unreal";
  if (entry->has_asi || entry->has_proxy_dll) return "asi";
  if (has_bethesda) return "bethesda";
  if (has_smapi) return "smapi";
  return "loose";
}

struct profile_item_ref {
  std::string name;
  bool enabled = true;
};

struct stored_manifest {
  bool mods_enabled = true;
  std::string active_profile = "default";
  std::vector<std::string> profiles;
  std::map<std::string, std::vector<profile_item_ref>> items_by_profile;
};

void ensure_default_profiles(stored_manifest* m) {
  auto add_prof = [&](const std::string& p) {
    for (const auto& existing : m->profiles) {
      if (ieq(existing, p)) return;
    }
    m->profiles.push_back(p);
  };
  add_prof("default");
  add_prof("vanilla");
  if (m->active_profile.empty()) m->active_profile = "default";
  add_prof(m->active_profile);
}

stored_manifest read_manifest(const std::string& mods_root) {
  stored_manifest m;
  ensure_default_profiles(&m);
  const std::string path = join_path(mods_root, "mods.ini");
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return m;
  std::string text;
  char buf[4096];
  while (size_t n = fread(buf, 1, sizeof(buf), f)) {
    text.append(buf, n);
  }
  fclose(f);

  std::istringstream ss(text);
  std::string line;
  while (std::getline(ss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    line = trim_str(line);
    if (line.empty() || line[0] == '#') continue;
    const size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = trim_str(line.substr(0, eq));
    const std::string val = trim_str(line.substr(eq + 1));
    if (key == "mods_enabled") {
      m.mods_enabled = (val != "0" && to_lower(val) != "false" && to_lower(val) != "off");
    } else if (key == "active_profile") {
      std::string safe;
      if (mod_mgr_sanitize_name(val, &safe)) m.active_profile = safe;
    } else if (key == "profile") {
      std::string safe;
      if (mod_mgr_sanitize_name(val, &safe)) {
        bool dup = false;
        for (const auto& p : m.profiles) if (ieq(p, safe)) dup = true;
        if (!dup) m.profiles.push_back(safe);
      }
    } else if (key.rfind("item.", 0) == 0) {
      std::string prof = key.substr(5);
      std::string safe_prof;
      if (!mod_mgr_sanitize_name(prof, &safe_prof)) continue;
      const size_t bar = val.find('|');
      if (bar == std::string::npos) continue;
      const bool en = (val.substr(0, bar) != "0");
      std::string mname;
      if (!mod_mgr_sanitize_name(val.substr(bar + 1), &mname)) continue;
      bool dup_prof = false;
      for (const auto& p : m.profiles) if (ieq(p, safe_prof)) dup_prof = true;
      if (!dup_prof) m.profiles.push_back(safe_prof);
      auto& vec = m.items_by_profile[to_lower(safe_prof)];
      bool dup_mod = false;
      for (const auto& it : vec) if (ieq(it.name, mname)) dup_mod = true;
      if (!dup_mod) vec.push_back({mname, en});
    }
  }
  ensure_default_profiles(&m);
  return m;
}

bool write_manifest(const std::string& mods_root, const stored_manifest& m_in) {
  stored_manifest m = m_in;
  ensure_default_profiles(&m);
  if (!os_mkdir_p(mods_root)) return false;
  const std::string path = join_path(mods_root, "mods.ini");
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return false;
  fprintf(f, "# Tiramisu Universal Mod Manager manifest\n");
  fprintf(f, "mods_enabled=%d\n", m.mods_enabled ? 1 : 0);
  fprintf(f, "active_profile=%s\n", m.active_profile.c_str());
  for (const auto& p : m.profiles) {
    fprintf(f, "profile=%s\n", p.c_str());
  }
  for (const auto& p : m.profiles) {
    const auto it = m.items_by_profile.find(to_lower(p));
    if (it == m.items_by_profile.end()) continue;
    for (const auto& item : it->second) {
      fprintf(f, "item.%s=%d|%s\n", p.c_str(), item.enabled ? 1 : 0, item.name.c_str());
    }
  }
  fclose(f);
  return true;
}

std::map<std::string, std::string> scan_disk_mod_dirs(const std::string& mods_root) {
  std::map<std::string, std::string> found;  // lowercase name -> full dir path (exact case key stored separately via dir_item)
  const std::string items_dir = join_path(mods_root, "items");
  std::vector<dir_item> ents;
  list_dir_once(items_dir, &ents);
  std::sort(ents.begin(), ents.end(), [](const dir_item& a, const dir_item& b) {
    return a.name < b.name;
  });
  for (const auto& e : ents) {
    if (!e.is_dir) continue;
    std::string safe;
    if (!mod_mgr_sanitize_name(e.name, &safe)) continue;
    found[safe] = join_path(items_dir, e.name);
  }
  return found;
}

bool load_state_unlocked(const std::string& local_state,
                         const std::string& game_dir,
                         const std::string& game_name,
                         mod_game_state* out,
                         stored_manifest* manifest_out = nullptr) {
  if (!out) return false;
  *out = mod_game_state{};
  out->game_name = game_name;
  out->mods_root = mod_mgr_game_root(local_state, game_dir, game_name);

  stored_manifest m = read_manifest(out->mods_root);
  out->mods_enabled = m.mods_enabled;
  out->active_profile = m.active_profile;
  out->profiles = m.profiles;

  auto disk_mods = scan_disk_mod_dirs(out->mods_root);
  const std::string pkey = to_lower(m.active_profile);
  const auto& ordered_refs = m.items_by_profile[pkey];

  std::set<std::string> seen_lower;
  std::vector<std::pair<std::string, bool>> final_list;
  for (const auto& ref : ordered_refs) {
    for (const auto& kv : disk_mods) {
      if (ieq(kv.first, ref.name) && seen_lower.insert(to_lower(kv.first)).second) {
        final_list.push_back({kv.first, ref.enabled});
        break;
      }
    }
  }
  for (const auto& kv : disk_mods) {
    if (seen_lower.insert(to_lower(kv.first)).second) {
      const bool default_on = !ieq(out->active_profile, "vanilla");
      final_list.push_back({kv.first, default_on});
    }
  }

  // Classify mods and compute inter-mod file conflicts across enabled mods.
  struct owner_rec {
    int mod_idx;
    std::string mod_name;
  };
  std::map<std::string, std::vector<owner_rec>> file_owners;

  for (size_t i = 0; i < final_list.size(); ++i) {
    mod_entry me;
    me.name = final_list[i].first;
    me.path = disk_mods[me.name];
    me.enabled = final_list[i].second;
    me.priority = static_cast<int>(i);
    std::vector<walked_file> files;
    me.loader_kind = classify_mod_entry(me.path, &files, &me);
    if (me.enabled && out->mods_enabled && !ieq(out->active_profile, "vanilla")) {
      for (const auto& wf : files) {
        if (ends_with_ci(wf.rel_lower, ".shim-removed")) continue;
        file_owners[wf.rel_lower].push_back({static_cast<int>(i), me.name});
      }
    }
    out->mods.push_back(std::move(me));
  }

  for (const auto& kv : file_owners) {
    if (kv.second.size() < 2) continue;
    mod_conflict cf;
    cf.rel_path = kv.first;
    cf.winner_mod = kv.second.back().mod_name;
    out->mods[kv.second.back().mod_idx].conflict_count++;
    for (size_t k = 0; k + 1 < kv.second.size(); ++k) {
      cf.shadowed_mods.push_back(kv.second[k].mod_name);
      out->mods[kv.second[k].mod_idx].conflict_count++;
    }
    out->conflicts.push_back(std::move(cf));
  }

  if (manifest_out) *manifest_out = std::move(m);
  return true;
}

std::string json_esc(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char hex[8];
          snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned>(c));
          out += hex;
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  return out;
}

bool read_pe_arch_match(const std::string& path, bool target_is_pe32) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  uint8_t hdr[4096] = {};
  const size_t n = fread(hdr, 1, sizeof(hdr), f);
  fclose(f);
  if (n < 64 || hdr[0] != 'M' || hdr[1] != 'Z') return false;
  const uint32_t pe_off = static_cast<uint32_t>(hdr[0x3C]) |
                          (static_cast<uint32_t>(hdr[0x3D]) << 8) |
                          (static_cast<uint32_t>(hdr[0x3E]) << 16) |
                          (static_cast<uint32_t>(hdr[0x3F]) << 24);
  if (pe_off > n || n - pe_off < 24) return false;
  if (hdr[pe_off] != 'P' || hdr[pe_off + 1] != 'E' ||
      hdr[pe_off + 2] != 0 || hdr[pe_off + 3] != 0)
    return false;
  const uint16_t machine = static_cast<uint16_t>(hdr[pe_off + 4]) |
                           (static_cast<uint16_t>(hdr[pe_off + 5]) << 8);
  const uint16_t want = target_is_pe32 ? 0x014Cu : 0x8664u;
  return machine == want;
}

}  // namespace

bool mod_mgr_sanitize_name(const std::string& raw, std::string* out) {
  std::string s = trim_str(raw);
  if (s.empty() || s.size() > 96) return false;
  if (s == "." || s == ".." || s.find("..") != std::string::npos) return false;
  std::string clean;
  clean.reserve(s.size());
  for (unsigned char ch : s) {
    if (ch < 0x20 || ch == '/' || ch == '\\' || ch == ':' ||
        ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' ||
        ch == '|') {
      clean.push_back('_');
    } else {
      clean.push_back(static_cast<char>(ch));
    }
  }
  clean = trim_str(clean);
  if (clean.empty() || clean == "." || clean == "..") return false;
  if (out) *out = std::move(clean);
  return true;
}

std::string mod_mgr_game_root(const std::string& local_state,
                              const std::string& game_dir,
                              const std::string& game_name) {
  std::string safe_game;
  if (!mod_mgr_sanitize_name(game_name, &safe_game)) safe_game = "_game";
  if (!local_state.empty()) {
    return join_path(join_path(local_state, "mods"), safe_game);
  }
  if (!game_dir.empty()) {
    return join_path(join_path(game_dir, ".tiramisu"), "mods");
  }
  return join_path("mods", safe_game);
}

std::string mod_mgr_ensure_mod_dir(const std::string& local_state,
                                   const std::string& game_dir,
                                   const std::string& game_name,
                                   const std::string& mod_name) {
  std::string safe_mod;
  if (!mod_mgr_sanitize_name(mod_name, &safe_mod)) return {};
  std::lock_guard<std::mutex> lk(g_mod_mgr_mu);
  const std::string root = mod_mgr_game_root(local_state, game_dir, game_name);
  const std::string mod_dir = join_path(join_path(root, "items"), safe_mod);
  if (!os_mkdir_p(mod_dir)) return {};

  mod_game_state st;
  stored_manifest m;
  load_state_unlocked(local_state, game_dir, game_name, &st, &m);
  const std::string pkey = to_lower(m.active_profile);
  auto& vec = m.items_by_profile[pkey];
  bool exists = false;
  for (const auto& r : vec) if (ieq(r.name, safe_mod)) exists = true;
  if (!exists) vec.push_back({safe_mod, !ieq(m.active_profile, "vanilla")});
  if (!ieq(m.active_profile, "default")) {
    auto& dvec = m.items_by_profile["default"];
    bool dex = false;
    for (const auto& r : dvec) if (ieq(r.name, safe_mod)) dex = true;
    if (!dex) dvec.push_back({safe_mod, true});
  }
  write_manifest(root, m);
  return mod_dir;
}

bool mod_mgr_load_state(const std::string& local_state,
                        const std::string& game_dir,
                        const std::string& game_name,
                        mod_game_state* out) {
  std::lock_guard<std::mutex> lk(g_mod_mgr_mu);
  return load_state_unlocked(local_state, game_dir, game_name, out);
}

bool mod_mgr_save_state(const mod_game_state& state) {
  std::lock_guard<std::mutex> lk(g_mod_mgr_mu);
  stored_manifest m = read_manifest(state.mods_root);
  m.mods_enabled = state.mods_enabled;
  if (!state.active_profile.empty()) m.active_profile = state.active_profile;
  for (const auto& p : state.profiles) {
    bool found = false;
    for (const auto& ep : m.profiles) if (ieq(ep, p)) found = true;
    if (!found) m.profiles.push_back(p);
  }
  auto& vec = m.items_by_profile[to_lower(m.active_profile)];
  vec.clear();
  for (const auto& mod : state.mods) {
    vec.push_back({mod.name, mod.enabled});
  }
  return write_manifest(state.mods_root, m);
}

bool mod_mgr_toggle_master(const std::string& local_state,
                           const std::string& game_dir,
                           const std::string& game_name,
                           bool enabled) {
  std::lock_guard<std::mutex> lk(g_mod_mgr_mu);
  mod_game_state st;
  stored_manifest m;
  load_state_unlocked(local_state, game_dir, game_name, &st, &m);
  m.mods_enabled = enabled;
  return write_manifest(st.mods_root, m);
}

bool mod_mgr_toggle_mod(const std::string& local_state,
                        const std::string& game_dir,
                        const std::string& game_name,
                        const std::string& mod_name,
                        bool enabled) {
  std::lock_guard<std::mutex> lk(g_mod_mgr_mu);
  mod_game_state st;
  stored_manifest m;
  load_state_unlocked(local_state, game_dir, game_name, &st, &m);
  auto& vec = m.items_by_profile[to_lower(m.active_profile)];
  if (vec.empty()) {
    for (const auto& me : st.mods) vec.push_back({me.name, me.enabled});
  }
  bool matched = false;
  for (auto& r : vec) {
    if (ieq(r.name, mod_name)) {
      r.enabled = enabled;
      matched = true;
    }
  }
  if (!matched) {
    for (const auto& me : st.mods) {
      if (ieq(me.name, mod_name)) {
        vec.push_back({me.name, enabled});
        matched = true;
        break;
      }
    }
  }
  return matched && write_manifest(st.mods_root, m);
}

bool mod_mgr_reorder_mods(const std::string& local_state,
                          const std::string& game_dir,
                          const std::string& game_name,
                          const std::vector<std::string>& ordered_names) {
  std::lock_guard<std::mutex> lk(g_mod_mgr_mu);
  mod_game_state st;
  stored_manifest m;
  load_state_unlocked(local_state, game_dir, game_name, &st, &m);
  std::unordered_map<std::string, bool> cur_en;
  for (const auto& me : st.mods) cur_en[to_lower(me.name)] = me.enabled;

  std::vector<profile_item_ref> next;
  std::set<std::string> used;
  for (const auto& nm : ordered_names) {
    for (const auto& me : st.mods) {
      if (ieq(me.name, nm) && used.insert(to_lower(me.name)).second) {
        next.push_back({me.name, cur_en[to_lower(me.name)]});
        break;
      }
    }
  }
  for (const auto& me : st.mods) {
    if (used.insert(to_lower(me.name)).second) {
      next.push_back({me.name, me.enabled});
    }
  }
  m.items_by_profile[to_lower(m.active_profile)] = std::move(next);
  return write_manifest(st.mods_root, m);
}

bool mod_mgr_move_mod(const std::string& local_state,
                      const std::string& game_dir,
                      const std::string& game_name,
                      const std::string& mod_name,
                      int delta) {
  std::lock_guard<std::mutex> lk(g_mod_mgr_mu);
  mod_game_state st;
  stored_manifest m;
  load_state_unlocked(local_state, game_dir, game_name, &st, &m);
  std::vector<profile_item_ref> next;
  for (const auto& me : st.mods) next.push_back({me.name, me.enabled});
  int idx = -1;
  for (int i = 0; i < static_cast<int>(next.size()); ++i) {
    if (ieq(next[i].name, mod_name)) { idx = i; break; }
  }
  if (idx < 0) return false;
  const int dst = std::max(0, std::min(static_cast<int>(next.size()) - 1, idx + delta));
  if (dst != idx) {
    auto item = next[idx];
    next.erase(next.begin() + idx);
    next.insert(next.begin() + dst, std::move(item));
  }
  m.items_by_profile[to_lower(m.active_profile)] = std::move(next);
  return write_manifest(st.mods_root, m);
}

bool mod_mgr_set_profile(const std::string& local_state,
                         const std::string& game_dir,
                         const std::string& game_name,
                         const std::string& profile_name) {
  std::string safe;
  if (!mod_mgr_sanitize_name(profile_name, &safe)) return false;
  std::lock_guard<std::mutex> lk(g_mod_mgr_mu);
  mod_game_state st;
  stored_manifest m;
  load_state_unlocked(local_state, game_dir, game_name, &st, &m);
  m.active_profile = safe;
  m.mods_enabled = !ieq(safe, "vanilla");
  bool dup = false;
  for (const auto& p : m.profiles) if (ieq(p, safe)) dup = true;
  if (!dup) m.profiles.push_back(safe);
  auto& vec = m.items_by_profile[to_lower(safe)];
  if (vec.empty() && !st.mods.empty()) {
    for (const auto& me : st.mods) {
      vec.push_back({me.name, !ieq(safe, "vanilla")});
    }
  }
  return write_manifest(st.mods_root, m);
}

bool mod_mgr_delete_mod(const std::string& local_state,
                        const std::string& game_dir,
                        const std::string& game_name,
                        const std::string& mod_name) {
  std::string safe;
  if (!mod_mgr_sanitize_name(mod_name, &safe)) return false;
  std::lock_guard<std::mutex> lk(g_mod_mgr_mu);
  mod_game_state st;
  stored_manifest m;
  load_state_unlocked(local_state, game_dir, game_name, &st, &m);
  std::string target_dir;
  for (const auto& me : st.mods) {
    if (ieq(me.name, safe)) { target_dir = me.path; break; }
  }
  if (target_dir.empty()) {
    const std::string cand = join_path(join_path(st.mods_root, "items"), safe);
    if (path_exists_any(cand)) target_dir = cand;
  }
  if (target_dir.empty()) return false;
  const bool rm_ok = remove_tree_os(target_dir);
  for (auto& kv : m.items_by_profile) {
    auto& v = kv.second;
    v.erase(std::remove_if(v.begin(), v.end(),
                           [&](const profile_item_ref& r) { return ieq(r.name, safe); }),
            v.end());
  }
  write_manifest(st.mods_root, m);
  return rm_ok;
}

bool mod_mgr_install_zip(const std::string& local_state,
                         const std::string& game_dir,
                         const std::string& game_name,
                         const std::string& mod_name,
                         const std::string& zip_path,
                         std::string* note_out) {
  std::string safe_mod;
  if (!mod_mgr_sanitize_name(mod_name, &safe_mod)) {
    if (note_out) *note_out = "invalid mod name";
    return false;
  }
  mz_zip_archive zip{};
  if (!mz_zip_reader_init_file(&zip, zip_path.c_str(), 0)) {
    if (note_out) *note_out = "not a valid zip archive";
    return false;
  }

  const int n = static_cast<int>(mz_zip_reader_get_num_files(&zip));
  if (n <= 0) {
    mz_zip_reader_end(&zip);
    if (note_out) *note_out = "empty zip archive";
    return false;
  }

  // Detect single non-loader outer wrapper folder so packages like
  // "CoolMod-v1.0/BepInEx/plugins/foo.dll" land cleanly as "BepInEx/plugins/foo.dll".
  std::string common_top;
  bool can_unwrap = true;
  for (int i = 0; i < n; ++i) {
    mz_zip_archive_file_stat st{};
    if (!mz_zip_reader_file_stat(&zip, i, &st) || st.m_is_directory) continue;
    std::string rel;
    if (!sanitize_zip_rel(st.m_filename, &rel)) {
      mz_zip_reader_end(&zip);
      if (note_out) *note_out = "zip contains unsafe path entry";
      return false;
    }
    if (rel.rfind("__MACOSX/", 0) == 0) continue;
    const size_t sl = rel.find('/');
    if (sl == std::string::npos) {
      can_unwrap = false;
      continue;
    }
    const std::string top = rel.substr(0, sl);
    if (common_top.empty()) common_top = top;
    else if (!ieq(common_top, top)) can_unwrap = false;
  }
  if (common_top.empty() || is_known_loader_top_dir(common_top)) {
    can_unwrap = false;
  }

  const std::string mod_dir = mod_mgr_ensure_mod_dir(local_state, game_dir, game_name, safe_mod);
  if (mod_dir.empty()) {
    mz_zip_reader_end(&zip);
    if (note_out) *note_out = "failed to create mod directory";
    return false;
  }

  int extracted = 0;
  int failed = 0;
  for (int i = 0; i < n; ++i) {
    mz_zip_archive_file_stat st{};
    if (!mz_zip_reader_file_stat(&zip, i, &st)) { ++failed; continue; }
    if (st.m_is_directory) continue;
    std::string rel;
    if (!sanitize_zip_rel(st.m_filename, &rel)) { ++failed; continue; }
    if (rel.rfind("__MACOSX/", 0) == 0) continue;
    if (can_unwrap && rel.size() > common_top.size() + 1 &&
        ieq(rel.substr(0, common_top.size()), common_top) &&
        rel[common_top.size()] == '/') {
      rel = rel.substr(common_top.size() + 1);
    }
    if (rel.empty()) continue;

    const std::string dst_path = join_path(mod_dir, rel);
    os_ensure_parents(dst_path);
    FILE* outf = fopen(dst_path.c_str(), "wb");
    if (!outf) { ++failed; continue; }
    struct write_ctx { FILE* f; bool err; } wctx{outf, false};
    auto write_cb = [](void* opq, mz_uint64, const void* buf, size_t len) -> size_t {
      auto* ctx = static_cast<write_ctx*>(opq);
      if (ctx->err) return 0;
      const size_t w = fwrite(buf, 1, len, ctx->f);
      if (w != len) ctx->err = true;
      return w;
    };
    const mz_bool ok = mz_zip_reader_extract_to_callback(&zip, i, write_cb, &wctx, 0);
    if (fclose(outf) != 0) wctx.err = true;
    if (ok && !wctx.err) ++extracted;
    else {
      ++failed;
#ifdef _WIN32
      DeleteFileA(dst_path.c_str());
#else
      unlink(dst_path.c_str());
#endif
    }
  }
  mz_zip_reader_end(&zip);
  if (note_out) {
    char nb[256];
    snprintf(nb, sizeof(nb), "installed '%s' (%d file(s), %d failed)",
             safe_mod.c_str(), extracted, failed);
    *note_out = nb;
  }
  return extracted > 0 && failed == 0;
}

static bool copy_file_os(const std::string& src, const std::string& dst) {
  os_ensure_parents(dst);
  FILE* fin = fopen(src.c_str(), "rb");
  if (!fin) return false;
  FILE* fout = fopen(dst.c_str(), "wb");
  if (!fout) { fclose(fin); return false; }
  std::vector<char> buf(256 * 1024);
  bool ok = true;
  while (true) {
    const size_t r = fread(buf.data(), 1, buf.size(), fin);
    if (r > 0 && fwrite(buf.data(), 1, r, fout) != r) { ok = false; break; }
    if (r < buf.size()) {
      if (ferror(fin)) ok = false;
      break;
    }
  }
  if (fclose(fout) != 0) ok = false;
  fclose(fin);
  return ok;
}

bool mod_mgr_install_dir(const std::string& local_state,
                         const std::string& game_dir,
                         const std::string& game_name,
                         const std::string& mod_name,
                         const std::string& src_dir,
                         std::string* note_out) {
  std::string safe_mod;
  if (!mod_mgr_sanitize_name(mod_name, &safe_mod)) {
    if (note_out) *note_out = "invalid mod name";
    return false;
  }
  if (!path_is_dir(src_dir)) {
    if (note_out) *note_out = "source directory not readable";
    return false;
  }
  const std::string dst_dir = mod_mgr_ensure_mod_dir(local_state, game_dir, game_name, safe_mod);
  if (dst_dir.empty()) {
    if (note_out) *note_out = "failed to create mod directory";
    return false;
  }
  int copied = 0, failed = 0;
  std::vector<std::pair<std::string, std::string>> stack;
  stack.push_back({norm_os_path(src_dir), dst_dir});
  while (!stack.empty()) {
    auto cur = std::move(stack.back());
    stack.pop_back();
    std::vector<dir_item> ents;
    list_dir_once(cur.first, &ents);
    for (const auto& e : ents) {
      std::string s = join_path(cur.first, e.name);
      std::string d = join_path(cur.second, e.name);
      if (e.is_dir) stack.push_back({std::move(s), std::move(d)});
      else if (copy_file_os(s, d)) ++copied;
      else ++failed;
    }
  }
  if (note_out) {
    char nb[256];
    snprintf(nb, sizeof(nb), "installed '%s' (%d file(s), %d failed)",
             safe_mod.c_str(), copied, failed);
    *note_out = nb;
  }
  return copied > 0 && failed == 0;
}

std::vector<std::string> mod_mgr_collect_preload_dlls(const std::string& local_state,
                                                      const std::string& game_dir,
                                                      const std::string& game_name,
                                                      bool target_is_pe32) {
  std::vector<std::string> proxy_out;
  std::vector<std::string> asi_out;
  mod_game_state st;
  if (!mod_mgr_load_state(local_state, game_dir, game_name, &st)) return {};
  if (!st.mods_enabled || ieq(st.active_profile, "vanilla")) return {};

  auto is_core_no_override_proxy = [](const std::string& base_lower) {
    return base_lower == "dxgi.dll" || base_lower == "d3d10.dll" ||
           base_lower == "d3d12.dll";
  };

  // Walk highest-priority mod first so higher-priority plugins win collisions.
  std::set<std::string> seen;
  for (int i = static_cast<int>(st.mods.size()) - 1; i >= 0; --i) {
    const auto& mod = st.mods[static_cast<size_t>(i)];
    if (!mod.enabled || (!mod.has_asi && !mod.has_proxy_dll)) continue;
    std::vector<walked_file> files;
    walk_mod_files_rec(mod.path, "", 0, &files);
    std::sort(files.begin(), files.end(), [](const walked_file& a, const walked_file& b) {
      return a.rel_lower < b.rel_lower;
    });
    for (const auto& wf : files) {
      const size_t sl = wf.rel_lower.rfind('/');
      const std::string base = (sl == std::string::npos) ? wf.rel_lower
                                                         : wf.rel_lower.substr(sl + 1);
      const bool is_asi = ends_with_ci(wf.rel_lower, ".asi");
      const bool is_proxy = !is_asi && is_proxy_dll_name(base) &&
                            !is_core_no_override_proxy(base);
      if (!is_asi && !is_proxy) continue;
      if (!seen.insert(wf.rel_lower).second) continue;
      if (read_pe_arch_match(wf.host_path, target_is_pe32)) {
        if (is_proxy) proxy_out.push_back(wf.host_path);
        else asi_out.push_back(wf.host_path);
      }
    }
  }
  proxy_out.insert(proxy_out.end(), asi_out.begin(), asi_out.end());
  return proxy_out;
}

std::string mod_mgr_state_to_json(const mod_game_state& state) {
  std::string j = "{";
  j += "\"game\":\"" + json_esc(state.game_name) + "\"";
  j += ",\"mods_enabled\":" + std::string(state.mods_enabled ? "true" : "false");
  j += ",\"active_profile\":\"" + json_esc(state.active_profile) + "\"";
  j += ",\"enabled_count\":" + std::to_string(state.enabled_count());
  j += ",\"profiles\":[";
  for (size_t i = 0; i < state.profiles.size(); ++i) {
    if (i) j += ",";
    j += "\"" + json_esc(state.profiles[i]) + "\"";
  }
  j += "],\"mods\":[";
  for (size_t i = 0; i < state.mods.size(); ++i) {
    const auto& m = state.mods[i];
    if (i) j += ",";
    j += "{\"name\":\"" + json_esc(m.name) + "\""
         ",\"enabled\":" + std::string(m.enabled ? "true" : "false") +
         ",\"priority\":" + std::to_string(m.priority) +
         ",\"loader\":\"" + json_esc(m.loader_kind) + "\""
         ",\"file_count\":" + std::to_string(m.file_count) +
         ",\"size_bytes\":" + std::to_string(static_cast<unsigned long long>(m.size_bytes)) +
         ",\"conflict_count\":" + std::to_string(m.conflict_count) +
         ",\"has_asi\":" + std::string(m.has_asi ? "true" : "false") +
         ",\"has_proxy_dll\":" + std::string(m.has_proxy_dll ? "true" : "false") +
         ",\"has_tombstones\":" + std::string(m.has_tombstones ? "true" : "false") + "}";
  }
  j += "],\"conflicts\":[";
  for (size_t i = 0; i < state.conflicts.size(); ++i) {
    const auto& c = state.conflicts[i];
    if (i) j += ",";
    j += "{\"path\":\"" + json_esc(c.rel_path) + "\""
         ",\"winner\":\"" + json_esc(c.winner_mod) + "\""
         ",\"shadowed\":[";
    for (size_t k = 0; k < c.shadowed_mods.size(); ++k) {
      if (k) j += ",";
      j += "\"" + json_esc(c.shadowed_mods[k]) + "\"";
    }
    j += "]}";
  }
  j += "]}";
  return j;
}

}  // namespace longan

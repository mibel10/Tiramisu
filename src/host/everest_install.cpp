// tiramisu/src/host/everest_install.cpp
// On-console Everest installer core (see everest_install.h).
#include "everest_install.h"

#include "vendor/miniz.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <vector>

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
#else
  #include <sys/stat.h>
  #include <unistd.h>
#endif

namespace longan {
namespace {

std::string lower(const std::string& s) {
  std::string r = s;
  for (char& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return r;
}

std::string trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && static_cast<unsigned char>(s[b]) <= ' ') ++b;
  while (e > b && static_cast<unsigned char>(s[e - 1]) <= ' ') --e;
  return s.substr(b, e - b);
}

std::string join_path(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  char last = a.back();
  if (last == '\\' || last == '/') return a + b;
#ifdef _WIN32
  return a + "\\" + b;
#else
  return a + "/" + b;
#endif
}

// True when both files exist and their bytes differ. MiniInstaller's
// Backup() copies (not moves) Celeste.exe into orig\ before MonoMod runs, so
// orig\Celeste.exe + Celeste.Mod.mm.dll + Celeste.exe all exist even when
// the patch never completed. Only a changed Celeste.exe proves it was
// applied; otherwise a failed install would be reported as working Everest
// and would launch vanilla (or half-patched) Celeste.
bool file_contents_differ(const std::string& a, const std::string& b) {
  FILE* fa = fopen(a.c_str(), "rb");
  if (!fa) return false;
  FILE* fb = fopen(b.c_str(), "rb");
  if (!fb) {
    fclose(fa);
    return false;
  }
  bool differ = false;
  // A patched Celeste.exe almost always has a different size; check that
  // first so the dashboard thread never reads tens of MB per refresh.
  if (fseek(fa, 0, SEEK_END) != 0 || fseek(fb, 0, SEEK_END) != 0) {
    differ = false;
  } else {
    const long sa = ftell(fa);
    const long sb = ftell(fb);
    if (sa < 0 || sb < 0) {
      differ = false;
    } else if (sa != sb) {
      differ = true;
    } else {
      rewind(fa);
      rewind(fb);
      char ba[65536];
      char bb[65536];
      for (;;) {
        const size_t na = fread(ba, 1, sizeof(ba), fa);
        const size_t nb = fread(bb, 1, sizeof(bb), fb);
        if (na != nb || (na && std::memcmp(ba, bb, na) != 0)) {
          differ = true;
          break;
        }
        if (na == 0) break;
      }
    }
  }
  fclose(fa);
  fclose(fb);
  return differ;
}

bool file_exists(const std::string& p) {
#ifdef _WIN32
  const DWORD a = GetFileAttributesA(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
  struct stat st {};
  return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
}

bool dir_exists(const std::string& p) {
#ifdef _WIN32
  const DWORD a = GetFileAttributesA(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
  struct stat st {};
  return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

bool ensure_dir(const std::string& p) {
  if (p.empty() || dir_exists(p)) return true;
  const size_t slash = p.find_last_of("\\/");
  if (slash != std::string::npos && slash > 0) ensure_dir(p.substr(0, slash));
#ifdef _WIN32
  return CreateDirectoryA(p.c_str(), nullptr) != 0 || dir_exists(p);
#else
  return mkdir(p.c_str(), 0755) == 0 || dir_exists(p);
#endif
}

// Everest's release zip is the desktop bundle: it carries macOS/Linux
// natives and its own FNA/FNA3D/FAudio/SDL2 builds. On the console the host
// hands its D3D11 device to the FNA3D compiled into Tiramisu, and the game's
// FNA/FNA3D/FAudio/SDL2 are the builds that stack was tested with.
// Overwriting them with the zip's copies can break rendering/audio, so:
//   * non-Windows natives are never extracted (they cannot load on UWP);
//   * an existing console runtime DLL is kept, never overwritten.
// The installer's own files (MiniInstaller.exe, Celeste.Mod.mm.dll,
// MonoMod/Cecil, ...) always overwrite: a stale payload from a different
// Everest release must not be run.
bool ends_with(const std::string& s, const char* suffix) {
  const size_t n = std::strlen(suffix);
  return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

bool is_non_windows_native(const std::string& base_name) {
  if (ends_with(base_name, ".dylib")) return true;
  // libFAudio.so.0, libFNA3D.so.0, libSDL2-2.0.so.0, liblua53.so, ...
  return base_name.rfind("lib", 0) == 0 &&
         base_name.find(".so") != std::string::npos;
}

bool is_console_runtime_lib(const std::string& base_name) {
  static const char* const k_libs[] = {
      "fna.dll", "fna3d.dll", "faudio.dll", "sdl2.dll", "libtheorafile.dll"};
  for (const char* lib : k_libs) {
    if (base_name == lib) return true;
  }
  return false;
}

// Normalize a zip entry name to a safe relative path. Rejects absolute,
// drive-letter, UNC and ".." entries so a hostile archive can never write
// outside the game directory.
bool safe_rel(const std::string& raw, std::string* out) {
  std::string s = raw;
  for (char& c : s) {
    if (c == '\\') c = '/';
  }
  if (s.empty() || s[0] == '/') return false;
  if (s.size() >= 2 && s[1] == ':') return false;
  std::vector<std::string> parts;
  size_t i = 0;
  while (i <= s.size()) {
    size_t j = s.find('/', i);
    if (j == std::string::npos) j = s.size();
    const std::string part = s.substr(i, j - i);
    i = j + 1;
    if (part.empty() || part == ".") continue;
    if (part == "..") return false;
    parts.push_back(part);
  }
  if (parts.empty()) return false;
  out->clear();
  for (size_t k = 0; k < parts.size(); ++k) {
    if (k) out->push_back('/');
    *out += parts[k];
  }
  return true;
}

}  // namespace

std::string everest_legacy_release_api_url() {
  return std::string("https://api.github.com/repos/EverestAPI/Everest/"
                     "releases/tags/") +
         kEverestLegacyTag;
}

bool everest_has_installer(const std::string& game_dir) {
  if (game_dir.empty()) return false;
  return file_exists(join_path(game_dir, "MiniInstaller.exe"));
}

std::string everest_installer_path(const std::string& game_dir) {
  if (!everest_has_installer(game_dir)) return {};
  return join_path(game_dir, "MiniInstaller.exe");
}

bool everest_has_celeste_exe(const std::string& game_dir) {
  if (game_dir.empty()) return false;
  return file_exists(join_path(game_dir, "Celeste.exe")) ||
         file_exists(join_path(game_dir, "celeste.exe"));
}

bool everest_payload_present(const std::string& game_dir) {
  if (game_dir.empty()) return false;
  return everest_has_installer(game_dir) ||
         file_exists(join_path(game_dir, "MiniInstaller-win.exe")) ||
         file_exists(join_path(game_dir, "MiniInstaller-win64.exe")) ||
         file_exists(join_path(game_dir, "MiniInstaller.dll"));
}

bool everest_restore_missing_exe(const std::string& game_dir) {
  if (game_dir.empty()) return false;
  // Any existing game exe (either case) must never be overwritten: a
  // half-patched or user-modified exe is the installer's business, not a
  // backup restore's.
  if (file_exists(join_path(game_dir, "Celeste.exe")) ||
      file_exists(join_path(game_dir, "celeste.exe")))
    return false;
  const std::string orig =
      join_path(join_path(game_dir, "orig"), "Celeste.exe");
  if (!file_exists(orig)) return false;
  FILE* in = fopen(orig.c_str(), "rb");
  if (!in) return false;
  const std::string celeste = join_path(game_dir, "Celeste.exe");
  FILE* out = fopen(celeste.c_str(), "wb");
  if (!out) {
    fclose(in);
    return false;
  }
  char buf[65536];
  bool ok = true;
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
    if (fwrite(buf, 1, n, out) != n) {
      ok = false;
      break;
    }
  }
  if (ferror(in)) ok = false;
  fclose(in);
  fclose(out);
  if (!ok) remove(celeste.c_str());
  return ok;
}

bool everest_modern_layout(const std::string& game_dir) {
  if (game_dir.empty()) return false;
  return file_exists(join_path(game_dir, "Celeste.dll"));
}

bool everest_is_installed(const std::string& game_dir) {
  if (game_dir.empty()) return false;
  // The modern .NET rewrite leaves Celeste.dll; that layout is not bootable
  // here. Check it first: the rewrite can also leave root Everest.dll /
  // everest.yaml markers, which must not be mistaken for a bootable install.
  if (everest_modern_layout(game_dir)) return false;
  // Legacy in-place patch: the installer copies the original game into
  // orig\ and MonoMod injects Celeste.Mod.mm.dll into Celeste.exe. The copy
  // happens before the patch, so the three files alone are also the state
  // of an aborted install; the patched exe must differ from the backup.
  const std::string celeste_exe = join_path(game_dir, "Celeste.exe");
  const std::string orig_exe = join_path(join_path(game_dir, "orig"), "Celeste.exe");
  const bool legacy =
      file_exists(orig_exe) &&
      file_exists(join_path(game_dir, "Celeste.Mod.mm.dll")) &&
      file_exists(celeste_exe) && file_contents_differ(celeste_exe, orig_exe);
  if (legacy) return true;
  // Older/alternate distributions put the loader at the root. Keep these
  // markers even though the pinned zip does not use them.
  return file_exists(join_path(game_dir, "Everest.dll")) ||
         file_exists(join_path(game_dir, "everest.yaml"));
}

std::string everest_version(const std::string& game_dir) {
  const std::string yml = join_path(game_dir, "everest.yaml");
  FILE* f = fopen(yml.c_str(), "rb");
  if (!f) return {};
  std::string text;
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
  fclose(f);
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) nl = text.size();
    const std::string line = trim(text.substr(pos, nl - pos));
    pos = nl + 1;
    const size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    if (lower(trim(line.substr(0, colon))) == "version") {
      return trim(line.substr(colon + 1));
    }
  }
  return {};
}

std::string everest_pick_main_zip_url(const std::string& release_json) {
  // GitHub's REST API pretty-prints JSON ("browser_download_url": "https:…",
  // a space after the colon), while the offline fixtures used to be written
  // minified. Skip whitespace around ':' instead of matching one exact byte
  // layout, or the on-console lookup finds no asset on the real response.
  const std::string key = "\"browser_download_url\"";
  auto skip_ws = [&release_json](size_t i) {
    while (i < release_json.size() &&
           (release_json[i] == ' ' || release_json[i] == '\t' ||
            release_json[i] == '\r' || release_json[i] == '\n'))
      ++i;
    return i;
  };
  size_t pos = 0;
  while ((pos = release_json.find(key, pos)) != std::string::npos) {
    size_t i = skip_ws(pos + key.size());
    if (i >= release_json.size() || release_json[i] != ':') {
      pos = i;
      continue;
    }
    i = skip_ws(i + 1);
    if (i >= release_json.size() || release_json[i] != '"') {
      pos = i;
      continue;
    }
    ++i;
    const size_t e = release_json.find('"', i);
    if (e == std::string::npos) break;
    const std::string url = release_json.substr(i, e - i);
    if (url.size() >= 9 && url.compare(url.size() - 9, 9, "/main.zip") == 0)
      return url;
    pos = e;
  }
  return {};
}

int everest_extract_zip(const std::string& zip_path,
                        const std::string& game_dir,
                        std::string* note_out) {
  if (!dir_exists(game_dir)) {
    if (note_out) *note_out = "game directory missing";
    return -1;
  }
  mz_zip_archive zip{};
  if (!mz_zip_reader_init_file(&zip, zip_path.c_str(), 0)) {
    if (note_out) *note_out = "not a valid zip archive";
    return -1;
  }
  const int n = static_cast<int>(mz_zip_reader_get_num_files(&zip));
  if (n <= 0) {
    mz_zip_reader_end(&zip);
    if (note_out) *note_out = "empty zip archive";
    return -1;
  }

  // Unwrap a single outer folder (e.g. "Everest-v1.6722/Everest.dll").
  std::string common_top;
  bool can_unwrap = true;
  for (int i = 0; i < n; ++i) {
    mz_zip_archive_file_stat st{};
    if (!mz_zip_reader_file_stat(&zip, i, &st) || st.m_is_directory) continue;
    std::string rel;
    if (!safe_rel(st.m_filename, &rel)) {
      mz_zip_reader_end(&zip);
      if (note_out) *note_out = "zip contains unsafe path entry";
      return -1;
    }
    const size_t sl = rel.find('/');
    if (sl == std::string::npos) {
      can_unwrap = false;
      continue;
    }
    const std::string top = rel.substr(0, sl);
    if (common_top.empty()) common_top = top;
    else if (lower(common_top) != lower(top)) can_unwrap = false;
  }
  if (common_top.empty()) can_unwrap = false;

  int extracted = 0;
  int kept = 0;
  int skipped = 0;
  int failed = 0;
  for (int i = 0; i < n; ++i) {
    mz_zip_archive_file_stat st{};
    if (!mz_zip_reader_file_stat(&zip, i, &st)) { ++failed; continue; }
    if (st.m_is_directory) continue;
    std::string rel;
    if (!safe_rel(st.m_filename, &rel)) { ++failed; continue; }
    if (rel.rfind("__MACOSX/", 0) == 0) continue;
    if (can_unwrap && rel.size() > common_top.size() + 1 &&
        lower(rel.substr(0, common_top.size())) == lower(common_top) &&
        rel[common_top.size()] == '/') {
      rel = rel.substr(common_top.size() + 1);
    }
    if (rel.empty()) continue;
    const size_t name_pos = rel.find_last_of("/\\");
    const std::string base =
        lower(rel.substr(name_pos == std::string::npos ? 0 : name_pos + 1));
    if (is_non_windows_native(base)) {
      ++skipped;
      continue;
    }
    const std::string dst = join_path(game_dir, rel);
    if (is_console_runtime_lib(base) && file_exists(dst)) {
      ++kept;
      continue;
    }
    const size_t slash = dst.find_last_of("\\/");
    if (slash != std::string::npos) ensure_dir(dst.substr(0, slash));
    FILE* outf = fopen(dst.c_str(), "wb");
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
    if (ok && !wctx.err) {
      ++extracted;
    } else {
      ++failed;
#ifdef _WIN32
      DeleteFileA(dst.c_str());
#else
      unlink(dst.c_str());
#endif
    }
  }
  mz_zip_reader_end(&zip);
  if (note_out) {
    char nb[192];
    std::snprintf(nb, sizeof(nb),
                  "Everest: %d file(s) written, %d kept, %d skipped, "
                  "%d failed",
                  extracted, kept, skipped, failed);
    *note_out = nb;
  }
  return failed == 0 ? extracted : -1;
}

}  // namespace longan

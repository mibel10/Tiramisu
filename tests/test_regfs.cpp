// tiramisu/tests/test_regfs.cpp
// Registry/FS hardening regression tests (2026-12-22, audit items 6-8):
//   6. atomic hive write (tmp+rename, stale tmp harmless), raised caps
//      (>256 keys, >512 values, >128 handles, long names/paths, big
//      values persisted in full), WOW64 redirection + shared keys.
//   7. long-path \\?\ form construction, deep-path stat/rename/remove/
//      delete/enumerate.
//   8. case-create collision: a write resolve reuses an existing
//      case-variant instead of forking a second file.
// Host-side direct calls, like test_reg's Batch 2b block. No guest PE.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_reg.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

extern "C" {
TRT_GUEST_ABI int trt_RegOpenKeyExA(u64, const char*, u32, u32, void**);
TRT_GUEST_ABI int trt_RegCreateKeyExA(u64, const char*, u32, void*, u32, u32,
                                      void*, void**, u32*);
TRT_GUEST_ABI int trt_RegSetValueExA(u64, const char*, u32, u32, const u8*,
                                     u32);
TRT_GUEST_ABI int trt_RegQueryValueExA(u64, const char*, u32*, u32*, u8*, u32*);
TRT_GUEST_ABI int trt_RegEnumKeyExA(u64, u32, char*, u32*, u32*, char*, u32*,
                                    void*);
TRT_GUEST_ABI int trt_RegGetValueA(u64, const char*, const char*, u32, u32*,
                                   u8*, u32*);
TRT_GUEST_ABI int trt_RegCloseKey(u64);
TRT_GUEST_ABI void* trt_FindFirstFileW(const u16*, void*);
TRT_GUEST_ABI int trt_FindNextFileW(void*, void*);
TRT_GUEST_ABI int trt_FindClose(void*);
}

namespace {
int failures = 0;
#define CHECK(cond, msg)                                       \
  do {                                                         \
    if (cond) printf("  PASS %s\n", msg);                      \
    else { printf("  FAIL %s\n", msg); ++failures; }           \
  } while (0)

constexpr u64 HKCU = 0x80000001ull;
constexpr u64 HKLM = 0x80000002ull;
constexpr u32 KEY_WOW64_64KEY = 0x0100;
constexpr u32 KEY_WOW64_32KEY = 0x0200;

u64 create_key(u64 root, const char* path, u32 sam = 0) {
  void* h = nullptr;
  if (trt_RegCreateKeyExA(root, path, 0, nullptr, 0, sam, nullptr, &h,
                          nullptr) != 0)
    return 0;
  return (u64)(uintptr_t)h;
}
u64 open_key(u64 root, const char* path, u32 sam = 0) {
  void* h = nullptr;
  if (trt_RegOpenKeyExA(root, path, 0, sam, &h) != 0) return 0;
  return (u64)(uintptr_t)h;
}
bool set_dword(u64 key, const char* name, u32 v) {
  return trt_RegSetValueExA(key, name, 0, 4, (const u8*)&v, 4) == 0;
}
bool get_dword(u64 key, const char* name, u32* out) {
  u32 cb = 4, ty = 0;
  return trt_RegQueryValueExA(key, name, nullptr, &ty, (u8*)out, &cb) == 0 &&
         ty == 4 && cb == 4;
}
bool file_exists(const std::string& p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0;
}
std::string read_all(const std::string& p) {
  FILE* f = fopen(p.c_str(), "rb");
  if (!f) return {};
  std::string out;
  char buf[8192];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
  fclose(f);
  return out;
}
void write_all(const std::string& p, const std::string& data) {
  FILE* f = fopen(p.c_str(), "wb");
  if (f) { fwrite(data.data(), 1, data.size(), f); fclose(f); }
}
std::vector<u16> widen(const char* s) {
  std::vector<u16> w;
  for (; *s; ++s) w.push_back((u16)(u8)*s);
  w.push_back(0);
  return w;
}
int count_entries(const std::string& dir) {
  DIR* d = opendir(dir.c_str());
  if (!d) return -1;
  int n = 0;
  while (dirent* e = readdir(d))
    if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) ++n;
  closedir(d);
  return n;
}
}  // namespace

int main() {
  char tmpl[] = "/tmp/trt-regfs-XXXXXX";
  const char* tmp = mkdtemp(tmpl);
  if (!tmp) { printf("mkdtemp failed\n"); return 2; }
  const std::string croot = std::string(tmp) + "/drive_c";
  const std::string zroot = std::string(tmp) + "/game";
  mkdir(croot.c_str(), 0755);
  mkdir(zroot.c_str(), 0755);
  trt_vfs_mount("c:", croot.c_str());
  trt_vfs_mount("z:", zroot.c_str());
  const u16 hive_guest[] = {'C', ':', '\\', 'r', 'e', 'g', 'i', 's',
                            't', 'r', 'y', '.', 'h', 'i', 'v', 0};
  trt_registry_set_hive_path(hive_guest);
  const std::string hive = croot + "/registry.hiv";
  printf("tiramisu registry/FS hardening test (%s)\n", tmp);

  // ---- 6a. atomic hive -------------------------------------------------
  {
    const u64 k = create_key(HKCU, "Software\\RegFsTest");
    CHECK(k != 0, "create HKCU\\Software\\RegFsTest");
    CHECK(set_dword(k, "Alpha", 0xA1), "set Alpha");
    CHECK(file_exists(hive), "hive exists after write");
    CHECK(!file_exists(hive + ".tmp"), "no temp file left after write");
    // A stale temp from a crashed write must not corrupt the next write.
    write_all(hive + ".tmp", "GARBAGE FROM A CRASHED WRITE\n");
    CHECK(set_dword(k, "Beta", 0xB2), "set Beta over stale temp");
    CHECK(!file_exists(hive + ".tmp"), "stale temp consumed by rename");
    const std::string text = read_all(hive);
    CHECK(text.find("Alpha") != std::string::npos &&
              text.find("Beta") != std::string::npos,
          "hive carries both values after atomic replaces");
    trt_RegCloseKey(k);
  }

  // ---- 6b. caps ---------------------------------------------------------
  {
    const u64 many = create_key(HKCU, "Software\\RegFsMany");
    bool ok = many != 0;
    for (int i = 0; ok && i < 280; ++i) {  // > old 256-key cap
      char sub[32];
      snprintf(sub, sizeof(sub), "Key%03d", i);
      const u64 h = create_key(many, sub);
      ok = h != 0;
      if (h) trt_RegCloseKey(h);
    }
    CHECK(ok, "280 subkeys created (old cap 256)");
    int counted = 0;
    for (;;) {
      char name[300];
      u32 len = sizeof(name);
      if (trt_RegEnumKeyExA(many, (u32)counted, name, &len, nullptr, nullptr,
                            nullptr, nullptr) != 0)
        break;
      ++counted;
    }
    CHECK(counted == 280, "all 280 subkeys enumerate");
    trt_RegCloseKey(many);
  }
  {
    const u64 k = create_key(HKCU, "Software\\RegFsValues");
    bool ok = k != 0;
    for (int i = 0; ok && i < 550; ++i) {  // > old 512-value cap
      char name[32];
      snprintf(name, sizeof(name), "Value%03d", i);
      ok = set_dword(k, name, (u32)i);
    }
    CHECK(ok, "550 values set (old cap 512)");
    u32 v = 0;
    CHECK(get_dword(k, "Value549", &v) && v == 549, "550th value reads back");
    trt_RegCloseKey(k);
  }
  {
    // > old 128-handle cap: 200 simultaneous opens of one key.
    std::vector<u64> handles;
    for (int i = 0; i < 200; ++i) {
      const u64 h = open_key(HKCU, "Software\\RegFsTest");
      if (!h) break;
      handles.push_back(h);
    }
    CHECK(handles.size() == 200, "200 simultaneous key handles (old cap 128)");
    for (u64 h : handles) trt_RegCloseKey(h);
  }
  {
    // Long key name (200), long value name (300), deep path (>256 total).
    const std::string long_key(200, 'K');
    const u64 k = create_key(HKCU, ("Software\\" + long_key).c_str());
    CHECK(k != 0, "200-char key name creates");
    const std::string long_val(300, 'V');
    CHECK(k && set_dword(k, long_val.c_str(), 7), "300-char value name sets");
    u32 v = 0;
    CHECK(k && get_dword(k, long_val.c_str(), &v) && v == 7,
          "300-char value name reads back");
    if (k) trt_RegCloseKey(k);
    std::string deep = "Software";
    for (int i = 0; i < 10; ++i) deep += "\\Level01234567890123456789";
    const u64 dk = create_key(HKCU, deep.c_str());
    CHECK(dk != 0 && deep.size() > 256, "deep key path (>256 chars) creates");
    CHECK(dk && set_dword(dk, "Deep", 9), "deep key value sets");
    if (dk) trt_RegCloseKey(dk);
    const u64 reopened = open_key(HKCU, deep.c_str());
    v = 0;
    CHECK(reopened && get_dword(reopened, "Deep", &v) && v == 9,
          "deep key path reopens with value");
    if (reopened) trt_RegCloseKey(reopened);
  }
  {
    // Big binary value: persisted in full (old hex cap ~1023 bytes).
    const u64 k = create_key(HKCU, "Software\\RegFsBig");
    std::vector<u8> blob(8192);
    for (size_t i = 0; i < blob.size(); ++i) blob[i] = (u8)(i * 31 + 7);
    CHECK(k && trt_RegSetValueExA(k, "Blob", 0, 3, blob.data(),
                                  (u32)blob.size()) == 0,
          "8192-byte binary value sets");
    std::vector<u8> back(8192);
    u32 cb = (u32)back.size(), ty = 0;
    CHECK(k && trt_RegQueryValueExA(k, "Blob", nullptr, &ty, back.data(),
                                    &cb) == 0 &&
              cb == 8192 && back == blob,
          "8192-byte binary value reads back");
    // Oversize is refused, not silently truncated.
    CHECK(k && trt_RegSetValueExA(k, "Huge", 0, 3, nullptr,
                                  16u * 1024u * 1024u + 1) == 87,
          "value over 16MiB cap refused with ERROR_INVALID_PARAMETER");
    if (k) trt_RegCloseKey(k);
  }

  // ---- 6c. WOW64 redirection -------------------------------------------
  {
    const u64 k32 = create_key(HKLM, "SOFTWARE\\RegFsWow", KEY_WOW64_32KEY);
    CHECK(k32 != 0, "create HKLM\\SOFTWARE\\RegFsWow in 32-bit view");
    CHECK(k32 && set_dword(k32, "View", 32), "set View=32 in 32-bit view");
    if (k32) trt_RegCloseKey(k32);
    CHECK(open_key(HKLM, "SOFTWARE\\RegFsWow") == 0,
          "32-bit-view key invisible in 64-bit view");
    const u64 again = open_key(HKLM, "SOFTWARE\\RegFsWow", KEY_WOW64_32KEY);
    u32 v = 0;
    CHECK(again && get_dword(again, "View", &v) && v == 32,
          "32-bit-view key reopens via KEY_WOW64_32KEY");
    if (again) trt_RegCloseKey(again);
    const u64 physical = open_key(HKLM, "SOFTWARE\\WOW6432Node\\RegFsWow");
    CHECK(physical != 0, "key physically under WOW6432Node");
    if (physical) trt_RegCloseKey(physical);

    const u64 k64 = create_key(HKLM, "SOFTWARE\\RegFsWow64", KEY_WOW64_64KEY);
    CHECK(k64 && set_dword(k64, "View", 64), "set View=64 in 64-bit view");
    if (k64) trt_RegCloseKey(k64);
    CHECK(open_key(HKLM, "SOFTWARE\\RegFsWow64", KEY_WOW64_32KEY) == 0,
          "64-bit-view key invisible in 32-bit view");
    // RRF_SUBKEY_WOW6432KEY (0x20000) selects the 32-bit view in RegGetValue.
    u32 gv = 0, cb = 4, ty = 0;
    CHECK(trt_RegGetValueA(HKLM, "SOFTWARE\\RegFsWow", "View", 0x20000, &ty,
                           (u8*)&gv, &cb) == 0 && gv == 32,
          "RegGetValue RRF_SUBKEY_WOW6432KEY reads 32-bit view");
    gv = 0; cb = 4;
    CHECK(trt_RegGetValueA(HKLM, "SOFTWARE\\RegFsWow64", "View", 0x10000, &ty,
                           (u8*)&gv, &cb) == 0 && gv == 64,
          "RegGetValue RRF_SUBKEY_WOW6464KEY reads 64-bit view");
    // Shared subkey: not redirected.
    const u64 shared = create_key(
        HKLM, "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Setup\\RegFsShared",
        KEY_WOW64_32KEY);
    CHECK(shared && set_dword(shared, "S", 1), "shared key set via 32-bit view");
    if (shared) trt_RegCloseKey(shared);
    const u64 shared64 = open_key(
        HKLM, "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Setup\\RegFsShared");
    CHECK(shared64 != 0, "shared key visible in 64-bit view (not redirected)");
    if (shared64) trt_RegCloseKey(shared64);
    // Already-redirected path is never double-redirected; seed is there.
    const u64 steam = open_key(HKLM, "SOFTWARE\\WOW6432Node\\Valve\\Steam",
                               KEY_WOW64_32KEY);
    CHECK(steam != 0, "WOW6432Node seed opens via 32-bit view (no double redirect)");
    if (steam) trt_RegCloseKey(steam);
    // HKCU is shared: 32-bit view write visible without the flag.
    const u64 cu = create_key(HKCU, "Software\\RegFsCu", KEY_WOW64_32KEY);
    CHECK(cu && set_dword(cu, "C", 3), "HKCU set via 32-bit view");
    if (cu) trt_RegCloseKey(cu);
    const u64 cu2 = open_key(HKCU, "Software\\RegFsCu");
    CHECK(cu2 != 0, "HKCU not redirected");
    if (cu2) trt_RegCloseKey(cu2);
  }

  {
    // Registry names are case-insensitive (case-preserving) on Windows.
    const u64 k = create_key(HKCU, "Software\\RegFsCase");
    CHECK(k && set_dword(k, "MiXeD", 42), "set MiXeD value");
    if (k) trt_RegCloseKey(k);
    const u64 k2 = open_key(HKCU, "SOFTWARE\\REGFSCASE");
    u32 v = 0;
    CHECK(k2 && get_dword(k2, "mixed", &v) && v == 42,
          "key/value lookup is case-insensitive");
    if (k2) trt_RegCloseKey(k2);
  }

  // ---- 6d. hive survives a simulated restart ---------------------------
  {
    // Garbage temp (crashed write) + reload from the real hive.
    write_all(hive + ".tmp", "PARTIAL WRITE THAT NEVER RENAMED\n");
    trt_registry_set_hive_path(hive_guest);  // resets loaded flag
    const u64 k = open_key(HKCU, "Software\\RegFsTest");
    u32 a = 0, b = 0;
    CHECK(k && get_dword(k, "Alpha", &a) && a == 0xA1 &&
              get_dword(k, "Beta", &b) && b == 0xB2,
          "values survive restart; crashed temp ignored");
    if (k) trt_RegCloseKey(k);
    const u64 big = open_key(HKCU, "Software\\RegFsBig");
    std::vector<u8> back(8192);
    u32 cb = (u32)back.size(), ty = 0;
    bool ok = big && trt_RegQueryValueExA(big, "Blob", nullptr, &ty,
                                          back.data(), &cb) == 0 && cb == 8192;
    for (size_t i = 0; ok && i < back.size(); ++i)
      ok = back[i] == (u8)(i * 31 + 7);
    CHECK(ok, "8192-byte value survives restart in full");
    if (big) trt_RegCloseKey(big);
    const u64 wow = open_key(HKLM, "SOFTWARE\\RegFsWow", KEY_WOW64_32KEY);
    u32 v = 0;
    CHECK(wow && get_dword(wow, "View", &v) && v == 32,
          "WOW6432Node key survives restart in 32-bit view");
    if (wow) trt_RegCloseKey(wow);
  }

  // ---- 7. long-path form + deep-path ops --------------------------------
  {
    char out[512];
    CHECK(trt_vfs_longpath_form("C:/a/b/c.dat", out, sizeof(out)) == 0 &&
              strcmp(out, "\\\\?\\C:\\a\\b\\c.dat") == 0,
          "longpath form: drive path prefixed, slashes converted");
    CHECK(trt_vfs_longpath_form("c:\\x", out, sizeof(out)) == 0 &&
              strcmp(out, "\\\\?\\c:\\x") == 0,
          "longpath form: lowercase drive");
    CHECK(trt_vfs_longpath_form("relative\\path", out, sizeof(out)) != 0,
          "longpath form: relative path refused");
    CHECK(trt_vfs_longpath_form("\\\\?\\C:\\x", out, sizeof(out)) != 0,
          "longpath form: already-prefixed refused");
    CHECK(trt_vfs_longpath_form("\\\\server\\share\\x", out, sizeof(out)) != 0,
          "longpath form: UNC refused (needs \\\\?\\UNC\\)");
    CHECK(trt_vfs_longpath_form("C:\\long\\path", out, 8) != 0,
          "longpath form: too-small buffer refused");
    const u16 wpath[] = {'D', ':', '/', 'a', '/', 'b', 0};
    u16 wout[64];
    CHECK(trt_vfs_longpath_form_w(wpath, wout, 64) == 0 && wout[0] == '\\' &&
              wout[1] == '\\' && wout[2] == '?' && wout[3] == '\\' &&
              wout[4] == 'D' && wout[6] == '\\' && wout[8] == '\\',
          "longpath form (wide): prefixed, slashes converted");

    // Deep host path (>300 chars): mkdir/stat/rename/remove/enumerate.
    std::string deep = croot;
    for (int i = 0; i < 12; ++i) deep += "/deep-directory-level-0123456789";
    CHECK(deep.size() > 300, "deep test path exceeds 300 chars");
    CHECK(trt_vfs_mkdir_p(deep.c_str()) == 0, "mkdir_p deep path");
    const std::string file = deep + "/payload.bin";
    write_all(file, "payload");
    int is_dir = -1;
    u64 size = 0;
    CHECK(trt_vfs_stat(file.c_str(), &is_dir, &size) == 0 && is_dir == 0 &&
              size == 7,
          "stat deep file");
    const std::string renamed = deep + "/payload2.bin";
    CHECK(trt_vfs_rename_host(file.c_str(), renamed.c_str()) == 0 &&
              file_exists(renamed) && !file_exists(file),
          "rename deep file");
    // Enumerate the deep directory through the guest FindFirstFile surface.
    std::string guest = "C:";
    for (int i = 0; i < 12; ++i) guest += "\\deep-directory-level-0123456789";
    guest += "\\*";
    const std::vector<u16> wguest = widen(guest.c_str());
    std::vector<u8> find_data(1024, 0);
    void* fh = trt_FindFirstFileW(wguest.data(), find_data.data());
    bool found = false;
    if (fh && fh != (void*)(uintptr_t)-1) {
      for (;;) {
        // WIN32_FIND_DATAW.cFileName at offset 44 (u16[260]).
        const u16* name = (const u16*)(find_data.data() + 44);
        char narrow[64] = {};
        for (int i = 0; name[i] && i < 63; ++i) narrow[i] = (char)name[i];
        if (strcmp(narrow, "payload2.bin") == 0) found = true;
        if (!trt_FindNextFileW(fh, find_data.data())) break;
      }
      trt_FindClose(fh);
    }
    CHECK(found, "enumerate deep directory finds the file");
    CHECK(trt_vfs_remove_host(renamed.c_str()) == 0 && !file_exists(renamed),
          "remove deep file");
    // Guest delete of a deep file (delete path end to end).
    write_all(file, "again");
    std::string guest_file = "C:";
    for (int i = 0; i < 12; ++i) guest_file += "\\deep-directory-level-0123456789";
    guest_file += "\\payload.bin";
    const std::vector<u16> wgf = widen(guest_file.c_str());
    u32 win_err = 0;
    CHECK(trt_vfs_delete_file_utf16(wgf.data(), &win_err) == 0 &&
              !file_exists(file),
          "guest DeleteFile on deep path");
  }

  // ---- 8. case-create collision -----------------------------------------
  {
    mkdir((croot + "/SaveDir").c_str(), 0755);
    write_all(croot + "/SaveDir/save.dat", "original");
    char host[1024];
    const std::vector<u16> w1 = widen("C:\\savedir\\SAVE.DAT");
    CHECK(trt_vfs_resolve_utf16_rw(w1.data(), 1, host, sizeof(host)) == 0 &&
              std::string(host) == croot + "/SaveDir/save.dat",
          "write resolve reuses existing case-variant (leaf+parent)");
    // Writing through the resolved path reuses the one file.
    write_all(host, "updated");
    CHECK(count_entries(croot + "/SaveDir") == 1 &&
              read_all(croot + "/SaveDir/save.dat") == "updated",
          "no case-variant fork created");
    const std::vector<u16> w2 = widen("C:\\SAVEDIR\\other.dat");
    CHECK(trt_vfs_resolve_utf16_rw(w2.data(), 1, host, sizeof(host)) == 0 &&
              std::string(host) == croot + "/SaveDir/other.dat",
          "write resolve fixes parent casing, keeps new leaf name");
    const std::vector<u16> w3 = widen("C:\\SaveDir\\NewFile.TXT");
    CHECK(trt_vfs_resolve_utf16_rw(w3.data(), 1, host, sizeof(host)) == 0 &&
              std::string(host) == croot + "/SaveDir/NewFile.TXT",
          "genuinely new file keeps requested casing");
    // Delete by another casing removes the real file.
    const std::vector<u16> w4 = widen("C:\\SAVEDIR\\Save.Dat");
    u32 win_err = 0;
    CHECK(trt_vfs_delete_file_utf16(w4.data(), &win_err) == 0 &&
              !file_exists(croot + "/SaveDir/save.dat"),
          "guest DeleteFile by case-variant removes the file");
    // Z: overlay write resolve also reuses the overlay's casing.
    mkdir((croot + "/_z_write").c_str(), 0755);
    mkdir((croot + "/_z_write/Data").c_str(), 0755);
    write_all(croot + "/_z_write/Data/FILE.DAT", "overlay");
    const std::vector<u16> w5 = widen("Z:\\data\\file.dat");
    CHECK(trt_vfs_resolve_utf16_rw(w5.data(), 1, host, sizeof(host)) == 0 &&
              std::string(host) == croot + "/_z_write/Data/FILE.DAT",
          "Z: overlay write resolve reuses existing case-variant");
  }

  printf("registry/FS hardening: %s (%d failures)\n",
         failures ? "FAILED" : "PASS", failures);
  return failures ? 1 : 0;
}

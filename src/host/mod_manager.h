// tiramisu/src/host/mod_manager.h
// Universal per-game Xbox Mod Manager.
// Supports stacked priority mod overlays across all engines (Unreal ~mods,
// BepInEx, MelonLoader, ASI/proxy DLL plugins, Bethesda Data, SMAPI/Mono,
// and arbitrary loose-file / ISO D: replacements), named mod profiles,
// conflict detection, ZIP package extraction, and .asi preload discovery.
//
// Pure C++17 + trt VFS + miniz: compiles on both UWP console host and Linux tests.
#ifndef TIRAMISU_MOD_MANAGER_H
#define TIRAMISU_MOD_MANAGER_H

#include <cstdint>
#include <string>
#include <vector>

namespace longan {

struct mod_entry {
  std::string name;
  std::string path;         // host directory holding this mod's files
  std::string loader_kind;  // bepinex | melonloader | unreal | asi | bethesda | smapi | everest | loose
  bool enabled = true;
  int priority = 0;         // 0 = lowest, N-1 = highest (higher wins)
  uint64_t size_bytes = 0;
  int file_count = 0;
  int conflict_count = 0;
  bool has_asi = false;
  bool has_proxy_dll = false;
  bool has_tombstones = false;
};

struct mod_conflict {
  std::string rel_path;     // normalized lowercase relative path
  std::string winner_mod;
  std::vector<std::string> shadowed_mods;
};

struct mod_game_state {
  std::string game_name;
  std::string mods_root;
  bool mods_enabled = true;
  std::string active_profile = "default";
  std::vector<std::string> profiles;  // always includes "default" and "vanilla"
  std::vector<mod_entry> mods;        // ordered lowest -> highest priority
  std::vector<mod_conflict> conflicts;

  int enabled_count() const {
    if (!mods_enabled || active_profile == "vanilla") return 0;
    int n = 0;
    for (const auto& m : mods) {
      if (m.enabled) ++n;
    }
    return n;
  }
};

// Sanitize a mod/profile name or relative component (rejects empty, "..", seps).
bool mod_mgr_sanitize_name(const std::string& raw, std::string* out);

// Returns the host mods root directory for a game:
// <local_state>/mods/<safe_game_name> (or <game_dir>/.tiramisu/mods if local_state empty).
std::string mod_mgr_game_root(const std::string& local_state,
                              const std::string& game_dir,
                              const std::string& game_name);

// Ensures <mods_root>/items/<safe_mod_name> exists and ensures mods.ini tracks it.
std::string mod_mgr_ensure_mod_dir(const std::string& local_state,
                                   const std::string& game_dir,
                                   const std::string& game_name,
                                   const std::string& mod_name);

// Inspect all installed mods, active profile state, loader classification,
// and inter-mod file conflicts.
bool mod_mgr_load_state(const std::string& local_state,
                        const std::string& game_dir,
                        const std::string& game_name,
                        mod_game_state* out);

// Persist mods.ini (profile selection, master enable, priority & enabled sets).
bool mod_mgr_save_state(const mod_game_state& state);

// Mutations persisted atomically to mods.ini:
bool mod_mgr_toggle_master(const std::string& local_state,
                           const std::string& game_dir,
                           const std::string& game_name,
                           bool enabled);
bool mod_mgr_toggle_mod(const std::string& local_state,
                        const std::string& game_dir,
                        const std::string& game_name,
                        const std::string& mod_name,
                        bool enabled);
bool mod_mgr_reorder_mods(const std::string& local_state,
                          const std::string& game_dir,
                          const std::string& game_name,
                          const std::vector<std::string>& ordered_names);
bool mod_mgr_move_mod(const std::string& local_state,
                      const std::string& game_dir,
                      const std::string& game_name,
                      const std::string& mod_name,
                      int delta);
bool mod_mgr_set_profile(const std::string& local_state,
                         const std::string& game_dir,
                         const std::string& game_name,
                         const std::string& profile_name);
bool mod_mgr_delete_mod(const std::string& local_state,
                        const std::string& game_dir,
                        const std::string& game_name,
                        const std::string& mod_name);

// Extract a .zip archive into <mods_root>/items/<mod_name>, rejecting traversal,
// stripping single outer wrapper folders when appropriate, and enabling the mod
// in the active non-vanilla profile.
bool mod_mgr_install_zip(const std::string& local_state,
                         const std::string& game_dir,
                         const std::string& game_name,
                         const std::string& mod_name,
                         const std::string& zip_path,
                         std::string* note_out);

// Copy an unpacked directory (e.g. from USB) into <mods_root>/items/<mod_name>,
// enabling the mod in the active non-vanilla profile.
bool mod_mgr_install_dir(const std::string& local_state,
                         const std::string& game_dir,
                         const std::string& game_name,
                         const std::string& mod_name,
                         const std::string& src_dir,
                         std::string* note_out);

// Arm VFS mod overlays for launch: clears prior overlays, applies active enabled
// mods in priority order (0..N-1) onto Z: (and D: when is_disc_image is true),
// maps root-loose Unreal .pak mods into <proj>/Content/Paks/~mods if applicable,
// and falls back to explicit legacy_mod_path if configured.
// Returns count of enabled overlays mounted (0 for vanilla / disabled).
int mod_mgr_arm_vfs(const std::string& local_state,
                    const std::string& game_dir,
                    const std::string& game_name,
                    bool is_disc_image,
                    bool settings_mods_enabled,
                    const std::string& legacy_mod_profile,
                    const std::string& legacy_mod_path,
                    std::string* summary_out = nullptr);

// Collect .asi plugin files (matching target PE architecture) from enabled mods
// so the host can preload them cleanly after main image registration.
std::vector<std::string> mod_mgr_collect_preload_dlls(const std::string& local_state,
                                                      const std::string& game_dir,
                                                      const std::string& game_name,
                                                      bool target_is_pe32);

// Collect Mono mod search dirs (highest priority first), optional Doorstop /
// BepInEx preloader C# DLL path, and resolve modded exe replacement via VFS.
void mod_mgr_collect_mono_config(const std::string& local_state,
                                 const std::string& game_dir,
                                 const std::string& game_name,
                                 const std::string& guest_exe,
                                 const std::string& host_exe,
                                 std::vector<std::string>* mod_dirs_out,
                                 std::string* preloader_out,
                                 std::string* resolved_exe_out);

// Resolve a guest EXE path (e.g. "Z:\\Game.exe") through armed VFS mod overlays,
// falling back to host_exe if no mod overrides it.
std::string mod_mgr_resolve_guest_path(const std::string& guest_path,
                                       const std::string& fallback_host_path);

// Serialize state to JSON for the LAN Web Dashboard API.
std::string mod_mgr_state_to_json(const mod_game_state& state);

}  // namespace longan

#endif

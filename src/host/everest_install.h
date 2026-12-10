// tiramisu/src/host/everest_install.h
// On-console Everest installer core for Celeste.
//
// Everest (https://github.com/EverestAPI/Everest, MIT) is the Celeste mod
// loader. This module detects the Everest layouts Tiramisu can actually
// boot and unpacks the official release zip into the game directory.
//
// Two Everest families exist upstream:
//   * stable-1.4436.0 and older: .NET Framework 4.5.2. The release zip
//     ships MiniInstaller.exe, which patches Celeste.exe in place
//     (backup: orig\Celeste.exe; loader: Celeste.Mod.mm.dll). It supports
//     Mono 5+, so it runs under the embedded Mono 6.8.
//   * stable-1.4465.0 and newer: .NET 7/8. MiniInstaller refuses Mono
//     ("MiniInstaller is unable to run under mono!") and rewrites Celeste
//     to .NET, producing Celeste.dll plus an apphost.
// Tiramisu pins the last Mono-compatible release, so the installer can
// run on the console. A newer payload left in the folder is overwritten
// by the pinned zip before the installer starts.
//
// The module is pure C++17 + miniz so it builds on both the UWP console
// host and the Linux test harness.
#ifndef TIRAMISU_EVEREST_INSTALL_H
#define TIRAMISU_EVEREST_INSTALL_H

#include <string>

namespace longan {

// Last Everest release whose MiniInstaller runs under Mono 5+ (net452).
// stable-1.4465.0 moved MiniInstaller to net7.0 and added the Mono guard.
constexpr const char* kEverestLegacyTag = "stable-1.4436.0";
constexpr const char* kEverestLegacyVersion = "1.4436.0";

// GitHub release API URL for the pinned Mono-compatible release.
std::string everest_legacy_release_api_url();

// True when <game_dir> carries an *applied* Everest install that this
// host can boot:
//   * legacy layout: orig\Celeste.exe (installer backup) plus
//     Celeste.Mod.mm.dll (the MonoMod loader), a Celeste.exe that differs
//     from the backup, and no Celeste.dll (the .NET Core rewrite);
//   * older layouts: a root Everest.dll or everest.yaml.
// A bare MiniInstaller.exe is only an extracted payload, never proof of
// an install (the old check reported "installed" before anything ran).
bool everest_is_installed(const std::string& game_dir);

// True when the Mono-compatible legacy installer (MiniInstaller.exe) is
// present in <game_dir>.
bool everest_has_installer(const std::string& game_dir);

// Path to the legacy installer, empty when absent.
std::string everest_installer_path(const std::string& game_dir);

// True when <game_dir> contains Celeste.exe (or celeste.exe). The Everest
// tab uses this to find a Celeste copy even when its shelf name is not
// literally "Celeste".
bool everest_has_celeste_exe(const std::string& game_dir);

// True when the folder holds any Everest installer payload (legacy
// MiniInstaller.exe or the .NET 7/8 MiniInstaller-win*.exe /
// MiniInstaller.dll). The dashboard uses this to say "ready to install"
// instead of "not installed".
bool everest_payload_present(const std::string& game_dir);

// Restore <game_dir>\Celeste.exe from the installer's untouched backup
// (orig\Celeste.exe) when the exe is missing. MonoMod deletes and replaces
// the exe, so a crash in that window leaves the game unlaunchable and the
// installer refuses to start. Never overwrites an existing Celeste.exe.
// Returns true when a restore was performed.
bool everest_restore_missing_exe(const std::string& game_dir);

// True when the folder carries the modern .NET Everest rewrite
// (Celeste.dll next to the apphost). That layout cannot boot here, so the
// tab refuses to install over it instead of running a legacy patch on a
// native apphost.
bool everest_modern_layout(const std::string& game_dir);

// Version string from everest.yaml (`version:` line) when present,
// otherwise empty. The pinned legacy layout carries no yaml; the
// dashboard then shows the pinned version from the install message.
std::string everest_version(const std::string& game_dir);

// Pick the installer asset (main.zip) out of a GitHub release JSON body.
// Returns empty when the release carries no main.zip asset.
std::string everest_pick_main_zip_url(const std::string& release_json);

// Extract an Everest release zip (main.zip: MiniInstaller + loader + libs)
// into game_dir. Single outer wrapper folders are unwrapped. macOS/Linux
// natives (.dylib, lib*.so*) are skipped, and an existing FNA/FNA3D/FAudio/
// SDL2/libtheorafile DLL is kept: the console's runtime stack must not be
// replaced by the desktop bundle. Everything else, including the installer
// payload and loader, is written (a stale payload is refreshed).
// Returns the number of files written, or -1 on a hard error. Traversal
// entries are rejected, never written.
int everest_extract_zip(const std::string& zip_path,
                        const std::string& game_dir,
                        std::string* note_out);

}  // namespace longan

#endif  // TIRAMISU_EVEREST_INSTALL_H

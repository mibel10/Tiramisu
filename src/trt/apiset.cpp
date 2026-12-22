// tiramisu/src/trt/apiset.cpp
// API-set contract -> real DLL mapping (Windows 10/11 MSIX & Wine apiset
// schema, covering the full contract families imported by PC games and
// POSIX-origin Wine DLLs).
//
// A game built after ~2015 imports contract names:
//     api-ms-win-core-synch-l1-2-0.dll!WaitOnAddress
//     api-ms-win-core-winrt-l1-1-0.dll!WindowsCreateString
//     api-ms-win-crt-heap-l1-1-0.dll!_callnewh
// On desktop the OS loader resolves those through its apiset schema. We have
// no schema on the console, so the mapping is explicit here.
//
// Rules for this table:
//   - kernel32-family contracts -> kernel32.dll (our BUILTIN surface first,
//     then the console's real kernel32 as fallback)
//   - winrt/com contracts        -> combase.dll (BUILTIN-first: classic
//     COM resolves to the same bridge_ole table as ole32.dll, WinRT
//     symbols the bridge lacks fall through to the console combase.
//     Routing core-com anywhere else re-splits COM into two impls.)
//   - crt contracts              -> ucrtbase.dll
//   - graphics contracts         -> the real d3d11/dxgi/gdi32 on the console
// Unknown contracts are NOT guessed: the resolver falls through to the
// console's own LoadLibrary, which fails visibly if the contract is unknown
// there too.
#include "apiset.h"

#include <string.h>

namespace {

struct apiset_rule {
  const char* family;   // contract family, e.g. "api-ms-win-core-synch"
  const char* target;   // real DLL that implements it
};

// Exact family match wins first, then longest dash-bounded prefix match.
const apiset_rule k_rules[] = {
    // ---- WinRT / COM ----
    {"api-ms-win-core-winrt-registry", "advapi32.dll"},
    {"api-ms-win-core-winrt-string", "combase.dll"},
    {"api-ms-win-core-winrt-error", "combase.dll"},
    {"api-ms-win-core-winrt-notification", "combase.dll"},
    {"api-ms-win-core-winrt-threadpool", "combase.dll"},
    {"api-ms-win-core-winrt-hstring", "combase.dll"},
    {"api-ms-win-core-winrt-object", "combase.dll"},
    {"api-ms-win-core-winrt-async", "combase.dll"},
    {"api-ms-win-core-winrt-activation", "combase.dll"},
    {"api-ms-win-core-winrt-threading", "combase.dll"},
    {"api-ms-win-core-winrt-robuffer", "combase.dll"},
    {"api-ms-win-core-winrt-registration", "combase.dll"},
    {"api-ms-win-core-winrt-roparameterizediid", "combase.dll"},
    {"api-ms-win-core-winrt", "combase.dll"},
    {"api-ms-win-ro-typeresolution", "combase.dll"},
    {"api-ms-win-core-com-midlproxystub", "combase.dll"},
    {"api-ms-win-core-com-private", "combase.dll"},
    {"api-ms-win-core-com", "combase.dll"},
    {"api-ms-win-core-marshal", "combase.dll"},
    {"api-ms-win-core-appmodel", "combase.dll"},
    {"api-ms-win-core-weakref", "combase.dll"},
    {"api-ms-win-com", "combase.dll"},

    // ---- AppModel / MSIX ----
    {"api-ms-win-appmodel-runtime", "kernel32.dll"},
    {"api-ms-win-appmodel-identity", "kernel32.dll"},
    {"api-ms-win-appmodel-state", "kernelbase.dll"},
    {"api-ms-win-appmodel-unlock", "kernelbase.dll"},
    {"api-ms-win-appmodel", "kernel32.dll"},

    // ---- kernel32 / kernelbase core families ----
    {"api-ms-win-core-synch", "kernel32.dll"},
    {"api-ms-win-core-interlocked", "kernel32.dll"},
    {"api-ms-win-core-processthreads", "kernel32.dll"},
    {"api-ms-win-core-processsecurity", "kernel32.dll"},
    {"api-ms-win-core-processtopology", "kernel32.dll"},
    {"api-ms-win-core-file-fromapp", "kernelbase.dll"},
    {"api-ms-win-core-file-ansi", "kernel32.dll"},
    {"api-ms-win-core-file", "kernel32.dll"},
    {"api-ms-win-core-heap-obsolete", "kernel32.dll"},
    {"api-ms-win-core-heap", "kernel32.dll"},
    {"api-ms-win-core-memory-oob", "kernel32.dll"},
    {"api-ms-win-core-memory", "kernel32.dll"},
    {"api-ms-win-core-stringansi", "user32.dll"},
    {"api-ms-win-core-stringloader", "user32.dll"},
    {"api-ms-win-core-string", "kernel32.dll"},
    {"api-ms-win-core-sysinfo", "kernel32.dll"},
    {"api-ms-win-core-systemtopology", "kernel32.dll"},
    {"api-ms-win-core-timezone", "kernel32.dll"},
    {"api-ms-win-core-datetime", "kernel32.dll"},
    {"api-ms-win-core-calendar", "kernel32.dll"},
    {"api-ms-win-core-commandline", "kernel32.dll"},
    {"api-ms-win-core-util", "kernel32.dll"},
    {"api-ms-win-core-localization", "kernel32.dll"},
    {"api-ms-win-core-normalization", "normaliz.dll"},
    {"api-ms-win-core-wow64", "kernel32.dll"},
    {"api-ms-win-core-firmware", "kernel32.dll"},
    {"api-ms-win-core-comm", "kernel32.dll"},
    {"api-ms-win-core-job", "kernel32.dll"},
    {"api-ms-win-core-psapi", "kernel32.dll"},
    {"api-ms-win-core-realtime", "kernel32.dll"},
    {"api-ms-win-core-debug", "kernel32.dll"},
    {"api-ms-win-core-multiprocess", "kernel32.dll"},
    {"api-ms-win-core-namedpipe", "kernel32.dll"},
    {"api-ms-win-core-sharedmemory", "kernel32.dll"},
    {"api-ms-win-core-console", "kernel32.dll"},
    {"api-ms-win-core-fibers", "kernel32.dll"},
    {"api-ms-win-core-machinelanguage", "kernel32.dll"},
    {"api-ms-win-core-virtualalloc", "kernel32.dll"},
    {"api-ms-win-core-virtualquery", "kernel32.dll"},
    {"api-ms-win-core-profile", "kernel32.dll"},
    {"api-ms-win-core-libraryloader", "kernel32.dll"},
    {"api-ms-win-core-xact", "kernel32.dll"},
    {"api-ms-win-core-errorcodehelper", "kernel32.dll"},
    {"api-ms-win-core-errorhandling", "kernel32.dll"},
    {"api-ms-win-core-handle", "kernel32.dll"},
    {"api-ms-win-core-io", "kernel32.dll"},
    {"api-ms-win-core-processenvironment", "kernel32.dll"},
    {"api-ms-win-core-registryuserspecific", "advapi32.dll"},
    {"api-ms-win-core-registry", "advapi32.dll"},
    {"api-ms-win-core-threadpool", "kernel32.dll"},
    {"api-ms-win-core-versionprivate", "version.dll"},
    {"api-ms-win-core-versionansi", "version.dll"},
    {"api-ms-win-core-version", "version.dll"},
    {"api-ms-win-core-path", "kernelbase.dll"},
    {"api-ms-win-core-kernel32-legacy", "kernel32.dll"},
    {"api-ms-win-core-kernel32-private", "kernel32.dll"},
    {"api-ms-win-core-ioring", "kernelbase.dll"},
    {"api-ms-win-core-windowserrorreporting", "kernel32.dll"},
    {"api-ms-win-core-apiquery", "kernelbase.dll"},
    {"api-ms-win-core-bem", "kernelbase.dll"},
    {"api-ms-win-core-featurestaging", "kernelbase.dll"},
    {"api-ms-win-core-quirks", "kernelbase.dll"},
    {"api-ms-win-core-state", "kernelbase.dll"},
    {"api-ms-win-core-delayload", "kernel32.dll"},
    {"api-ms-win-core-xstate", "kernel32.dll"},
    {"api-ms-win-core-psm-appnotify", "kernel32.dll"},
    {"api-ms-win-core-enclave", "kernel32.dll"},
    {"api-ms-win-core-appcompat", "kernel32.dll"},
    {"api-ms-win-core-namespace", "kernel32.dll"},
    {"api-ms-win-core-atoms", "kernel32.dll"},
    {"api-ms-win-core-sidebyside", "kernel32.dll"},
    {"api-ms-win-core-privateprofile", "kernel32.dll"},
    {"api-ms-win-core-largeinteger", "kernel32.dll"},
    {"api-ms-win-core-misc", "kernel32.dll"},
    {"api-ms-win-core-toolhelp", "kernel32.dll"},
    {"api-ms-win-core-ums", "kernel32.dll"},
    {"api-ms-win-core-perfcounters", "advapi32.dll"},
    {"api-ms-win-core-shutdown", "advapi32.dll"},
    {"api-ms-win-core-shlwapi-legacy", "shlwapi.dll"},
    {"api-ms-win-core-shlwapi-obsolete", "shlwapi.dll"},
    {"api-ms-win-core-url", "shlwapi.dll"},
    {"api-ms-win-core-nt", "ntdll.dll"},
    {"api-ms-win-core-rtlsupport", "ntdll.dll"},

    // ---- Security / Service / Eventing / RPC / Networking ----
    {"api-ms-win-security-basecrypt", "bcrypt.dll"},
    {"api-ms-win-security-base", "advapi32.dll"},
    {"api-ms-win-security-lsalookup", "advapi32.dll"},
    {"api-ms-win-security-sddl", "advapi32.dll"},
    {"api-ms-win-security-provider", "advapi32.dll"},
    {"api-ms-win-security-credentials", "advapi32.dll"},
    {"api-ms-win-security-cryptoapi", "advapi32.dll"},
    {"api-ms-win-security-audit", "advapi32.dll"},
    {"api-ms-win-security-lsapolicy", "advapi32.dll"},
    {"api-ms-win-security-cryptui", "cryptui.dll"},
    {"api-ms-win-security-sspi", "secur32.dll"},
    {"api-ms-win-security-systemfunctions", "advapi32.dll"},
    {"api-ms-win-security-activedirectoryclient", "advapi32.dll"},
    {"api-ms-win-security-appcontainer", "kernelbase.dll"},
    {"api-ms-win-security-capability", "kernelbase.dll"},
    {"api-ms-win-security-cpwl", "advapi32.dll"},
    {"api-ms-win-security-grouppolicy", "userenv.dll"},
    {"api-ms-win-security-isolationapi", "kernelbase.dll"},
    {"api-ms-win-security-logon", "advapi32.dll"},
    {"api-ms-win-security-trustee", "advapi32.dll"},
    {"api-ms-win-service-core", "sechost.dll"},
    {"api-ms-win-service-management", "sechost.dll"},
    {"api-ms-win-service-private", "sechost.dll"},
    {"api-ms-win-service-winsvc", "sechost.dll"},
    {"api-ms-win-service", "sechost.dll"},
    {"api-ms-win-eventing-provider", "ntdll.dll"},
    {"api-ms-win-eventing-classicprovider", "advapi32.dll"},
    {"api-ms-win-eventing-consumer", "advapi32.dll"},
    {"api-ms-win-eventing-controller", "advapi32.dll"},
    {"api-ms-win-eventing-legacy", "advapi32.dll"},
    {"api-ms-win-eventing-obsolete", "advapi32.dll"},
    {"api-ms-win-eventlog-legacy", "advapi32.dll"},
    {"api-ms-win-perf-legacy", "advapi32.dll"},
    {"api-ms-win-networking-iphlpapi", "iphlpapi.dll"},
    {"api-ms-win-net-isolation", "firewallapi.dll"},
    {"api-ms-win-rpc-async", "rpcrt4.dll"},
    {"api-ms-win-rpc", "rpcrt4.dll"},
    {"api-ms-win-http-time", "winhttp.dll"},
    {"api-ms-win-winhttp", "winhttp.dll"},

    // ---- Power / Shell / SHCore / Devices / Gaming ----
    {"api-ms-win-power", "powrprof.dll"},
    {"api-ms-win-shell", "shell32.dll"},
    {"api-ms-win-shlwapi", "shlwapi.dll"},
    {"api-ms-win-shcore-scaling", "shcore.dll"},
    {"api-ms-win-shcore-obsolete", "shcore.dll"},
    {"api-ms-win-shcore-path", "shcore.dll"},
    {"api-ms-win-shcore-registry", "shcore.dll"},
    {"api-ms-win-shcore-stream", "shcore.dll"},
    {"api-ms-win-shcore-sysinfo", "shcore.dll"},
    {"api-ms-win-shcore-taskpool", "shcore.dll"},
    {"api-ms-win-shcore-thread", "shcore.dll"},
    {"api-ms-win-shcore-unicode", "shcore.dll"},
    {"api-ms-win-shcore", "shcore.dll"},
    {"api-ms-win-devices-config", "cfgmgr32.dll"},
    {"api-ms-win-devices-query", "cfgmgr32.dll"},
    {"api-ms-win-devices-swdevice", "cfgmgr32.dll"},
    {"api-ms-win-gaming-tcui", "gamingtcui.dll"},
    {"api-ms-win-gaming-deviceinformation", "kernelbase.dll"},
    {"api-ms-win-gaming-expandedresources", "kernelbase.dll"},

    // ---- Downlevel contracts ----
    {"api-ms-win-downlevel-kernel32", "kernel32.dll"},
    {"api-ms-win-downlevel-profile", "kernel32.dll"},
    {"api-ms-win-downlevel-shcore", "shcore.dll"},
    {"api-ms-win-downlevel-shell32", "shell32.dll"},
    {"api-ms-win-downlevel-advapi32", "advapi32.dll"},
    {"api-ms-win-downlevel-ole32", "ole32.dll"},
    {"api-ms-win-downlevel-oleaut32", "oleaut32.dll"},
    {"api-ms-win-downlevel-user32", "user32.dll"},
    {"api-ms-win-downlevel-gdi32", "gdi32.dll"},
    {"api-ms-win-downlevel-version", "version.dll"},
    {"api-ms-win-downlevel-shlwapi", "shlwapi.dll"},
    {"api-ms-win-downlevel-normaliz", "normaliz.dll"},
    {"api-ms-win-downlevel-bcrypt", "bcrypt.dll"},
    {"api-ms-win-downlevel-crypt32", "crypt32.dll"},
    {"api-ms-win-downlevel-ntdll", "ntdll.dll"},
    {"api-ms-win-downlevel-rpcrt4", "rpcrt4.dll"},
    {"api-ms-win-downlevel-sechost", "sechost.dll"},
    {"api-ms-win-downlevel-ws2_32", "ws2_32.dll"},

    // ---- Graphics / Media / User / RTCore ----
    {"api-ms-win-rtcore-ntuser", "user32.dll"},
    {"api-ms-win-rtcore-gdi", "gdi32.dll"},
    {"api-ms-win-rtcore-ole32", "ole32.dll"},
    {"api-ms-win-ntuser", "user32.dll"},
    {"api-ms-win-dxgi", "dxgi.dll"},
    {"api-ms-win-d3d11", "d3d11.dll"},
    {"api-ms-win-d3d10", "d3d10.dll"},
    {"api-ms-win-d3d12", "d3d12.dll"},
    {"api-ms-win-gdi", "gdi32.dll"},
    {"api-ms-win-dinput", "dinput8.dll"},
    {"api-ms-win-xinput", "xinput1_4.dll"},
    {"api-ms-win-mm-joystick", "winmm.dll"},
    {"api-ms-win-mm-mci", "winmm.dll"},
    {"api-ms-win-mm-misc", "winmm.dll"},
    {"api-ms-win-mm-mme", "winmm.dll"},
    {"api-ms-win-mm-playsound", "winmm.dll"},
    {"api-ms-win-mm-time", "winmm.dll"},
    {"api-ms-win-mm", "winmm.dll"},
    {"api-ms-win-ole", "ole32.dll"},
    {"api-ms-win-user", "user32.dll"},

    // ---- ext-ms-win-* extension contracts (Wine / Windows 10/11 MSIX) ----
    {"ext-ms-win-ntuser", "user32.dll"},
    {"ext-ms-win-rtcore-ntuser", "user32.dll"},
    {"ext-ms-win-rtcore-minuser", "user32.dll"},
    {"ext-ms-win-rtcore-webview", "user32.dll"},
    {"ext-ms-win-rtcore-gdi", "gdi32.dll"},
    {"ext-ms-win-gdi", "gdi32.dll"},
    {"ext-ms-win-kernel32", "kernel32.dll"},
    {"ext-ms-win-kernelbase", "kernelbase.dll"},
    {"ext-ms-win-ntdll", "ntdll.dll"},
    {"ext-ms-win-core", "kernel32.dll"},
    {"ext-ms-win-com-combase", "combase.dll"},
    {"ext-ms-win-com-psmregister", "combase.dll"},
    {"ext-ms-win-com-ole32", "ole32.dll"},
    {"ext-ms-win-com", "ole32.dll"},
    {"ext-ms-win-ole32", "ole32.dll"},
    {"ext-ms-win-oleaut32", "oleaut32.dll"},
    {"ext-ms-win-oleacc", "oleacc.dll"},
    {"ext-ms-win-shell32", "shell32.dll"},
    {"ext-ms-win-shell", "shell32.dll"},
    {"ext-ms-win-shlwapi", "shlwapi.dll"},
    {"ext-ms-win-shcore", "shcore.dll"},
    {"ext-ms-win-advapi32", "advapi32.dll"},
    {"ext-ms-win-uxtheme", "uxtheme.dll"},
    {"ext-ms-win-dwmapi", "dwmapi.dll"},
    {"ext-ms-win-dx-d3dkmt", "gdi32.dll"},
    {"ext-ms-win-dx", "d3d11.dll"},
    {"ext-ms-win-session", "wtsapi32.dll"},
    {"ext-ms-win-security", "advapi32.dll"},
    {"ext-ms-win-imm", "imm32.dll"},
    {"ext-ms-win-wininet", "wininet.dll"},
    {"ext-ms-win-winhttp", "winhttp.dll"},
    {"ext-ms-win-networking", "ws2_32.dll"},
    {"ext-ms-win-ras", "rasapi32.dll"},
    {"ext-ms-win-rpc", "rpcrt4.dll"},
    {"ext-ms-win-setupapi", "setupapi.dll"},
    {"ext-ms-win-wer", "wer.dll"},
    {"ext-ms-win-wevtapi", "wevtapi.dll"},
    {"ext-ms-win-usp10", "usp10.dll"},
    {"ext-ms-win-winmm", "winmm.dll"},
    {"ext-ms-win-mpr", "mpr.dll"},
    {"ext-ms-win-userenv", "userenv.dll"},
    {"ext-ms-win-propsys", "propsys.dll"},
    {"ext-ms-win-secur32", "secur32.dll"},
    {"ext-ms-win-crypt32", "crypt32.dll"},
    {"ext-ms-win-bcrypt", "bcrypt.dll"},
    {"ext-ms-win-version", "version.dll"},
    {"ext-ms-win-comctl32", "comctl32.dll"},
    {"ext-ms-win-comdlg32", "comdlg32.dll"},
    {"ext-ms-win-dwrite", "dwrite.dll"},
    {"ext-ms-win-d2d1", "d2d1.dll"},
    {"ext-ms-win-uiautomation", "uiautomationcore.dll"},
    {"ext-ms-win-gaming-xinput", "xinput1_4.dll"},

    // ---- CRT ----
    {"api-ms-win-crt", "ucrtbase.dll"},
    {"api-ms-win-core-crt", "ucrtbase.dll"},
};

size_t lower_ascii(char c) {
  return (c >= 'A' && c <= 'Z') ? (size_t)(c - 'A' + 'a') : (size_t)(unsigned char)c;
}

bool ieq(const char* a, const char* b) {
  while (*a && *b) {
    if (lower_ascii(*a) != lower_ascii(*b)) return false;
    ++a; ++b;
  }
  return *a == *b;
}

// portable case-insensitive prefix test (no strncasecmp: this file builds
// for the console host too, where that name does not exist)
bool starts_with_ci(const char* s, const char* prefix) {
  while (*prefix) {
    if (!*s) return false;
    if (lower_ascii(*s) != lower_ascii(*prefix)) return false;
    ++s; ++prefix;
  }
  return true;
}

// "api-ms-win-core-synch-l1-2-0.dll" -> "api-ms-win-core-synch"
void family_of(const char* name, char* out, size_t cap) {
  size_t n = 0;
  while (name[n] && name[n] != '.' && n + 1 < cap) { out[n] = name[n]; ++n; }
  out[n] = 0;
  // cut the version tail: first "-l<digit>" (case-insensitive for "-L1-2-0")
  for (size_t i = 1; i + 2 < n; ++i) {
    if (out[i] == '-' && (out[i + 1] == 'l' || out[i + 1] == 'L') &&
        out[i + 2] >= '0' && out[i + 2] <= '9') {
      out[i] = 0;
      return;
    }
  }
}

} // namespace

extern "C" {

int trt_apiset_is_contract(const char* name) {
  if (!name) return 0;
  auto lc = [](char c) -> char {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
  };
  const char c0 = lc(name[0]), c1 = lc(name[1]), c2 = lc(name[2]);
  const char c3 = lc(name[3]), c4 = lc(name[4]), c5 = lc(name[5]);
  return ((c0 == 'a' && c1 == 'p' && c2 == 'i') ||
          (c0 == 'e' && c1 == 'x' && c2 == 't')) &&
         c3 == '-' && c4 == 'm' && c5 == 's';
}

const char* trt_apiset_target(const char* contract_name) {
  if (!trt_apiset_is_contract(contract_name)) return nullptr;
  char fam[128];
  family_of(contract_name, fam, sizeof(fam));

  // 1) exact family match wins
  for (size_t i = 0; i < sizeof(k_rules) / sizeof(k_rules[0]); ++i)
    if (ieq(k_rules[i].family, fam)) return k_rules[i].target;

  // 2) longest dash-bounded prefix match (covers families we did not enumerate
  //    without letting e.g. "...-com" match "...-comm")
  const char* best = nullptr;
  size_t best_len = 0;
  for (size_t i = 0; i < sizeof(k_rules) / sizeof(k_rules[0]); ++i) {
    const size_t len = strlen(k_rules[i].family);
    if (len > best_len && starts_with_ci(fam, k_rules[i].family) &&
        (fam[len] == '\0' || fam[len] == '-')) {
      best = k_rules[i].target;
      best_len = len;
    }
  }
  return best;
}


int TRT_APISET_ABI trt_ApiSetQueryApiSetPresenceEx(const void* name_in,
                                    unsigned char* present,
                                    unsigned char* sealed) {
  if (!name_in || !present) return (int)0xC000000Du;  // STATUS_INVALID_PARAMETER
  // UNICODE_STRING (Win64): u16 Length, u16 MaximumLength, pad, u16* Buffer.
  const unsigned char* us = (const unsigned char*)name_in;
  unsigned short len_bytes;
  const unsigned short* buf;
  memcpy(&len_bytes, us, 2);
  memcpy(&buf, us + 8, sizeof(buf));
  if (!buf || len_bytes == 0) {
    *present = 0;
    if (sealed) *sealed = 0;
    return 0;
  }
  char narrow[192];
  size_t n = len_bytes / 2;
  if (n >= sizeof(narrow)) n = sizeof(narrow) - 1;
  for (size_t i = 0; i < n; ++i) narrow[i] = (char)(buf[i] & 0x7F);
  narrow[n] = 0;
  const int found = trt_apiset_target(narrow) != nullptr;
  *present = found ? 1 : 0;
  if (sealed) *sealed = found ? 1 : 0;
  return 0;  // STATUS_SUCCESS; absence is reported via *present, not status
}

int TRT_APISET_ABI trt_ApiSetQueryApiSetPresence(const void* name,
                                                 unsigned char* present) {
  return trt_ApiSetQueryApiSetPresenceEx(name, present, nullptr);
}

} // extern "C"

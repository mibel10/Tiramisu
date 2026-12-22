// tests/test_wine_lane4_user32_imm32.cpp
// Lane 4: Wine user32.dll / imm32.dll MSIX completion exports.
// Host-side calls into the bridge entry points plus a check that every new
// export is actually registered on its module (trt_module_query).
#include "../src/trt/trt.h"
#include "../src/trt/pe.h"

#include <stdio.h>
#include <string.h>
#include <stdint.h>

extern "C" {
int trt_bridge_register_user32(void);
int trt_bridge_register_imm32(void);

u32 TRT_STDCALL trt_GetLastError(void);
int TRT_STDCALL trt_SetKeyboardState(const u8* state);
int TRT_STDCALL trt_GetKeyboardState(u8* state);
u32 TRT_STDCALL trt_GetRegisteredRawInputDevices(void* out, u32* count, u32 cb);

i32 TRT_STDCALL trt_GetDisplayConfigBufferSizes(u32 flags, u32* np, u32* nm);
i32 TRT_STDCALL trt_QueryDisplayConfig(u32 flags, u32* np, void* paths, u32* nm, void* modes, void* topo);
i32 TRT_STDCALL trt_DisplayConfigGetDeviceInfo(void* req);

int TRT_STDCALL trt_OpenClipboard(void* hwnd);
int TRT_STDCALL trt_CloseClipboard(void);
int TRT_STDCALL trt_EmptyClipboard(void);
void* TRT_STDCALL trt_SetClipboardData(u32 fmt, void* h);
int TRT_STDCALL trt_CountClipboardFormats(void);
void* TRT_STDCALL trt_GetClipboardOwner(void);
void* TRT_STDCALL trt_GetOpenClipboardWindow(void);
int TRT_STDCALL trt_GetPriorityClipboardFormat(const u32* list, int n);

int TRT_STDCALL trt_GetKeyNameTextW(i32 lp, u16* out, int cch);
int TRT_STDCALL trt_SetCaretBlinkTime(u32 ms);
u32 TRT_STDCALL trt_GetCaretBlinkTime(void);
int TRT_STDCALL trt_SetDoubleClickTime(u32 ms);
u32 TRT_STDCALL trt_GetDoubleClickTime(void);
int TRT_STDCALL trt_SetLayeredWindowAttributes(void* hwnd, u32 key, u8 alpha, u32 flags);
u16 TRT_STDCALL trt_RegisterClassExW(const void*);
void* TRT_STDCALL trt_CreateWindowExW(u32, const u16*, const u16*, u32,
                                      i32, i32, i32, i32, void*, void*, void*,
                                      const void*);
int TRT_STDCALL trt_DestroyWindow(void*);
int TRT_STDCALL trt_GetLayeredWindowAttributes(void* hwnd, u32* key, u8* alpha, u32* flags);

int TRT_STDCALL trt_IsValidDpiAwarenessContext(void* v);
u32 TRT_STDCALL trt_GetDpiFromDpiAwarenessContext(void* v);
i32 TRT_STDCALL trt_SetThreadDpiHostingBehavior(i32 v);
i32 TRT_STDCALL trt_GetThreadDpiHostingBehavior(void);
int TRT_STDCALL trt_GetDpiForMonitorInternal(void* mon, u32 type, u32* x, u32* y);

u32 TRT_STDCALL trt_GetCaretBlinkTime(void);
int TRT_STDCALL trt_GetAutoRotationState(u32* st);
int TRT_STDCALL trt_SetDisplayAutoRotationPreferences(u32 o);
int TRT_STDCALL trt_GetDisplayAutoRotationPreferences(u32* o);

void* TRT_STDCALL trt_CreateMenu(void);
int TRT_STDCALL trt_AppendMenuW(void* m, u32 flags, u64 id, const u16* text);
int TRT_STDCALL trt_IsMenu(void* m);
int TRT_STDCALL trt_GetMenuStringA(void* m, u32 id, char* out, int cch, u32 flags);
int TRT_STDCALL trt_SetMenuDefaultItem(void* m, u32 item, u32 byPos);
u32 TRT_STDCALL trt_GetMenuDefaultItem(void* m, u32 byPos, u32 flags);
int TRT_STDCALL trt_SetMenuContextHelpId(void* m, u32 id);
u32 TRT_STDCALL trt_GetMenuContextHelpId(void* m);
int TRT_STDCALL trt_CheckMenuRadioItem(void* m, u32 first, u32 last, u32 check, u32 flags);

void* TRT_GUEST_ABI imm_ImmCreateContext();
int TRT_GUEST_ABI imm_ImmDestroyContext(void* himc);
void* TRT_GUEST_ABI imm_ImmLockIMC(void* himc);
int TRT_GUEST_ABI imm_ImmUnlockIMC(void* himc);
u32 TRT_GUEST_ABI imm_ImmGetIMCLockCount(void* himc);
void* TRT_GUEST_ABI imm_ImmLockClientImc(void* himc);
void TRT_GUEST_ABI imm_ImmUnlockClientImc(void* client);
u32 TRT_GUEST_ABI imm_GetKeyboardLayoutCP(u32 langid);
int TRT_GUEST_ABI imm_ImmWINNLSEnableIME(void* hwnd, int enable);
int TRT_GUEST_ABI imm_ImmWINNLSGetEnableStatus(void* hwnd);
}

static int g_fail = 0, g_checks = 0;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { ++g_fail; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static const char* k_u32_new[] = {
  "SetKeyboardState", "GetRegisteredRawInputDevices", "SetDisplayConfig",
  "GetClipboardOwner", "GetOpenClipboardWindow", "GetClipboardViewer",
  "GetPriorityClipboardFormat", "GetUpdatedClipboardFormats", "SetDoubleClickTime",
  "GetLayeredWindowAttributes", "GetDpiFromDpiAwarenessContext",
  "GetDpiAwarenessContextForProcess", "GetSystemDpiForProcess",
  "GetThreadDpiHostingBehavior", "SetThreadDpiHostingBehavior",
  "GetWindowDpiHostingBehavior", "GetProcessDpiAwarenessInternal",
  "SetProcessDpiAwarenessInternal", "GetDpiForMonitorInternal",
  "IsChildWindowDpiMessageEnabled", "LogicalToPhysicalPoint", "PhysicalToLogicalPoint",
  "GetPhysicalCursorPos", "SetPhysicalCursorPos", "WindowFromPhysicalPoint",
  "IsWinEventHookInstalled", "GetAutoRotationState", "GetDisplayAutoRotationPreferences",
  "SetDisplayAutoRotationPreferences", "GetScrollRange", "EnableScrollBar",
  "ShowScrollBar", "GetScrollBarInfo", "IsMenu", "InsertMenuA", "CheckMenuRadioItem",
  "GetMenuStringA", "GetMenuInfo", "GetMenuDefaultItem", "SetMenuDefaultItem",
  "GetMenuContextHelpId", "SetMenuContextHelpId", "GetMenuCheckMarkDimensions",
  "GetMenuBarInfo", "HiliteMenuItem", "EndMenu", "MenuItemFromPoint", "SetMenuItemBitmaps",
  "ChangeMenuA", "ChangeMenuW", "LoadAcceleratorsA", "LoadAcceleratorsW",
  "TranslateAccelerator", "SetCoalescableTimer", "SetSystemTimer", "KillSystemTimer",
  "SetWindowsHookA", "SetWindowsHookW", "UnhookWindowsHook",
};
static const char* k_imm_new[] = {
  "__wine_ime_wnd_proc", "GetKeyboardLayoutCP", "ImmWINNLSEnableIME",
  "ImmWINNLSGetEnableStatus", "ImmWINNLSGetIMEHotkey", "ImmSendIMEMessageExA",
  "ImmSendIMEMessageExW", "ImmLockClientImc", "ImmUnlockClientImc", "ImmLockImeDpi",
  "ImmUnlockImeDpi", "ImmGetImeInfoEx", "ImmRegisterClient",
  "ImmSetActiveContextConsoleIME", "ImmSystemHandler", "ImmSendMessageToActiveDefImeWndW",
  "ImmIMPGetIMEA", "ImmIMPGetIMEW", "ImmIMPQueryIMEA", "ImmIMPQueryIMEW", "ImmIMPSetIMEA",
  "ImmIMPSetIMEW", "CtfImmIsTextFrameServiceDisabled", "CtfImmIsCiceroStartedInThread",
  "CtfImmIsGuidMapEnable", "CtfImmGetGuidAtom", "CtfImmGetTMAEFlags", "CtfImmTIMActivate",
  "CtfImmCoUninitialize", "CtfImmNotify", "CtfImmSetAppCompatFlags",
};

int main() {
  trt_bridge_register_user32();
  trt_bridge_register_imm32();

  for (const char* s : k_u32_new) {
    ++g_checks;
    if (!trt_module_query("user32.dll", s)) { ++g_fail; printf("FAIL user32!%s not registered\n", s); }
  }
  for (const char* s : k_imm_new) {
    ++g_checks;
    if (!trt_module_query("imm32.dll", s)) { ++g_fail; printf("FAIL imm32!%s not registered\n", s); }
  }

  // Keyboard state override
  u8 ks[256];
  CHECK(trt_SetKeyboardState(nullptr) == 0);
  CHECK(trt_GetLastError() == 87);
  memset(ks, 0, sizeof ks);
  ks[0x41] = 0x80; ks[0x14] = 0x01;
  CHECK(trt_SetKeyboardState(ks) == 1);
  u8 out[256];
  memset(out, 0x55, sizeof out);
  CHECK(trt_GetKeyboardState(out) == 1);
  CHECK(out[0x41] == 0x80 && out[0x14] == 0x01 && out[0x42] == 0);

  // Registered raw input devices: empty query
  u32 n = 99;
  CHECK(trt_GetRegisteredRawInputDevices(nullptr, &n, 16) == 0);
  CHECK(trt_GetRegisteredRawInputDevices(nullptr, nullptr, 16) == (u32)-1);
  CHECK(trt_GetRegisteredRawInputDevices(nullptr, &n, 12) == (u32)-1);

  // DisplayConfig
  u32 np = 0, nm = 0;
  CHECK(trt_GetDisplayConfigBufferSizes(2, &np, &nm) == 0 && np == 1 && nm == 2);
  CHECK(trt_GetDisplayConfigBufferSizes(0, &np, &nm) == 87);
  CHECK(trt_GetDisplayConfigBufferSizes(2, nullptr, &nm) == 87);
  u8 paths[72], modes[128];
  u32 topo = 0;
  np = 1; nm = 1;
  CHECK(trt_QueryDisplayConfig(2, &np, paths, &nm, modes, &topo) == 122);
  np = 1; nm = 2;
  CHECK(trt_QueryDisplayConfig(2, &np, paths, &nm, modes, &topo) == 0 && topo == 1);
  CHECK(((u32*)modes)[4] == 1920 && ((u32*)modes)[5] == 1080);
  struct { i32 type; u32 size; u32 luid_lo; i32 luid_hi; u32 id; u16 name[64]; } pkt{};
  pkt.type = 1; pkt.size = 20 + 64;
  CHECK(trt_DisplayConfigGetDeviceInfo(&pkt) == 0);
  CHECK(pkt.name[0] == '\\' && pkt.name[1] == '\\' && pkt.name[2] == '.' && pkt.name[3] == '\\');
  CHECK(trt_DisplayConfigGetDeviceInfo(nullptr) == 87);

  // Clipboard
  void* owner = (void*)(uintptr_t)0x1234;
  CHECK(trt_OpenClipboard(owner) == 1);
  CHECK(trt_GetOpenClipboardWindow() == owner);
  trt_EmptyClipboard();
  CHECK(trt_GetClipboardOwner() == owner);
  trt_SetClipboardData(13, (void*)(uintptr_t)0x77);
  trt_SetClipboardData(1, (void*)(uintptr_t)0x78);
  CHECK(trt_CountClipboardFormats() == 2);
  const u32 pri[] = {1, 13};
  CHECK(trt_GetPriorityClipboardFormat(pri, 2) == 1);
  const u32 pri2[] = {8};
  CHECK(trt_GetPriorityClipboardFormat(pri2, 1) == -1);
  CHECK(trt_CloseClipboard() == 1);
  CHECK(trt_GetOpenClipboardWindow() == nullptr);

  // Key names
  u16 kn[16];
  CHECK(trt_GetKeyNameTextW(0x2B << 16, kn, 16) == 1 && kn[0] == '\\' && kn[1] == 0);
  CHECK(trt_GetKeyNameTextW(0x1E << 16, kn, 16) == 1 && kn[0] == 'A');
  CHECK(trt_GetKeyNameTextW(0x39 << 16, kn, 16) == 5);

  // Caret / double-click timing
  CHECK(trt_SetCaretBlinkTime(250) == 1 && trt_GetCaretBlinkTime() == 250);
  CHECK(trt_SetDoubleClickTime(300) == 1 && trt_GetDoubleClickTime() == 300);
  CHECK(trt_SetDoubleClickTime(0) == 1 && trt_GetDoubleClickTime() == 500);

  // Layered windows (R17: attributes attach to a real window record;
  // an invented handle fails instead of fake-succeeding)
  struct lane4_wcx {
    u32 cbSize; u32 style; void* proc; i32 cls_x; i32 win_x;
    void* inst; void* icon; void* cursor; void* brush;
    const u16* menu; const u16* name; void* icon_sm;
  };
  lane4_wcx wc{};
  wc.cbSize = sizeof(wc);
  wc.name = (const u16*)u"Lane4Layered";
  trt_RegisterClassExW(&wc);
  void* lw = trt_CreateWindowExW(0, (const u16*)u"Lane4Layered", nullptr,
                                 0x00CF0000u, 0, 0, 100, 100, nullptr,
                                 nullptr, nullptr, nullptr);
  CHECK(lw != nullptr);
  CHECK(trt_SetLayeredWindowAttributes((void*)(uintptr_t)0xABCD, 0, 0, 0) == 0);
  u32 key = 0, flags = 0; u8 alpha = 0;
  CHECK(trt_GetLayeredWindowAttributes(lw, &key, &alpha, &flags) == 0);
  CHECK(trt_SetLayeredWindowAttributes(lw, 0x112233, 128, 2) == 1);
  CHECK(trt_GetLayeredWindowAttributes(lw, &key, &alpha, &flags) == 1);
  CHECK(key == 0x112233 && alpha == 128 && flags == 2);
  CHECK(trt_SetLayeredWindowAttributes(nullptr, 0, 0, 0) == 0);
  trt_DestroyWindow(lw);

  // DPI awareness
  CHECK(trt_IsValidDpiAwarenessContext((void*)(intptr_t)-4) == 1);
  CHECK(trt_IsValidDpiAwarenessContext((void*)(intptr_t)7) == 0);
  CHECK(trt_GetDpiFromDpiAwarenessContext((void*)(intptr_t)-3) == 96);
  CHECK(trt_GetDpiFromDpiAwarenessContext((void*)(intptr_t)7) == 0);
  CHECK(trt_SetThreadDpiHostingBehavior(1) == 0 && trt_GetThreadDpiHostingBehavior() == 1);
  CHECK(trt_SetThreadDpiHostingBehavior(5) == -1);
  u32 dx = 0, dy = 0;
  CHECK(trt_GetDpiForMonitorInternal(nullptr, 0, &dx, &dy) == 1 && dx == 96 && dy == 96);

  // Auto-rotation
  u32 st = 0;
  CHECK(trt_GetAutoRotationState(&st) == 1 && st == 0x30);
  CHECK(trt_GetAutoRotationState(nullptr) == 0);
  CHECK(trt_SetDisplayAutoRotationPreferences(2) == 1);
  CHECK(trt_GetDisplayAutoRotationPreferences(&st) == 1 && st == 2);
  CHECK(trt_SetDisplayAutoRotationPreferences(0x10) == 0);

  // Menus
  void* menu = trt_CreateMenu();
  CHECK(menu != nullptr);
  CHECK(trt_IsMenu(menu) == 1);
  CHECK(trt_IsMenu((void*)(uintptr_t)0x1) == 0);
  static const u16 item[] = {'O','p','e','n',0};
  CHECK(trt_AppendMenuW(menu, 0, 100, item) != 0);
  char ms[16];
  CHECK(trt_GetMenuStringA(menu, 100, ms, sizeof ms, 0) == 4 && strcmp(ms, "Open") == 0);
  CHECK(trt_SetMenuDefaultItem(menu, 100, 0) == 1);
  CHECK(trt_GetMenuDefaultItem(menu, 0, 0) == 100);
  CHECK(trt_GetMenuDefaultItem(menu, 1, 0) == 0);
  CHECK(trt_SetMenuContextHelpId(menu, 42) == 1 && trt_GetMenuContextHelpId(menu) == 42);
  CHECK(trt_CheckMenuRadioItem(menu, 100, 100, 100, 0) == 1);

  // imm32
  CHECK(imm_GetKeyboardLayoutCP(0x0411) == 932);
  CHECK(imm_GetKeyboardLayoutCP(0x0412) == 949);
  CHECK(imm_GetKeyboardLayoutCP(0x0804) == 936);
  CHECK(imm_GetKeyboardLayoutCP(0x0404) == 950);
  CHECK(imm_GetKeyboardLayoutCP(0x0409) == 1252);
  void* hw = (void*)(uintptr_t)0x5555;
  CHECK(imm_ImmWINNLSGetEnableStatus(hw) == 0);
  CHECK(imm_ImmWINNLSEnableIME(hw, 1) == 0);
  CHECK(imm_ImmWINNLSGetEnableStatus(hw) == 1);
  CHECK(imm_ImmWINNLSEnableIME(hw, 0) == 1);
  CHECK(imm_ImmWINNLSGetEnableStatus(hw) == 0);
  void* himc = imm_ImmCreateContext();
  CHECK(himc != nullptr);
  void* client = imm_ImmLockClientImc(himc);
  CHECK(client != nullptr && client == imm_ImmLockIMC(himc));
  CHECK(imm_ImmGetIMCLockCount(himc) == 2);
  imm_ImmUnlockClientImc(client);
  CHECK(imm_ImmGetIMCLockCount(himc) == 1);
  imm_ImmUnlockIMC(himc);
  CHECK(imm_ImmGetIMCLockCount(himc) == 0);
  imm_ImmDestroyContext(himc);

  printf("test_wine_lane4_user32_imm32: %d checks, %d failures (user32 new=%zu imm32 new=%zu)\n",
         g_checks, g_fail, sizeof k_u32_new / sizeof k_u32_new[0], sizeof k_imm_new / sizeof k_imm_new[0]);
  return g_fail ? 1 : 0;
}

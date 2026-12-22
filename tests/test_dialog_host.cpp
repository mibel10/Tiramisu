// tests/test_dialog_host.cpp
// Dialog host slice: DLGTEMPLATE/DLGTEMPLATEEX parse, record controls
// with real state, WM_INITDIALOG, modal loop over the real queue,
// truthful IsDialogMessage. Never a faked IDOK: modal results are
// exactly what EndDialog / default IDOK-IDCANCEL handling produced.
#include "../src/trt/trt.h"
#include "../src/trt/pe.h"

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <vector>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_gdi(void);
void* TRT_STDCALL trt_CreateDialogIndirectParamW(void*, const void*, void*,
                                                 void*, i64);
void* TRT_STDCALL trt_CreateDialogParamW(void*, const u16*, void*, void*, i64);
void* TRT_STDCALL trt_DialogBoxIndirectParamW(void*, const void*, void*,
                                              void*, i64);
void* TRT_STDCALL trt_DialogBoxParamW(void*, const u16*, void*, void*, i64);
int TRT_STDCALL trt_EndDialog(void*, i64);
void* TRT_STDCALL trt_GetDlgItem(void*, int);
int TRT_STDCALL trt_GetDlgCtrlID(void*);
int TRT_STDCALL trt_SetDlgItemTextW(void*, int, const u16*);
u32 TRT_STDCALL trt_GetDlgItemTextW(void*, int, u16*, int);
int TRT_STDCALL trt_SetDlgItemInt(void*, int, u32, int);
u32 TRT_STDCALL trt_GetDlgItemInt(void*, int, int*, int);
i64 TRT_STDCALL trt_SendDlgItemMessageW(void*, int, u32, u64, i64);
int TRT_STDCALL trt_CheckDlgButton(void*, int, u32);
u32 TRT_STDCALL trt_IsDlgButtonChecked(void*, int);
int TRT_STDCALL trt_IsDialogMessageW(void*, void*);
void* TRT_STDCALL trt_GetNextDlgTabItem(void*, void*, int);
void* TRT_STDCALL trt_GetNextDlgGroupItem(void*, void*, int);
int TRT_STDCALL trt_DestroyWindow(void*);
int TRT_STDCALL trt_IsWindow(void*);
void* TRT_STDCALL trt_GetFocus(void);
void* TRT_STDCALL trt_SetFocus(void*);
int TRT_STDCALL trt_PostMessageW(void*, u32, u64, i64);
int TRT_STDCALL trt_PeekMessageW(void*, void*, u32, u32, u32);
u32 TRT_STDCALL trt_GetLastError(void);
void TRT_STDCALL trt_SetLastError(u32);
}

static int checks = 0, failures = 0;
#define CHECK(cond, msg)                                              \
  do {                                                                \
    ++checks;                                                         \
    if (cond) printf("  PASS %s\n", msg);                             \
    else { printf("  FAIL %s\n", msg); ++failures; }                  \
  } while (0)

struct guest_msg {
  u64 hwnd; u32 message; u32 _pad; u64 wParam; i64 lParam; u32 time;
  i32 pt[2];
};

// ---- DLGTEMPLATE writer (classic + EX) ----
struct tmpl_writer {
  std::vector<u8> b;
  void w16(u16 v) { b.push_back(v & 0xFF); b.push_back(v >> 8); }
  void w32(u32 v) { w16(v & 0xFFFF); w16(v >> 16); }
  void wstr(const char* s) {
    if (!s) { w16(0); return; }
    for (; *s; ++s) w16((u8)*s);
    w16(0);
  }
  void wordinal(u16 v) { w16(0xFFFF); w16(v); }
  void align() { while (b.size() & 3) b.push_back(0); }
};
constexpr u32 WS_POPUP = 0x80000000u, WS_VISIBLE = 0x10000000u;
constexpr u32 WS_CHILD = 0x40000000u, WS_TABSTOP = 0x00010000u;
constexpr u32 WS_GROUP = 0x00020000u, DS_SETFONT = 0x40u;
constexpr u32 BS_DEFPUSHBUTTON = 1, BS_AUTOCHECKBOX = 3;

struct item_spec {
  u32 style; i16 x, y, cx, cy; i32 id; u16 cls_atom;
  const char* cls_name; const char* title;
};
std::vector<u8> make_template(const char* caption,
                              const std::vector<item_spec>& items,
                              bool extended = false, u32 extra_style = 0) {
  tmpl_writer w;
  const u32 style = WS_POPUP | WS_VISIBLE | DS_SETFONT | extra_style;
  if (extended) {
    w.w16(1); w.w16(0xFFFF); w.w32(0); w.w32(0); w.w32(style);
    w.w16((u16)items.size());
    w.w16(10); w.w16(10); w.w16(200); w.w16(100);
    w.w16(0); w.w16(0); w.wstr(caption);
    w.w16(8); w.w16(400); w.b.push_back(0); w.b.push_back(0);
    w.wstr("MS Shell Dlg");
    for (const item_spec& it : items) {
      w.align();
      w.w32(0); w.w32(0); w.w32(it.style);
      w.w16(it.x); w.w16(it.y); w.w16(it.cx); w.w16(it.cy);
      w.w32((u32)it.id);
      if (it.cls_name) w.wstr(it.cls_name); else w.wordinal(it.cls_atom);
      w.wstr(it.title);
      w.w16(0);
    }
  } else {
    w.w32(style); w.w32(0); w.w16((u16)items.size());
    w.w16(10); w.w16(10); w.w16(200); w.w16(100);
    w.w16(0); w.w16(0); w.wstr(caption);
    w.w16(8); w.wstr("MS Shell Dlg");
    for (const item_spec& it : items) {
      w.align();
      w.w32(it.style); w.w32(0);
      w.w16(it.x); w.w16(it.y); w.w16(it.cx); w.w16(it.cy);
      w.w16((u16)it.id);
      if (it.cls_name) w.wstr(it.cls_name); else w.wordinal(it.cls_atom);
      w.wstr(it.title);
      w.w16(0);
    }
  }
  return w.b;
}
std::vector<item_spec> cfg_items() {
  return {
      {WS_CHILD | WS_VISIBLE | WS_GROUP, 10, 10, 40, 10, -1, 0x0082,
       nullptr, "&Name:"},
      {WS_CHILD | WS_VISIBLE | WS_TABSTOP, 55, 10, 80, 12, 100, 0x0081,
       nullptr, "abc"},
      {WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, 10, 30, 80, 12,
       101, 0x0080, nullptr, "&Enable"},
      {WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 60, 60, 50, 14,
       1, 0x0080, nullptr, "&OK"},
      {WS_CHILD | WS_VISIBLE | WS_TABSTOP, 120, 60, 50, 14, 2, 0x0080,
       nullptr, "Cancel"},
  };
}

static int g_init_count = 0;
static i64 g_init_param = 0;
static u64 g_init_focus = 0;
static int g_commands[16];
static int g_command_count = 0;
static i64 g_end_with = -999;  // EndDialog result in WM_INITDIALOG when set
i64 TRT_STDCALL dlg_proc(u64 hwnd, u32 msg, u64 wp, i64 lp) {
  if (msg == 0x0110) {  // WM_INITDIALOG
    ++g_init_count;
    g_init_focus = wp;
    g_init_param = lp;
    if (g_end_with != -999) {
      trt_EndDialog((void*)(uintptr_t)hwnd, g_end_with);
      return 1;
    }
    return 1;
  }
  if (msg == 0x0111) {  // WM_COMMAND: record, return FALSE (default runs)
    if (g_command_count < 16) g_commands[g_command_count] = (int)(wp & 0xFFFF);
    ++g_command_count;
    return 0;
  }
  return 0;
}
i64 TRT_STDCALL null_proc(u64, u32, u64, i64) { return 0; }

static void drain_queue() {
  guest_msg m{};
  while (trt_PeekMessageW(&m, nullptr, 0, 0, 1)) {
  }
}
static guest_msg key_msg(void* hwnd, u32 vk, bool sys = false) {
  guest_msg m{};
  m.hwnd = (u64)(uintptr_t)hwnd;
  m.message = sys ? 0x0104 : 0x0100;
  m.wParam = vk;
  return m;
}

int main() {
  setvbuf(stdout, NULL, _IONBF, 0);
  printf("tiramisu dialog host slice test\n");
  trt_bridge_boot(nullptr);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_gdi();

  // ---- modeless CreateDialogIndirectParamW over a real template ----
  const std::vector<u8> tmpl = make_template("Config", cfg_items());
  g_init_count = 0; g_command_count = 0; g_end_with = -999;
  void* dlg = trt_CreateDialogIndirectParamW(
      nullptr, tmpl.data(), nullptr, (void*)&dlg_proc, 777);
  CHECK(dlg != nullptr && trt_IsWindow(dlg), "CreateDialogIndirect creates");
  CHECK(g_init_count == 1 && g_init_param == 777,
        "WM_INITDIALOG delivered with init param");
  void* edit = trt_GetDlgItem(dlg, 100);
  void* check = trt_GetDlgItem(dlg, 101);
  void* ok = trt_GetDlgItem(dlg, 1);
  CHECK(edit && check && ok, "GetDlgItem finds template controls");
  CHECK(trt_GetDlgCtrlID(edit) == 100, "GetDlgCtrlID reads template id");
  CHECK(g_init_focus == (u64)(uintptr_t)edit,
        "WM_INITDIALOG focus is first tabstop");
  CHECK(trt_GetDlgItem(dlg, 999) == nullptr &&
            trt_GetLastError() == 1421,
        "GetDlgItem missing id -> NULL + ERROR_CONTROL_ID_NOT_FOUND");
  u16 buf[64] = {};
  CHECK(trt_GetDlgItemTextW(dlg, 100, buf, 64) == 3 && buf[0] == 'a',
        "GetDlgItemText reads template edit text");
  const u16 hello[] = {'h', 'i', 0};
  CHECK(trt_SetDlgItemTextW(dlg, 100, hello) == 1 &&
            trt_GetDlgItemTextW(dlg, 100, buf, 64) == 2 && buf[1] == 'i',
        "Set/GetDlgItemText round-trip");
  CHECK(trt_SetDlgItemTextW(dlg, 999, hello) == 0,
        "SetDlgItemText missing id fails");
  CHECK(trt_SetDlgItemInt(dlg, 100, 4242, 1) == 1, "SetDlgItemInt");
  int translated = 0;
  CHECK(trt_GetDlgItemInt(dlg, 100, &translated, 1) == 4242 && translated,
        "GetDlgItemInt parses control text");
  CHECK(trt_SendDlgItemMessageW(dlg, 101, 0x00F0 /*BM_GETCHECK*/, 0, 0) == 0,
        "BM_GETCHECK unchecked");
  CHECK(trt_CheckDlgButton(dlg, 101, 1) == 1 &&
            trt_IsDlgButtonChecked(dlg, 101) == 1 &&
            trt_SendDlgItemMessageW(dlg, 101, 0x00F0, 0, 0) == 1,
        "CheckDlgButton state is the control state");
  trt_CheckDlgButton(dlg, 101, 0);

  // ---- IsDialogMessage truthfulness ----
  trt_SetFocus(edit);
  guest_msg tab = key_msg(edit, 0x09);
  CHECK(trt_IsDialogMessageW(dlg, &tab) == 1 &&
            trt_GetFocus() == check,
        "IsDialogMessage Tab moves focus to next tabstop");
  guest_msg space = key_msg(check, 0x20);
  g_command_count = 0;
  CHECK(trt_IsDialogMessageW(dlg, &space) == 1 &&
            trt_IsDlgButtonChecked(dlg, 101) == 1 &&
            g_command_count == 1 && g_commands[0] == 101,
        "IsDialogMessage Space toggles autocheck + WM_COMMAND");
  guest_msg alt_n = key_msg(dlg, 'N', true);
  CHECK(trt_IsDialogMessageW(dlg, &alt_n) == 1 &&
            trt_GetFocus() == edit,
        "IsDialogMessage Alt+N mnemonic focuses edit after label");
  guest_msg enter = key_msg(edit, 0x0D);
  g_command_count = 0;
  CHECK(trt_IsDialogMessageW(dlg, &enter) == 1 &&
            g_command_count == 1 && g_commands[0] == 1,
        "IsDialogMessage Enter activates default button");
  guest_msg esc = key_msg(edit, 0x1B);
  g_command_count = 0;
  CHECK(trt_IsDialogMessageW(dlg, &esc) == 1 &&
            g_command_count == 1 && g_commands[0] == 2,
        "IsDialogMessage Escape sends IDCANCEL command");
  guest_msg chr = key_msg(edit, 'x');
  chr.message = 0x0102;  // WM_CHAR
  CHECK(trt_IsDialogMessageW(dlg, &chr) == 0,
        "IsDialogMessage WM_CHAR not consumed");
  guest_msg mouse = key_msg(dlg, 0);
  mouse.message = 0x0201;  // WM_LBUTTONDOWN
  CHECK(trt_IsDialogMessageW(dlg, &mouse) == 0,
        "IsDialogMessage mouse not consumed (no control hit-test)");
  CHECK(trt_GetNextDlgTabItem(dlg, edit, 0) == check &&
            trt_GetNextDlgTabItem(dlg, ok, 1) == check,
        "GetNextDlgTabItem walks tab order");
  CHECK(trt_GetNextDlgGroupItem(dlg, edit, 0) != nullptr,
        "GetNextDlgGroupItem returns a group control");
  CHECK(trt_EndDialog(edit, 1) == 0, "EndDialog on non-dialog fails");
  trt_DestroyWindow(dlg);
  CHECK(!trt_IsWindow(dlg), "modeless dialog destroys with controls");

  // ---- modal: EndDialog in WM_INITDIALOG returns its exact result ----
  g_end_with = 42;
  void* r = trt_DialogBoxIndirectParamW(nullptr, tmpl.data(), nullptr,
                                        (void*)&dlg_proc, 0);
  CHECK((i64)(intptr_t)r == 42, "DialogBox returns EndDialog(42), not IDOK");

  // ---- modal: queued Escape / Enter drive the real loop ----
  g_end_with = -999;
  drain_queue();
  trt_PostMessageW(nullptr, 0x0100, 0x1B, 0);
  r = trt_DialogBoxIndirectParamW(nullptr, tmpl.data(), nullptr,
                                  (void*)&null_proc, 0);
  CHECK((i64)(intptr_t)r == 2, "modal Escape -> IDCANCEL via default proc");
  drain_queue();
  trt_PostMessageW(nullptr, 0x0100, 0x0D, 0);
  r = trt_DialogBoxIndirectParamW(nullptr, tmpl.data(), nullptr,
                                  (void*)&null_proc, 0);
  CHECK((i64)(intptr_t)r == 1, "modal Enter -> IDOK via default button");

  // ---- DLGTEMPLATEEX + DS_SHELLFONT ----
  const std::vector<u8> tmpl_ex = make_template(
      "Ex", {{WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 10, 10,
              50, 14, 1, 0x0080, nullptr, "OK"}},
      true, 0x48u - DS_SETFONT);
  g_end_with = 7;
  r = trt_DialogBoxIndirectParamW(nullptr, tmpl_ex.data(), nullptr,
                                  (void*)&dlg_proc, 0);
  CHECK((i64)(intptr_t)r == 7, "DLGTEMPLATEEX parses, EndDialog(7)");

  // ---- honest failures ----
  g_end_with = -999;
  std::vector<u8> bad = tmpl;
  bad[8] = 0xFF; bad[9] = 0xFF;  // cdit = 65535
  CHECK(trt_DialogBoxIndirectParamW(nullptr, bad.data(), nullptr,
                                    (void*)&dlg_proc, 0) ==
                (void*)(intptr_t)-1,
        "malformed template -> DialogBox -1");
  CHECK(trt_CreateDialogIndirectParamW(nullptr, bad.data(), nullptr,
                                       (void*)&dlg_proc, 0) == nullptr,
        "malformed template -> CreateDialog NULL");
  CHECK(trt_DialogBoxIndirectParamW(nullptr, nullptr, nullptr,
                                    (void*)&dlg_proc, 0) ==
            (void*)(intptr_t)-1,
        "null template -> -1");
  CHECK(trt_DialogBoxParamW(nullptr, (const u16*)(uintptr_t)999, nullptr,
                            (void*)&dlg_proc, 0) == (void*)(intptr_t)-1,
        "missing RT_DIALOG resource -> -1");
  CHECK(trt_CreateDialogParamW(nullptr, (const u16*)(uintptr_t)999, nullptr,
                               (void*)&dlg_proc, 0) == nullptr,
        "missing RT_DIALOG resource -> CreateDialog NULL");
  const std::vector<u8> unknown = make_template(
      "U", {{WS_CHILD | WS_VISIBLE, 10, 10, 50, 14, 100, 0,
             "NoSuchCtlXYZ", "x"}});
  CHECK(trt_CreateDialogIndirectParamW(nullptr, unknown.data(), nullptr,
                                       (void*)&dlg_proc, 0) == nullptr,
        "unregistered control class -> NULL, named in log");

  printf("  %d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}

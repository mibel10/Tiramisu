// tiramisu/src/trt/bridge_user32.h
// user32 for the guest (bridge_user32.cpp).
#ifndef TIRAMISU_BRIDGE_USER32_H
#define TIRAMISU_BRIDGE_USER32_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Register user32.dll as BUILTIN.
int trt_bridge_register_user32(void);

// comctl32 dispatch hook (bridge_comctl.cpp): user32 dispatch() routes
// every window message through trt_comctl_dispatch when linked; it runs
// the SetWindowSubclass chain and the common-control state procs.
// trt_comctl_control_proc is the GWL_WNDPROC value control windows are
// created with. Declared weak at the user32 call site.
int trt_comctl_dispatch(u64 hwnd, const u16* class_name, u32 msg, u64 wp,
                        i64 lp, i64 base_proc, i64* out);
int trt_comctl_is_control_class(const u16* cls);

// Window records remain private to bridge_user32. Return a copy of mutable
// data to adapters, with the lookup and access under the same lock.
i64 trt_user32_window_proc(u64 hwnd, const i64* replacement);
int trt_user32_window_title(u64 hwnd, u16* text, int capacity);

// R17: read-only snapshot of the real window records for the gap TU
// (hierarchy/enumeration/hit-testing). Style/exstyle live in the gap
// TU's GWL slot table, not here. Desktop handle 0x10000 is NOT a
// record; callers handle it explicitly.
typedef struct trt_window_info {
  u64 handle;
  u64 parent;      // parent for WS_CHILD, owner for top-level popups
  u32 thread_id;   // creating guest thread
  i32 x, y, cx, cy;
  u16 class_name[64];
  u16 title[64];
} trt_window_info;
int trt_user32_window_exists(u64 hwnd);
int trt_user32_window_info(u64 hwnd, trt_window_info* out);
// Fills up to cap records in creation (z) order; returns total count.
int trt_user32_window_snapshot(trt_window_info* out, int cap);
int trt_user32_window_set_parent(u64 hwnd, u64 parent);
int trt_user32_window_raise(u64 hwnd);  // move to top of z order
// Pump records the last delivered message time for GetMessageTime.
void trt_user32_note_message_time(i32 t);

// Per-window geometry observed by the bridge. Captures only the first change
// from a nonempty client area to an empty one during this window's lifetime.
typedef struct trt_window_size_trace {
  i32 initial_width, initial_height;
  i32 prior_width, prior_height, empty_width, empty_height;
  u32 empty_flags, empty_transitions;
} trt_window_size_trace;
bool trt_user32_window_size_trace(u64 hwnd, trt_window_size_trace* out);

// ---- DC records (shared with bridge_gdi) ----
// GetDC hands out record handles; ReleaseDC frees them. bridge_gdi keys
// its per-DC state on these SAME records so SelectObject(hdc) from a
// user32 GetDC works and a fake DC fails visibly.
void* trt_user32_dc_alloc(void);
int   trt_user32_dc_release(void* hdc);
int   trt_user32_dc_is_valid(void* hdc);
void* trt_user32_dc_selected(void* hdc);
void  trt_user32_dc_set_selected(void* hdc, void* hobj);

// Per-DC GDI text state. It lives in the DC record (not in a side table) so a
// released and reused DC starts from the real GDI defaults instead of the
// previous window's mode: OPAQUE background, black text on white,
// TA_LEFT|TA_TOP. bridge_gdi is the only reader/writer.
typedef struct trt_dc_text_state {
  int bk_mode;           // 1 = TRANSPARENT, 2 = OPAQUE
  unsigned text_color;   // COLORREF 0x00BBGGRR
  unsigned bk_color;     // COLORREF
  unsigned text_align;   // TA_* flags
} trt_dc_text_state;
int trt_user32_dc_get_text_state(void* hdc, trt_dc_text_state* out);
int trt_user32_dc_set_text_state(void* hdc, const trt_dc_text_state* in);

// ---- Hooks (bridge_user32_gap.cpp registry) ----
// WH_GETMESSAGE/WH_KEYBOARD/WH_MOUSE fire at queue retrieval;
// WH_CALLWNDPROC fires before a sent message reaches its window proc.
// on_retrieve takes the guest MSG* (48-byte layout; a WH_GETMESSAGE
// hook may modify it) and returns 1 when a keyboard/mouse hook
// suppressed the message (caller drops it only when it was removed).
// on_send takes the destination window's creating thread as hook scope.
int trt_user32_hooks_on_retrieve(void* msg, int removed);
void trt_user32_hooks_on_send(u64 hwnd, u32 msg, u64 wp, i64 lp,
                              u32 window_tid);

// ---- Dialog host (bridge_user32_gap.cpp) ----
// Real DLGTEMPLATE host: record controls, WM_INITDIALOG, modal loop,
// truthful IsDialogMessage. Internal helpers for bridge_user32.cpp,
// the x86 bridge and DlgItemInt.
void* trt_dialog_get_item(void* dlg, int id);
int trt_dialog_is_dialog(void* hwnd);
int trt_dialog_end(void* dlg, i64 result);
void* trt_dialog_box_param_a(void* inst, const char* tmpl, void* parent,
                             void* proc, i64 init);
i64 trt_dialog_send_item(void* dlg, int id, u32 msg, u64 wp, i64 lp,
                         int wide);
i64 trt_dialog_control_message(void* hwnd, u32 msg, u64 wp, i64 lp,
                               int* handled);
void trt_dialog_after_message(void* hwnd, u32 msg, u64 wp, i64 proc_rc);
int trt_dialog_item_text(void* dlg, int id, u16* buf, int cap);
int trt_dialog_set_item_text(void* dlg, int id, const u16* text);

// ---- Icon object table (shared with bridge_shell ExtractIconEx*) ----
void* trt_user32_icon_alloc(int w, int h);
int   trt_user32_icon_free(void* hicon);
int   trt_user32_icon_size(void* hicon, int* w_out, int* h_out);

#ifdef __cplusplus
}
#endif

#endif

// tiramisu/src/trt/bridge_comctl.cpp
// COMCTL32 bridge. See bridge_comctl.h.
//
// Fail-visible rule: InitCommonControlsEx returns TRUE only when every
// requested ICC_* class is backed by a real state proc (slice 4a below);
// unimplemented/unknown bits return FALSE and are named in the log.
// OrTMM's import is ordinal-only (#380), which resolves to the same
// function through the "#380" registration.
#include "bridge_comctl.h"
#include "bridge_user32.h"
#include "thunk.h"

#include <stdlib.h>
#include "trt.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include <mutex>

#include "images.h"  // trt_call_guest (subclass base dispatch)

// unique name, file scope, OUTSIDE extern "C" (the log collision rule)
namespace comctllog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) comctllog::line(s_)

namespace {

// ICC_* class bits (wincc.h): the classes a game can ask for
constexpr u32 ICC_LISTVIEW_CLASSES = 0x00000001;
constexpr u32 ICC_TREEVIEW_CLASSES = 0x00000002;
constexpr u32 ICC_BAR_CLASSES = 0x00000004;
constexpr u32 ICC_TAB_CLASSES = 0x00000008;
constexpr u32 ICC_UPDOWN_CLASS = 0x00000010;
constexpr u32 ICC_PROGRESS_CLASS = 0x00000020;
constexpr u32 ICC_HOTCLASS = 0x00000040;
constexpr u32 ICC_DATE_CLASSES = 0x00000100;
constexpr u32 ICC_USEREX_CLASSES = 0x00000200;
constexpr u32 ICC_COOL_CLASSES = 0x00000400;
constexpr u32 ICC_INTERNET_CLASSES = 0x00000800;
constexpr u32 ICC_PAGESCROLLER_CLASS = 0x00001000;
constexpr u32 ICC_NATIVEFNTCTL_CLASS = 0x00002000;
constexpr u32 ICC_STANDARD_CLASSES = 0x00004000;
constexpr u32 ICC_LINK_CLASS = 0x00008000;

// INITCOMMONCONTROLSEX layout (x64): dwSize u32, dwGlobalICC u32
struct iccx {
  u32 dwSize;
  u32 dwICC;
};

void log_flags(u32 dwICC) {
  char line[320];
  line[0] = 0;
  struct bit { u32 v; const char* n; };
  const bit bits[] = {
      {ICC_LISTVIEW_CLASSES, "Listview"},   {ICC_TREEVIEW_CLASSES, "Treeview"},
      {ICC_BAR_CLASSES, "Bar"},             {ICC_TAB_CLASSES, "Tab"},
      {ICC_UPDOWN_CLASS, "UpDown"},         {ICC_PROGRESS_CLASS, "Progress"},
      {ICC_HOTCLASS, "Hot"},                {ICC_DATE_CLASSES, "Date"},
      {ICC_USEREX_CLASSES, "UserEx"},       {ICC_COOL_CLASSES, "Cool"},
      {ICC_INTERNET_CLASSES, "Internet"},   {ICC_PAGESCROLLER_CLASS, "PageScroller"},
      {ICC_NATIVEFNTCTL_CLASS, "NativeFont"}, {ICC_STANDARD_CLASSES, "Standard"},
      {ICC_LINK_CLASS, "Link"},
  };
  u32 known = 0;
  bool first = true;
  for (const bit& b : bits) {
    if (dwICC & b.v) {
      known |= b.v;
      char one[48];
      snprintf(one, sizeof(one), "%s%s", first ? "" : "+", b.n);
      strncat(line, one, sizeof(line) - strlen(line) - 1);
      first = false;
    }
  }
  if (dwICC & ~known) {
    char one[48];
    snprintf(one, sizeof(one), "%sunknown(0x%x)", first ? "" : "+",
             dwICC & ~known);
    strncat(line, one, sizeof(line) - strlen(line) - 1);
    first = false;
  }
  char out[384];
  snprintf(out, sizeof(out), "comctl32: InitCommonControlsEx dwICC=0x%x (%s)",
           dwICC, line[0] ? line : "none");
  log_line(out);
}

} // namespace

// One lock for the subclass table and the control-state table below.
// Never held while calling guest code (subclass/base procs) or user32.
static std::mutex g_comctl_mu;

extern "C" {

// ICC bits whose classes are fully backed by real state procs below
// (slice 4a). STANDARD = user32 builtin classes (button/edit/... exist).
// LISTVIEW/TREEVIEW/USEREX/COOL/INTERNET/PAGESCROLLER/NATIVEFNT classes
// do not exist yet (slice 4b): requesting them returns FALSE and names
// them, instead of the old accept-everything TRUE that left CreateWindow
// to fail later on a NULL HWND the caller might not check.
constexpr u32 k_icc_supported =
    ICC_BAR_CLASSES | ICC_TAB_CLASSES | ICC_UPDOWN_CLASS |
    ICC_PROGRESS_CLASS | ICC_HOTCLASS | ICC_DATE_CLASSES |
    ICC_STANDARD_CLASSES | ICC_LINK_CLASS;

void TRT_GUEST_ABI trt_InitCommonControls(void) {
  log_line("comctl32: InitCommonControls (supported classes registered: "
           "bar/tab/updown/progress/hotkey/date/standard/link; "
           "listview/treeview/userex/cool/internet/pagescroller/nativefont "
           "absent)");
}

int TRT_GUEST_ABI trt_InitCommonControlsEx(const iccx* classes) {
  if (!classes || classes->dwSize < 8) {
    log_line("comctl32: InitCommonControlsEx(NULL/bad dwSize) -> FALSE");
    return 0;
  }
  log_flags(classes->dwICC);
  const u32 missing = classes->dwICC & ~k_icc_supported;
  if (missing) {
    char line[256];
    snprintf(line, sizeof(line),
             "comctl32: InitCommonControlsEx dwICC=0x%x -> FALSE "
             "(unimplemented ICC bits 0x%x; supported classes still "
             "registered)", classes->dwICC, missing);
    log_line(line);
    return 0;
  }
  return 1;  // TRUE: every requested class exists with a state proc
}

// ---- Subclass family (SetWindowSubclass/RemoveWindowSubclass/DefSubclassProc)
// Real Win32 keeps a per-window subclass chain and a "current proc" cursor
// during dispatch. bridge_user32 dispatch() routes through
// trt_comctl_dispatch (end of file): chain procs run newest-first with
// their id/refdata, DefSubclassProc advances the cursor, and the tail of
// the chain reaches the base wndproc / control state proc / DefWindowProcW.
// bridge_user32.cpp owns the base window procedure
i64 TRT_GUEST_ABI trt_DefWindowProcW(void* hwnd, u32 msg, u64 wparam,
                                     u64 lparam);

struct sub_class {
  void* hwnd;
  void* proc;
  u64 id;
  u64 refdata;
  u64 seq;  // install order; dispatch runs newest first
  int used;
};
static sub_class g_subclasses[128];
static int g_subclass_count = 0;
static u64 g_subclass_seq = 0;

int TRT_GUEST_ABI trt_SetWindowSubclass(void* hwnd, void* proc, u64 id,
                                        u64 refdata) {
  if (!hwnd || !proc) return 0;
  {
    std::lock_guard<std::mutex> lk(g_comctl_mu);
    int free_slot = -1;
    for (int i = 0; i < g_subclass_count; ++i) {
      if (g_subclasses[i].used && g_subclasses[i].hwnd == hwnd &&
          g_subclasses[i].proc == proc && g_subclasses[i].id == id) {
        g_subclasses[i].refdata = refdata;  // update in place, keep order
        return 1;
      }
      if (!g_subclasses[i].used && free_slot < 0) free_slot = i;
    }
    const int cap = (int)(sizeof(g_subclasses) / sizeof(g_subclasses[0]));
    int idx = free_slot >= 0 ? free_slot
                             : (g_subclass_count < cap ? g_subclass_count++ : -1);
    if (idx < 0) {
      log_line("comctl32: SetWindowSubclass table full -> FALSE");
      return 0;
    }
    sub_class& sc = g_subclasses[idx];
    sc.hwnd = hwnd;
    sc.proc = proc;
    sc.id = id;
    sc.refdata = refdata;
    sc.seq = ++g_subclass_seq;
    sc.used = 1;
  }
  char line[128];
  snprintf(line, sizeof(line),
           "comctl32: SetWindowSubclass hwnd=%p proc=%p id=%llu -> chain "
           "dispatched newest-first, DefSubclassProc advances",
           hwnd, proc, (unsigned long long)id);
  log_line(line);
  return 1;
}

int TRT_GUEST_ABI trt_RemoveWindowSubclass(void* hwnd, void* proc, u64 id) {
  std::lock_guard<std::mutex> lk(g_comctl_mu);
  for (int i = 0; i < g_subclass_count; ++i) {
    if (g_subclasses[i].used && g_subclasses[i].hwnd == hwnd &&
        g_subclasses[i].proc == proc && g_subclasses[i].id == id) {
      g_subclasses[i].used = 0;
      return 1;
    }
  }
  return 0;
}

i64 TRT_GUEST_ABI trt_DefSubclassProc(void* hwnd, u32 msg, u64 wparam,
                                      u64 lparam);  // defined below

static int task_dialog_pick_button(u32 common_btns) {
  if (common_btns & 0x01u) return 1;  // IDOK
  if (common_btns & 0x02u) return 6;  // IDYES
  if (common_btns & 0x10u) return 4;  // IDRETRY
  if (common_btns & 0x08u) return 2;  // IDCANCEL
  if (common_btns & 0x20u) return 2;  // IDCANCEL / Close
  return 1;
}

i32 TRT_GUEST_ABI trt_TaskDialog(void* hwnd, void* hinst, const u16* title,
                                 const u16* main_inst, const u16* content,
                                 u32 common_buttons, const u16* icon,
                                 int* pn_button) {
  (void)hwnd; (void)hinst; (void)title; (void)main_inst; (void)content; (void)icon;
  log_line("comctl32: TaskDialog (auto-dismissed cleanly with default button)");
  if (pn_button) *pn_button = task_dialog_pick_button(common_buttons);
  return 0;  // S_OK
}

i32 TRT_GUEST_ABI trt_TaskDialogIndirect(const void* task_config, int* pn_button,
                                         int* pn_radio, int* pf_verified) {
  if (!task_config) return (i32)0x80070057u;  // E_INVALIDARG
  const u32 cb = *(const u32*)task_config;
  u32 common_buttons = 1u;
  if (cb == 96u) {
    common_buttons = *(const u32*)((const u8*)task_config + 16);
  } else if (cb >= 152u) {
    common_buttons = *(const u32*)((const u8*)task_config + 28);
  }
  log_line("comctl32: TaskDialogIndirect (auto-dismissed cleanly with default button)");
  if (pn_button) *pn_button = task_dialog_pick_button(common_buttons);
  if (pn_radio) *pn_radio = 0;
  if (pf_verified) *pf_verified = 0;
  return 0;  // S_OK
}


// ---- ImageList family (Wine dlls/comctl32/imagelist.c, bookkeeping) --------
// A real in-memory image list: cx/cy/flags/count/capacity plus one HICON
// per image (allocated via trt_user32_icon_alloc, the same handle pool the
// shell icon extraction uses). There is no GDI surface on the console, so
// Draw/DrawEx are honest no-ops returning TRUE; everything else —
// Create/Destroy/Add/Remove/ReplaceIcon/GetIconSize/SetIconSize/
// GetImageCount/GetImageInfo/GetIcon/SetImageCount/BkColor/drag state —
// is real bookkeeping a game can observe.
constexpr u32 k_imagelist_magic = 0x53414D58;  // "X MAS" (Wine IMAGELIST_MAGIC)
struct trt_imagelist {
  u32 magic;
  int cx;
  int cy;
  u32 flags;
  int count;
  int capacity;
  void** icons;
  u32 bkcolor;
  int overlay[4];
};

static bool il_valid(const trt_imagelist* l) {
  return l && l->magic == k_imagelist_magic;
}

static int il_grow(trt_imagelist* l, int need) {
  if (need <= l->capacity) return 1;
  int nc = l->capacity ? l->capacity : 4;
  while (nc < need) nc *= 2;
  void** ni = (void**)realloc(l->icons, (size_t)nc * sizeof(void*));
  if (!ni) return 0;
  for (int i = l->capacity; i < nc; ++i) ni[i] = nullptr;
  l->icons = ni;
  l->capacity = nc;
  return 1;
}

void* TRT_GUEST_ABI trt_ImageList_Create(int cx, int cy, u32 flags,
                                         int initial, int grow) {
  if (cx <= 0 || cy <= 0) return nullptr;
  auto* l = (trt_imagelist*)malloc(sizeof(trt_imagelist));
  if (!l) return nullptr;
  l->magic = k_imagelist_magic;
  l->cx = cx;
  l->cy = cy;
  l->flags = flags;
  l->count = 0;
  l->capacity = 0;
  l->icons = nullptr;
  l->bkcolor = 0xFFFFFFFFu;  // CLR_NONE
  for (int i = 0; i < 4; ++i) l->overlay[i] = -1;
  if (initial > 0 && !il_grow(l, initial)) { free(l); return nullptr; }
  (void)grow;
  char line[128];
  snprintf(line, sizeof(line), "comctl32: ImageList_Create(%dx%d flags=0x%x) -> %p",
           cx, cy, flags, (void*)l);
  log_line(line);
  return l;
}

int TRT_GUEST_ABI trt_ImageList_Destroy(void* himl) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0;
  l->magic = 0;
  free(l->icons);
  free(l);
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_Add(void* himl, void* hbm_image, void* hbm_mask) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return -1;
  (void)hbm_image; (void)hbm_mask;
  if (!il_grow(l, l->count + 1)) return -1;
  // The image content lives in a guest HBITMAP we cannot rasterise on the
  // console; the list keeps a real icon handle at the list cell size so
  // GetIcon/Draw have something truthful to hand back.
  void* ico = trt_user32_icon_alloc(l->cx, l->cy);
  l->icons[l->count] = ico;
  return l->count++;
}

// run 95: TETR.IO os-fallback. AddMasked is Add with a colour-key mask;
// the list stores icon handles (see Add), so it shares Add's real path and
// its -1-on-invalid-list contract.
int TRT_GUEST_ABI trt_ImageList_AddMasked(void* himl, void* hbm_image,
                                          u32 cr_mask) {
  (void)cr_mask;
  return trt_ImageList_Add(himl, hbm_image, nullptr);
}

int TRT_GUEST_ABI trt_ImageList_GetImageCount(void* himl) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0;
  return l->count;
}

static int TRT_GUEST_ABI trt_ImageList_GetIconSize2(void* himl, int* cx, int* cy) {
  auto* l = (trt_imagelist*)himl;
  if (cx) *cx = il_valid(l) ? l->cx : 32;
  if (cy) *cy = il_valid(l) ? l->cy : 32;
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_SetIconSize(void* himl, int cx, int cy) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || cx <= 0 || cy <= 0) return 0;
  l->cx = cx;
  l->cy = cy;
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_Remove(void* himl, int i) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0;
  if (i == -1) {
    l->count = 0;
    return 1;
  }
  if (i < 0 || i >= l->count) return 0;
  for (int j = i; j + 1 < l->count; ++j) l->icons[j] = l->icons[j + 1];
  --l->count;
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_RemoveAll(void* himl) {
  return trt_ImageList_Remove(himl, -1);
}

int TRT_GUEST_ABI trt_ImageList_ReplaceIcon(void* himl, int i, void* hicon) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < -1 || i >= l->count) return -1;
  if (i == -1) {
    if (!il_grow(l, l->count + 1)) return -1;
    l->icons[l->count] = hicon;
    return l->count++;
  }
  l->icons[i] = hicon;
  return i;
}

int TRT_GUEST_ABI trt_ImageList_SetImageCount(void* himl, u32 count) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0;
  if ((int)count > l->count) {
    if (!il_grow(l, (int)count)) return 0;
    while (l->count < (int)count) l->icons[l->count++] = nullptr;
  } else {
    l->count = (int)count;
  }
  return 1;
}

// IMAGEINFO (x64): hbmImage ptr@0, hbmMask ptr@8, Unused1 u32@16,
// Unused2 u32@20, rcImage RECT (4xi32)@24. Total 40 bytes.
int TRT_GUEST_ABI trt_ImageList_GetImageInfo(void* himl, int i, void* info) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < 0 || i >= l->count || !info) return 0;
  u8* p = (u8*)info;
  memset(p, 0, 40);
  void* img = l->icons[i];
  memcpy(p + 0, &img, 8);
  const i32 zero = 0;
  memcpy(p + 16, &zero, 4);
  memcpy(p + 20, &zero, 4);
  i32 rect[4] = {0, 0, l->cx, l->cy};
  memcpy(p + 24, rect, 16);
  return 1;
}

void* TRT_GUEST_ABI trt_ImageList_GetIcon(void* himl, int i, u32 flags) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < 0 || i >= l->count) return nullptr;
  (void)flags;
  if (l->icons[i]) return l->icons[i];
  l->icons[i] = trt_user32_icon_alloc(l->cx, l->cy);
  return l->icons[i];
}

u32 TRT_GUEST_ABI trt_ImageList_GetBkColor(void* himl) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0xFFFFFFFFu;
  return l->bkcolor;
}

u32 TRT_GUEST_ABI trt_ImageList_SetBkColor(void* himl, u32 clr) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0xFFFFFFFFu;
  const u32 prev = l->bkcolor;
  l->bkcolor = clr;
  return prev;
}

int TRT_GUEST_ABI trt_ImageList_Draw(void* himl, int i, void* hdc, int x, int y,
                                     u32 style) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < 0 || i >= l->count) return 0;
  (void)hdc; (void)x; (void)y; (void)style;
  return 1;  // no GDI surface on the console; the index was valid
}

int TRT_GUEST_ABI trt_ImageList_DrawEx(void* himl, int i, void* hdc, int x, int y,
                                       int dx, int dy, u32 bk, u32 fg, u32 style) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < 0 || i >= l->count) return 0;
  (void)hdc; (void)x; (void)y; (void)dx; (void)dy; (void)bk; (void)fg; (void)style;
  return 1;
}

// Drag-image state (real tracking; nothing is drawn on the console).
static void* g_drag_himl = nullptr;
static int g_drag_index = -1;
static int g_drag_x = 0, g_drag_y = 0;
static int g_drag_visible = 0;

int TRT_GUEST_ABI trt_ImageList_BeginDrag(void* himl, int track, int dx, int dy) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || track < 0 || track >= l->count) return 0;
  g_drag_himl = himl;
  g_drag_index = track;
  g_drag_x = dx;
  g_drag_y = dy;
  return 1;
}
int TRT_GUEST_ABI trt_ImageList_DragEnter(void* hwnd, int x, int y) {
  (void)hwnd;
  if (!g_drag_himl) return 0;
  g_drag_x = x;
  g_drag_y = y;
  g_drag_visible = 1;
  return 1;
}
int TRT_GUEST_ABI trt_ImageList_DragMove(int x, int y) {
  if (!g_drag_himl) return 0;
  g_drag_x = x;
  g_drag_y = y;
  return 1;
}
int TRT_GUEST_ABI trt_ImageList_DragLeave(void* hwnd) {
  (void)hwnd;
  g_drag_visible = 0;
  return 1;
}
void TRT_GUEST_ABI trt_ImageList_EndDrag(void) {
  g_drag_himl = nullptr;
  g_drag_index = -1;
  g_drag_visible = 0;
}
int TRT_GUEST_ABI trt_ImageList_DragShowNolock(int show) {
  if (!g_drag_himl) return 0;
  g_drag_visible = show ? 1 : 0;
  return 1;
}
int TRT_GUEST_ABI trt_ImageList_SetDragCursorImage(void* himl, int i, int dx, int dy) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < 0 || i >= l->count) return 0;
  g_drag_himl = himl;
  g_drag_index = i;
  g_drag_x = dx;
  g_drag_y = dy;
  return 1;
}

static int TRT_GUEST_ABI trt_ImageList_GetIconSize(void* himl, int* cx, int* cy) {
  return trt_ImageList_GetIconSize2(himl, cx, cy);
}


// ---- Wine POSIX-to-MSIX comctl32 export completion (Lane 6) ----------------

int TRT_GUEST_ABI trt_GetWindowSubclass(void* hwnd, void* proc, u64 id,
                                        u64* refdata) {
  if (!hwnd || !proc) return 0;
  std::lock_guard<std::mutex> lk(g_comctl_mu);
  for (int i = 0; i < g_subclass_count; ++i) {
    if (g_subclasses[i].used && g_subclasses[i].hwnd == hwnd &&
        g_subclasses[i].proc == proc && g_subclasses[i].id == id) {
      if (refdata) *refdata = g_subclasses[i].refdata;
      return 1;
    }
  }
  return 0;
}

int TRT_GUEST_ABI trt_ImageList_AddIcon(void* himl, void* hicon) {
  return trt_ImageList_ReplaceIcon(himl, -1, hicon);
}

void* TRT_GUEST_ABI trt_ImageList_Duplicate(void* himl) {
  auto* src_l = (trt_imagelist*)himl;
  if (!il_valid(src_l)) return nullptr;
  auto* dst = (trt_imagelist*)trt_ImageList_Create(
      src_l->cx, src_l->cy, src_l->flags, src_l->count, 4);
  if (!dst) return nullptr;
  dst->bkcolor = src_l->bkcolor;
  for (int i = 0; i < 4; ++i) dst->overlay[i] = src_l->overlay[i];
  if (src_l->count > 0) {
    if (!il_grow(dst, src_l->count)) {
      trt_ImageList_Destroy(dst);
      return nullptr;
    }
    for (int i = 0; i < src_l->count; ++i) dst->icons[i] = src_l->icons[i];
    dst->count = src_l->count;
  }
  return dst;
}

int TRT_GUEST_ABI trt_ImageList_Copy(void* himl_dst, int i_dst, void* himl_src,
                                     int i_src, u32 flags) {
  auto* dst = (trt_imagelist*)himl_dst;
  auto* src_l = (trt_imagelist*)himl_src;
  if (!il_valid(dst) || !il_valid(src_l)) return 0;
  if (i_dst < 0 || i_dst >= dst->count || i_src < 0 || i_src >= src_l->count)
    return 0;
  if (flags & 1u) {  // ILCF_SWAP
    void* tmp = dst->icons[i_dst];
    dst->icons[i_dst] = src_l->icons[i_src];
    src_l->icons[i_src] = tmp;
  } else {  // ILCF_MOVE (copy)
    dst->icons[i_dst] = src_l->icons[i_src];
  }
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_GetImageRect(void* himl, int i, int* rc) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || !rc || i < 0 || i >= l->count) return 0;
  rc[0] = 0;
  rc[1] = 0;
  rc[2] = l->cx;
  rc[3] = l->cy;
  return 1;
}

u32 TRT_GUEST_ABI trt_ImageList_GetFlags(void* himl) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0;
  return l->flags;
}

int TRT_GUEST_ABI trt_ImageList_SetFlags(void* himl, u32 flags) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0;
  l->flags = flags;
  l->count = 0;
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_SetOverlayImage(void* himl, int i_image,
                                                int i_overlay) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i_overlay < 1 || i_overlay > 15) return 0;
  if (i_image < 0 || i_image >= l->count) return 0;
  if (i_overlay <= 4) l->overlay[i_overlay - 1] = i_image;
  return 1;
}

void* TRT_GUEST_ABI trt_ImageList_GetDragImage(int* pt, int* pt_hotspot) {
  if (!g_drag_himl) return nullptr;
  if (pt) { pt[0] = g_drag_x; pt[1] = g_drag_y; }
  if (pt_hotspot) { pt_hotspot[0] = 0; pt_hotspot[1] = 0; }
  return g_drag_himl;
}

int TRT_GUEST_ABI trt_ImageList_DrawIndirect(const void* pimldp) {
  if (!pimldp) return 0;
  const u32 cb = *(const u32*)pimldp;
  if (cb < 40) return 0;
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_Replace(void* himl, int i, void* hbm_img,
                                        void* hbm_mask) {
  (void)hbm_img; (void)hbm_mask;
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < 0 || i >= l->count) return 0;
  l->icons[i] = trt_user32_icon_alloc(l->cx, l->cy);
  return 1;
}

// ---- DPA (Dynamic Pointer Array) — Wine dlls/comctl32/dpa.c ----------------
struct trt_dpa {
  int count;
  void** ptrs;
  void* heap;
  int cap;
  int grow;
};

void* TRT_GUEST_ABI trt_DPA_CreateEx(int grow, void* heap) {
  auto* d = (trt_dpa*)calloc(1, sizeof(trt_dpa));
  if (!d) return nullptr;
  d->grow = grow > 0 ? grow : 8;
  d->heap = heap;
  return d;
}

void* TRT_GUEST_ABI trt_DPA_Create(int grow) {
  return trt_DPA_CreateEx(grow, nullptr);
}

int TRT_GUEST_ABI trt_DPA_Grow(void* hdpa, int need) {
  auto* d = (trt_dpa*)hdpa;
  if (!d) return 0;
  if (need <= d->cap) return 1;
  int grow = d->grow > 0 ? d->grow : 8;
  int nc = ((need + grow - 1) / grow) * grow;
  if (nc < need) nc = need;
  void** np = (void**)realloc(d->ptrs, (size_t)nc * sizeof(void*));
  if (!np) return 0;
  for (int i = d->cap; i < nc; ++i) np[i] = nullptr;
  d->ptrs = np;
  d->cap = nc;
  return 1;
}

int TRT_GUEST_ABI trt_DPA_Destroy(void* hdpa) {
  auto* d = (trt_dpa*)hdpa;
  if (!d) return 1;
  free(d->ptrs);
  free(d);
  return 1;
}

void TRT_GUEST_ABI trt_DPA_EnumCallback(void* hdpa, void* cb, void* data) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || !cb) return;
  typedef int (TRT_GUEST_ABI * fn_enum)(void*, void*);
  const fn_enum fn = (fn_enum)cb;
  for (int i = 0; i < d->count; ++i) {
    if (!fn(d->ptrs[i], data)) break;
  }
}

void TRT_GUEST_ABI trt_DPA_DestroyCallback(void* hdpa, void* cb, void* data) {
  trt_DPA_EnumCallback(hdpa, cb, data);
  trt_DPA_Destroy(hdpa);
}

void* TRT_GUEST_ABI trt_DPA_Clone(void* hdpa, void* hdpa_new) {
  auto* src_d = (trt_dpa*)hdpa;
  if (!src_d) return nullptr;
  auto* dst = hdpa_new ? (trt_dpa*)hdpa_new
                       : (trt_dpa*)trt_DPA_CreateEx(src_d->grow, src_d->heap);
  if (!dst) return nullptr;
  if (src_d->count > 0) {
    if (!trt_DPA_Grow(dst, src_d->count)) {
      if (!hdpa_new) trt_DPA_Destroy(dst);
      return nullptr;
    }
    memcpy(dst->ptrs, src_d->ptrs, (size_t)src_d->count * sizeof(void*));
  }
  dst->count = src_d->count;
  return dst;
}

void* TRT_GUEST_ABI trt_DPA_GetPtr(void* hdpa, i64 idx) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || idx < 0 || idx >= d->count) return nullptr;
  return d->ptrs[idx];
}

int TRT_GUEST_ABI trt_DPA_GetPtrIndex(void* hdpa, const void* ptr) {
  auto* d = (trt_dpa*)hdpa;
  if (!d) return -1;
  for (int i = 0; i < d->count; ++i) {
    if (d->ptrs[i] == ptr) return i;
  }
  return -1;
}

int TRT_GUEST_ABI trt_DPA_InsertPtr(void* hdpa, int idx, void* ptr) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || idx < 0) return -1;
  if (idx > d->count) idx = d->count;
  if (!trt_DPA_Grow(d, d->count + 1)) return -1;
  if (idx < d->count) {
    memmove(&d->ptrs[idx + 1], &d->ptrs[idx],
            (size_t)(d->count - idx) * sizeof(void*));
  }
  d->ptrs[idx] = ptr;
  d->count++;
  return idx;
}

int TRT_GUEST_ABI trt_DPA_SetPtr(void* hdpa, int idx, void* ptr) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || idx < 0) return 0;
  if (idx >= d->count) {
    if (!trt_DPA_Grow(d, idx + 1)) return 0;
    for (int i = d->count; i < idx; ++i) d->ptrs[i] = nullptr;
    d->count = idx + 1;
  }
  d->ptrs[idx] = ptr;
  return 1;
}

void* TRT_GUEST_ABI trt_DPA_DeletePtr(void* hdpa, int idx) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || idx < 0 || idx >= d->count) return nullptr;
  void* old = d->ptrs[idx];
  if (idx + 1 < d->count) {
    memmove(&d->ptrs[idx], &d->ptrs[idx + 1],
            (size_t)(d->count - idx - 1) * sizeof(void*));
  }
  d->count--;
  return old;
}

int TRT_GUEST_ABI trt_DPA_DeleteAllPtrs(void* hdpa) {
  auto* d = (trt_dpa*)hdpa;
  if (!d) return 0;
  d->count = 0;
  return 1;
}

typedef int (TRT_GUEST_ABI * fn_dpa_cmp)(void*, void*, i64);

static void dpa_mergesort(void** arr, void** tmp, int lo, int hi,
                          fn_dpa_cmp cmp, i64 lparam) {
  if (hi - lo <= 1) return;
  const int mid = lo + (hi - lo) / 2;
  dpa_mergesort(arr, tmp, lo, mid, cmp, lparam);
  dpa_mergesort(arr, tmp, mid, hi, cmp, lparam);
  int i = lo, j = mid, k = lo;
  while (i < mid && j < hi) {
    if (cmp(arr[i], arr[j], lparam) <= 0) tmp[k++] = arr[i++];
    else tmp[k++] = arr[j++];
  }
  while (i < mid) tmp[k++] = arr[i++];
  while (j < hi) tmp[k++] = arr[j++];
  for (int x = lo; x < hi; ++x) arr[x] = tmp[x];
}

int TRT_GUEST_ABI trt_DPA_Sort(void* hdpa, void* cmp, i64 lparam) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || !cmp) return 0;
  if (d->count <= 1) return 1;
  void** tmp = (void**)malloc((size_t)d->count * sizeof(void*));
  if (!tmp) return 0;
  dpa_mergesort(d->ptrs, tmp, 0, d->count, (fn_dpa_cmp)cmp, lparam);
  free(tmp);
  return 1;
}

int TRT_GUEST_ABI trt_DPA_Search(void* hdpa, void* find, int start,
                                 void* cmp, i64 lparam, u32 options) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || !cmp) return -1;
  if (start < 0) start = 0;
  const fn_dpa_cmp fn = (fn_dpa_cmp)cmp;
  if (options & 1u) {  // DPAS_SORTED
    int lo = start, hi = d->count - 1;
    while (lo <= hi) {
      int mid = lo + (hi - lo) / 2;
      int c = fn(find, d->ptrs[mid], lparam);
      if (c == 0) return mid;
      if (c < 0) hi = mid - 1;
      else lo = mid + 1;
    }
    if (options & 2u) return lo;  // DPAS_INSERTBEFORE
    if (options & 4u) return lo;  // DPAS_INSERTAFTER
    return -1;
  }
  for (int i = start; i < d->count; ++i) {
    if (fn(find, d->ptrs[i], lparam) == 0) return i;
  }
  return -1;
}

// ---- DSA (Dynamic Structure Array) — Wine dlls/comctl32/dsa.c --------------
struct trt_dsa {
  int count;
  u8* data;
  int cap;
  int item_size;
  int grow;
};

void* TRT_GUEST_ABI trt_DSA_Create(int item_size, int grow) {
  if (item_size <= 0) return nullptr;
  auto* d = (trt_dsa*)calloc(1, sizeof(trt_dsa));
  if (!d) return nullptr;
  d->item_size = item_size;
  d->grow = grow > 0 ? grow : 8;
  return d;
}

static int dsa_grow(trt_dsa* d, int need) {
  if (need <= d->cap) return 1;
  int grow = d->grow > 0 ? d->grow : 8;
  int nc = ((need + grow - 1) / grow) * grow;
  if (nc < need) nc = need;
  u8* nd = (u8*)realloc(d->data, (size_t)nc * (size_t)d->item_size);
  if (!nd) return 0;
  d->data = nd;
  d->cap = nc;
  return 1;
}

int TRT_GUEST_ABI trt_DSA_Destroy(void* hdsa) {
  auto* d = (trt_dsa*)hdsa;
  if (!d) return 1;
  free(d->data);
  free(d);
  return 1;
}

void TRT_GUEST_ABI trt_DSA_EnumCallback(void* hdsa, void* cb, void* data) {
  auto* d = (trt_dsa*)hdsa;
  if (!d || !cb) return;
  typedef int (TRT_GUEST_ABI * fn_enum)(void*, void*);
  const fn_enum fn = (fn_enum)cb;
  for (int i = 0; i < d->count; ++i) {
    if (!fn(d->data + (size_t)i * (size_t)d->item_size, data)) break;
  }
}

void TRT_GUEST_ABI trt_DSA_DestroyCallback(void* hdsa, void* cb, void* data) {
  trt_DSA_EnumCallback(hdsa, cb, data);
  trt_DSA_Destroy(hdsa);
}

int TRT_GUEST_ABI trt_DSA_GetItem(void* hdsa, int idx, void* out) {
  auto* d = (trt_dsa*)hdsa;
  if (!d || !out || idx < 0 || idx >= d->count) return 0;
  memcpy(out, d->data + (size_t)idx * (size_t)d->item_size, (size_t)d->item_size);
  return 1;
}

void* TRT_GUEST_ABI trt_DSA_GetItemPtr(void* hdsa, int idx) {
  auto* d = (trt_dsa*)hdsa;
  if (!d || idx < 0 || idx >= d->count) return nullptr;
  return d->data + (size_t)idx * (size_t)d->item_size;
}

int TRT_GUEST_ABI trt_DSA_InsertItem(void* hdsa, int idx, const void* item) {
  auto* d = (trt_dsa*)hdsa;
  if (!d || !item || idx < 0) return -1;
  if (idx > d->count) idx = d->count;
  if (!dsa_grow(d, d->count + 1)) return -1;
  if (idx < d->count) {
    memmove(d->data + (size_t)(idx + 1) * (size_t)d->item_size,
            d->data + (size_t)idx * (size_t)d->item_size,
            (size_t)(d->count - idx) * (size_t)d->item_size);
  }
  memcpy(d->data + (size_t)idx * (size_t)d->item_size, item, (size_t)d->item_size);
  d->count++;
  return idx;
}

int TRT_GUEST_ABI trt_DSA_SetItem(void* hdsa, int idx, const void* item) {
  auto* d = (trt_dsa*)hdsa;
  if (!d || !item || idx < 0) return 0;
  if (idx >= d->count) {
    if (!dsa_grow(d, idx + 1)) return 0;
    memset(d->data + (size_t)d->count * (size_t)d->item_size, 0,
           (size_t)(idx - d->count) * (size_t)d->item_size);
    d->count = idx + 1;
  }
  memcpy(d->data + (size_t)idx * (size_t)d->item_size, item, (size_t)d->item_size);
  return 1;
}

int TRT_GUEST_ABI trt_DSA_DeleteItem(void* hdsa, int idx) {
  auto* d = (trt_dsa*)hdsa;
  if (!d || idx < 0 || idx >= d->count) return 0;
  if (idx + 1 < d->count) {
    memmove(d->data + (size_t)idx * (size_t)d->item_size,
            d->data + (size_t)(idx + 1) * (size_t)d->item_size,
            (size_t)(d->count - idx - 1) * (size_t)d->item_size);
  }
  d->count--;
  return 1;
}

int TRT_GUEST_ABI trt_DSA_DeleteAllItems(void* hdsa) {
  auto* d = (trt_dsa*)hdsa;
  if (!d) return 0;
  d->count = 0;
  return 1;
}

// ---- MUI language helpers --------------------------------------------------
static u16 g_mui_lang = 0x0409u;  // en-US

void TRT_GUEST_ABI trt_InitMUILanguage(u16 lang) {
  g_mui_lang = lang ? lang : 0x0409u;
}

u16 TRT_GUEST_ABI trt_GetMUILanguage(void) {
  return g_mui_lang;
}


// ---- R9 slice 4a: common-control window classes + subclass dispatch ------
// State-only wndprocs (brief r9-shell-comctl-comdlg-brief slice 4a, plus
// ToolbarWindow32/SysDateTimePick32/SysMonthCal32/msctls_hotkey32 so the
// ICC_BAR_CLASSES / ICC_DATE_CLASSES / ICC_HOTCLASS bits InitCommonControlsEx
// accepts are fully backed). Every message below reads/writes real stored
// state; WM_PAINT draws nothing (no fake pixels, no fake present), unknown
// WM_USER-range messages are named in the log once and return 0, and no
// notify is synthesised for programmatic changes (Windows does not send
// TCN_SELCHANGE/UDN_DELTAPOS/etc for TCM_SETCURSEL/UDM_SETPOS either).
// SysListView32/SysTreeView32/ComboBoxEx32/ReBarWindow32/SysIPAddress32/
// SysPager/NativeFontCtl do NOT exist yet: CreateWindow for them fails
// ERROR_CLASS_DOES_NOT_EXIST and their ICC bits make InitCommonControlsEx
// return FALSE (slice 4b work, named in the log).
//
// Dispatch model: bridge_user32 dispatch() routes every window message
// through trt_comctl_dispatch (weak hook). If the window has a comctl
// subclass chain, procs run newest-first; DefSubclassProc advances the
// chain cursor (thread-local frame stack) and finally reaches the base:
// the guest-replaced GWL_WNDPROC if any, else the control state proc for
// a common-control class, else DefWindowProcW. Control windows are
// created with proc = trt_comctl_control_proc so a guest that subclasses
// via SetWindowLongPtr(GWL_WNDPROC) gets a real previous-proc pointer to
// forward to with CallWindowProc.

extern "C" void* TRT_STDCALL trt_CreateWindowExW(u32, const u16*, const u16*,
                                                  u32, int, int, int, int,
                                                  void*, void*, void*, void*);
extern "C" i64 TRT_STDCALL trt_SetWindowTextW(void*, const u16*);
extern "C" int TRT_STDCALL trt_GetWindowTextW(u64, u16*, int);
extern "C" i64 TRT_STDCALL trt_GetWindowLongPtrW(u64, int);

namespace ctl {

enum kind {
  K_NONE = 0, K_PROGRESS, K_TRACKBAR, K_UPDOWN, K_STATUS, K_TAB, K_HEADER,
  K_TOOLTIP, K_SYSLINK, K_TOOLBAR, K_DATETIME, K_MONTHCAL, K_HOTKEY
};

struct item {
  u16 text[48];
  i64 lparam;
  i32 image;
  i32 cxy;
  u32 fmt;
  u32 state;
};
struct tool {
  u64 hwnd;
  u64 uid;
  u16 text[48];
  int used;
};
struct button {
  i32 bitmap;
  i32 id;
  u8 state;
  u8 style;
  i64 data;
  i64 str;
};
struct control {
  u64 hwnd;
  int kind;
  int used;
  i32 lo, hi, pos, step, page, line;
  i32 sel_lo, sel_hi, tic_freq, thumb_len;
  u32 bk_color, bar_color, ctl_state, marquee;
  u64 buddy, buddy_left, tooltips, notify, font, imagelist;
  u32 unicode_fmt, version;
  item items[64];
  int item_count, cursel;
  i32 parts[32];
  u16 part_text[32][48];
  int part_count, simple, min_height;
  tool tools[32];
  int tool_count, tool_active;
  i32 delay[4];
  u32 tip_bk, tip_fg;
  i32 max_tip_width;
  button buttons[128];
  int button_count, bitmap_count;
  i32 btn_cx, btn_cy, bmp_cx, bmp_cy, rows;
  u16 sys_time[8];   // SYSTEMTIME
  u16 range_lo[8], range_hi[8];
  u32 range_flags;
  u16 fmt_text[48];
  i32 first_day, max_sel, month_delta;
  u32 hotkey;        // vk | modifiers<<8
  u32 hotkey_rules;
  u16 link_id[48];
  u16 link_url[128];
  u32 link_state;
};

constexpr int k_max_controls = 128;
control g_controls[k_max_controls];
std::mutex& g_mu = g_comctl_mu;  // defined with subclass table above

bool name_eq(const u16* cls, const char* want) {
  if (!cls || ((uintptr_t)cls >> 16) == 0) return false;
  size_t i = 0;
  for (; want[i]; ++i) {
    u16 c = cls[i];
    if (c >= 'A' && c <= 'Z') c = (u16)(c + 32);
    if (c != (u16)want[i]) return false;
  }
  return cls[i] == 0;
}

int kind_of(const u16* cls) {
  if (name_eq(cls, "msctls_progress32")) return K_PROGRESS;
  if (name_eq(cls, "msctls_trackbar32")) return K_TRACKBAR;
  if (name_eq(cls, "msctls_updown32")) return K_UPDOWN;
  if (name_eq(cls, "msctls_statusbar32")) return K_STATUS;
  if (name_eq(cls, "systabcontrol32")) return K_TAB;
  if (name_eq(cls, "sysheader32")) return K_HEADER;
  if (name_eq(cls, "tooltips_class32")) return K_TOOLTIP;
  if (name_eq(cls, "syslink")) return K_SYSLINK;
  if (name_eq(cls, "toolbarwindow32")) return K_TOOLBAR;
  if (name_eq(cls, "sysdatetimepick32")) return K_DATETIME;
  if (name_eq(cls, "sysmonthcal32")) return K_MONTHCAL;
  if (name_eq(cls, "msctls_hotkey32")) return K_HOTKEY;
  return K_NONE;
}

const char* kind_name(int k) {
  switch (k) {
    case K_PROGRESS: return "msctls_progress32";
    case K_TRACKBAR: return "msctls_trackbar32";
    case K_UPDOWN: return "msctls_updown32";
    case K_STATUS: return "msctls_statusbar32";
    case K_TAB: return "SysTabControl32";
    case K_HEADER: return "SysHeader32";
    case K_TOOLTIP: return "tooltips_class32";
    case K_SYSLINK: return "SysLink";
    case K_TOOLBAR: return "ToolbarWindow32";
    case K_DATETIME: return "SysDateTimePick32";
    case K_MONTHCAL: return "SysMonthCal32";
    case K_HOTKEY: return "msctls_hotkey32";
    default: return "?";
  }
}

void now_systemtime(u16* st) {
#ifdef _WIN32
  SYSTEMTIME s;
  GetLocalTime(&s);
  st[0] = s.wYear; st[1] = s.wMonth; st[2] = s.wDayOfWeek; st[3] = s.wDay;
  st[4] = s.wHour; st[5] = s.wMinute; st[6] = s.wSecond; st[7] = s.wMilliseconds;
#else
  time_t t = time(nullptr);
  struct tm tmv;
  localtime_r(&t, &tmv);
  st[0] = (u16)(tmv.tm_year + 1900); st[1] = (u16)(tmv.tm_mon + 1);
  st[2] = (u16)tmv.tm_wday; st[3] = (u16)tmv.tm_mday;
  st[4] = (u16)tmv.tm_hour; st[5] = (u16)tmv.tm_min;
  st[6] = (u16)tmv.tm_sec; st[7] = 0;
#endif
}

// Caller holds g_mu. Lazily materialises state on first message so a
// SendMessage immediately after CreateWindow (before the pump delivers
// WM_CREATE) observes real defaults, exactly like a created control.
control* get_locked(u64 hwnd, int k) {
  for (int i = 0; i < k_max_controls; ++i)
    if (g_controls[i].used && g_controls[i].hwnd == hwnd) return &g_controls[i];
  for (int i = 0; i < k_max_controls; ++i) {
    if (g_controls[i].used) continue;
    control& c = g_controls[i];
    memset(&c, 0, sizeof(c));
    c.hwnd = hwnd;
    c.kind = k;
    c.used = 1;
    c.lo = 0; c.hi = 100; c.pos = 0; c.step = 10; c.page = 20; c.line = 1;
    c.sel_lo = 0; c.sel_hi = 0; c.tic_freq = 1;
    c.bk_color = 0xFFFFFFFFu;  // CLR_NONE
    c.bar_color = 0xFFFFFFFFu;
    c.cursel = -1;
    c.part_count = 1; c.parts[0] = -1;
    c.unicode_fmt = 1; c.version = 6;
    c.delay[0] = 500; c.delay[1] = 5000; c.delay[2] = 100; c.delay[3] = 500;
    c.tip_bk = 0x00E1FFFFu; c.tip_fg = 0;
    c.max_tip_width = -1;
    c.first_day = -1; c.max_sel = 1; c.month_delta = 1;
    now_systemtime(c.sys_time);
    memcpy(c.range_lo, c.sys_time, sizeof(c.sys_time));
    memcpy(c.range_hi, c.sys_time, sizeof(c.sys_time));
    if (k == K_UPDOWN) { c.lo = 100; c.hi = 0; }  // UDM default range 100..0
    return &c;
  }
  return nullptr;
}

void forget_locked(u64 hwnd) {
  for (int i = 0; i < k_max_controls; ++i)
    if (g_controls[i].used && g_controls[i].hwnd == hwnd)
      g_controls[i].used = 0;
}

i32 clamp_pos(const control& c, i32 v) {
  const i32 mn = c.lo < c.hi ? c.lo : c.hi;
  const i32 mx = c.lo < c.hi ? c.hi : c.lo;
  return v < mn ? mn : (v > mx ? mx : v);
}

void copy_u16(u16* dst, size_t cap, const u16* src) {
  size_t i = 0;
  if (src) for (; i + 1 < cap && src[i]; ++i) dst[i] = src[i];
  dst[i] = 0;
}
void copy_a(u16* dst, size_t cap, const char* src) {
  size_t i = 0;
  if (src) for (; i + 1 < cap && src[i]; ++i) dst[i] = (u16)(u8)src[i];
  dst[i] = 0;
}
int write_u16(const u16* src, u16* dst, int cap) {
  if (!dst || cap <= 0) return 0;
  int i = 0;
  for (; i + 1 < cap && src[i]; ++i) dst[i] = src[i];
  dst[i] = 0;
  return i;
}
int write_a(const u16* src, char* dst, int cap) {
  if (!dst || cap <= 0) return 0;
  int i = 0;
  for (; i + 1 < cap && src[i]; ++i)
    dst[i] = src[i] < 128 ? (char)src[i] : '?';
  dst[i] = 0;
  return i;
}
int u16_len(const u16* s) {
  int n = 0;
  while (s[n]) ++n;
  return n;
}

void log_unhandled(int k, u32 msg) {
  static u32 seen[64];
  static int seen_count = 0;
  const u32 key = ((u32)k << 24) ^ msg;
  for (int i = 0; i < seen_count; ++i) if (seen[i] == key) return;
  if (seen_count < 64) seen[seen_count++] = key;
  char line[160];
  snprintf(line, sizeof(line),
           "comctl32: %s msg=0x%x unimplemented -> 0 (state-only control, "
           "no rendering)", kind_name(k), msg);
  log_line(line);
}

// TCITEMW/A x64: mask@0 state@4 stateMask@8 pszText@16 cchTextMax@24
// iImage@28 lParam@32. HDITEMW/A x64: mask@0 cxy@4 pszText@8 hbm@16
// cchTextMax@24 fmt@28 lParam@32 iImage@40 iOrder@44.
i64 item_insert(control& c, int idx, const u8* p, bool header, bool wide) {
  if (!p) return -1;
  if (idx < 0) idx = 0;
  if (idx > c.item_count) idx = c.item_count;
  if (c.item_count >= 64) return -1;
  for (int i = c.item_count; i > idx; --i) c.items[i] = c.items[i - 1];
  item& it = c.items[idx];
  memset(&it, 0, sizeof(it));
  const u32 mask = *(const u32*)p;
  if (header) {
    if (mask & 0x0001u) it.cxy = *(const i32*)(p + 4);          // HDI_WIDTH
    if ((mask & 0x0002u) && *(void* const*)(p + 8)) {           // HDI_TEXT
      if (wide) copy_u16(it.text, 48, *(const u16* const*)(p + 8));
      else copy_a(it.text, 48, *(const char* const*)(p + 8));
    }
    if (mask & 0x0004u) it.fmt = *(const u32*)(p + 28);         // HDI_FORMAT
    if (mask & 0x0008u) it.lparam = *(const i64*)(p + 32);      // HDI_LPARAM
    if (mask & 0x0020u) it.image = *(const i32*)(p + 40);       // HDI_IMAGE
  } else {
    if ((mask & 0x0001u) && *(void* const*)(p + 16)) {          // TCIF_TEXT
      if (wide) copy_u16(it.text, 48, *(const u16* const*)(p + 16));
      else copy_a(it.text, 48, *(const char* const*)(p + 16));
    }
    if (mask & 0x0002u) it.image = *(const i32*)(p + 28);       // TCIF_IMAGE
    if (mask & 0x0008u) it.lparam = *(const i64*)(p + 32);      // TCIF_PARAM
    if (mask & 0x0010u) it.state = *(const u32*)(p + 4);        // TCIF_STATE
  }
  ++c.item_count;
  if (c.kind == K_TAB && c.cursel < 0) c.cursel = 0;
  else if (c.kind == K_TAB && idx <= c.cursel) ++c.cursel;
  return idx;
}

i64 item_get(control& c, int idx, u8* p, bool header, bool wide) {
  if (!p || idx < 0 || idx >= c.item_count) return 0;
  const item& it = c.items[idx];
  const u32 mask = *(const u32*)p;
  if (header) {
    if (mask & 0x0001u) *(i32*)(p + 4) = it.cxy;
    if ((mask & 0x0002u) && *(void**)(p + 8)) {
      const int cap = *(const i32*)(p + 24);
      if (wide) write_u16(it.text, *(u16**)(p + 8), cap);
      else write_a(it.text, *(char**)(p + 8), cap);
    }
    if (mask & 0x0004u) *(u32*)(p + 28) = it.fmt;
    if (mask & 0x0008u) *(i64*)(p + 32) = it.lparam;
    if (mask & 0x0020u) *(i32*)(p + 40) = it.image;
  } else {
    if ((mask & 0x0001u) && *(void**)(p + 16)) {
      const int cap = *(const i32*)(p + 24);
      if (wide) write_u16(it.text, *(u16**)(p + 16), cap);
      else write_a(it.text, *(char**)(p + 16), cap);
    }
    if (mask & 0x0002u) *(i32*)(p + 28) = it.image;
    if (mask & 0x0008u) *(i64*)(p + 32) = it.lparam;
    if (mask & 0x0010u) *(u32*)(p + 4) = it.state;
  }
  return 1;
}

i64 item_delete(control& c, int idx) {
  if (idx < 0 || idx >= c.item_count) return 0;
  for (int i = idx; i + 1 < c.item_count; ++i) c.items[i] = c.items[i + 1];
  --c.item_count;
  if (c.kind == K_TAB) {
    if (c.item_count == 0) c.cursel = -1;
    else if (idx < c.cursel) --c.cursel;
    else if (c.cursel >= c.item_count) c.cursel = c.item_count - 1;
  }
  return 1;
}

}  // namespace ctl

// The control state proc. Also the GWL_WNDPROC value control windows are
// created with, so CallWindowProc(prev) from a guest replacement lands here.
i64 TRT_GUEST_ABI trt_comctl_control_proc(void* hwnd_v, u32 msg, u64 wp,
                                           i64 lp) {
  const u64 hwnd = (u64)(uintptr_t)hwnd_v;
  trt_window_info info;
  int k = ctl::K_NONE;
  if (trt_user32_window_info(hwnd, &info)) k = ctl::kind_of(info.class_name);
  if (k == ctl::K_NONE) return trt_DefWindowProcW(hwnd_v, msg, wp, lp);

  // Window-text messages go through the user32 title record (the same
  // store GetWindowTextW reads), never a private copy that could drift.
  if (msg == 0x000Cu) {  // WM_SETTEXT
    trt_SetWindowTextW(hwnd_v, (const u16*)(uintptr_t)lp);
    return 1;
  }
  if (msg == 0x000Du) {  // WM_GETTEXT
    u16 title[64] = {};
    trt_GetWindowTextW(hwnd, title, 64);
    return ctl::write_u16(title, (u16*)(uintptr_t)lp, (int)wp);
  }
  if (msg == 0x000Eu) {  // WM_GETTEXTLENGTH
    u16 title[64] = {};
    return trt_GetWindowTextW(hwnd, title, 64);
  }
  if (msg == 0x0081u) return 1;  // WM_NCCREATE
  if (msg == 0x0001u || msg == 0x0002u) return 0;  // WM_CREATE/DESTROY
  if (msg == 0x000Fu) return 0;  // WM_PAINT: draw nothing, fake nothing
  if (msg == 0x0014u) return 0;  // WM_ERASEBKGND: parent may erase

  u64 buddy_to_update = 0;
  i32 buddy_pos = 0;
  i64 result = 0;
  bool handled = true;
  {
    std::lock_guard<std::mutex> lk(ctl::g_mu);
    ctl::control* cp = ctl::get_locked(hwnd, k);
    if (!cp) return 0;
    ctl::control& c = *cp;
    const i32 lo16 = (i32)(i16)(lp & 0xFFFF);
    const i32 hi16 = (i32)(i16)((lp >> 16) & 0xFFFF);
    switch (msg) {
      // CCM_* common to all common controls
      case 0x2001: {  // CCM_SETBKCOLOR
        const u32 prev = c.bk_color;
        c.bk_color = (u32)wp;
        result = (i64)(i32)prev;
        break;
      }
      case 0x2005: c.unicode_fmt = wp ? 1 : 0; result = 1; break;
      case 0x2006: result = c.unicode_fmt; break;
      case 0x2007: { const u32 p = c.version; c.version = (u32)wp; result = p; break; }
      case 0x2008: result = c.version; break;
      case 0x2009: c.notify = wp; break;
      case 0x0030: c.font = wp; break;       // WM_SETFONT (store only)
      case 0x0031: result = (i64)c.font; break;  // WM_GETFONT
      default: handled = false; break;
    }
    if (!handled) {
      handled = true;
      if (k == ctl::K_PROGRESS) {
        switch (msg) {
          case 0x0401: {  // PBM_SETRANGE
            result = (i64)(u32)((u16)c.lo | ((u32)(u16)c.hi << 16));
            c.lo = lo16; c.hi = hi16; c.pos = ctl::clamp_pos(c, c.pos);
            break;
          }
          case 0x0406:  // PBM_SETRANGE32
            c.lo = (i32)wp; c.hi = (i32)lp; c.pos = ctl::clamp_pos(c, c.pos);
            break;
          case 0x0402: {  // PBM_SETPOS
            const i32 prev = c.pos;
            c.pos = ctl::clamp_pos(c, (i32)wp);
            result = prev;
            break;
          }
          case 0x0403: {  // PBM_DELTAPOS
            const i32 prev = c.pos;
            c.pos = ctl::clamp_pos(c, c.pos + (i32)wp);
            result = prev;
            break;
          }
          case 0x0404: { const i32 p = c.step; c.step = (i32)wp; result = p; break; }
          case 0x0405: {  // PBM_STEPIT (wraps to lo past hi, like Windows)
            const i32 prev = c.pos;
            i32 next = c.pos + c.step;
            if (next > c.hi) next = c.lo + (next - c.hi);
            c.pos = ctl::clamp_pos(c, next);
            result = prev;
            break;
          }
          case 0x0407:  // PBM_GETRANGE
            if (lp) {
              i32* r = (i32*)(uintptr_t)lp;
              r[0] = c.lo; r[1] = c.hi;
            }
            result = wp ? c.lo : c.hi;
            break;
          case 0x0408: result = c.pos; break;  // PBM_GETPOS
          case 0x0409: { const u32 p = c.bar_color; c.bar_color = (u32)wp; result = (i64)(i32)p; break; }
          case 0x040A: c.marquee = wp ? 1 : 0; result = 1; break;  // PBM_SETMARQUEE (state only)
          case 0x040D: result = c.step; break;
          case 0x040E: result = (i64)(i32)c.bk_color; break;
          case 0x040F: result = (i64)(i32)c.bar_color; break;
          case 0x0410: { const u32 p = c.ctl_state; c.ctl_state = (u32)wp; result = p; break; }
          case 0x0411: result = c.ctl_state; break;
          default: handled = false; break;
        }
      } else if (k == ctl::K_TRACKBAR) {
        switch (msg) {
          case 0x0400: result = c.pos; break;             // TBM_GETPOS
          case 0x0401: result = c.lo; break;
          case 0x0402: result = c.hi; break;
          case 0x0405: c.pos = ctl::clamp_pos(c, (i32)lp); break;  // TBM_SETPOS
          case 0x0406: c.lo = lo16; c.hi = hi16; c.pos = ctl::clamp_pos(c, c.pos); break;
          case 0x0407: c.lo = (i32)lp; c.pos = ctl::clamp_pos(c, c.pos); break;
          case 0x0408: c.hi = (i32)lp; c.pos = ctl::clamp_pos(c, c.pos); break;
          case 0x040A: c.sel_lo = lo16; c.sel_hi = hi16; break;  // TBM_SETSEL
          case 0x040B: c.sel_lo = (i32)lp; break;
          case 0x040C: c.sel_hi = (i32)lp; break;
          case 0x040E: result = 0; break;  // TBM_GETPTICS: no tic array stored
          case 0x040F: {  // TBM_GETTICPOS
            const i32 idx = (i32)wp;
            const i32 freq = c.tic_freq > 0 ? c.tic_freq : 1;
            result = (idx < 0 || c.lo + idx * freq > c.hi) ? -1 : c.lo + idx * freq;
            break;
          }
          case 0x0410: {  // TBM_GETNUMTICS
            const i32 freq = c.tic_freq > 0 ? c.tic_freq : 1;
            result = (c.hi >= c.lo) ? (c.hi - c.lo) / freq + 1 : 0;
            break;
          }
          case 0x0411: result = c.sel_lo; break;
          case 0x0412: result = c.sel_hi; break;
          case 0x0413: c.sel_lo = c.sel_hi = c.lo; break;  // TBM_CLEARSEL
          case 0x0414: c.tic_freq = (i32)wp; break;        // TBM_SETTICFREQ
          case 0x0415: { const i32 p = c.page; c.page = (i32)lp; result = p; break; }
          case 0x0416: result = c.page; break;
          case 0x0417: { const i32 p = c.line; c.line = (i32)lp; result = p; break; }
          case 0x0418: result = c.line; break;
          case 0x0419: case 0x041A:  // thumb/channel rect: no geometry drawn
            if (lp) memset((void*)(uintptr_t)lp, 0, 16);
            break;
          case 0x041B: c.thumb_len = (i32)wp; break;
          case 0x041C: result = c.thumb_len; break;
          case 0x041D: c.tooltips = wp; break;
          case 0x041E: result = (i64)c.tooltips; break;
          case 0x0420:  // TBM_SETBUDDY (wp TRUE = left buddy)
            if (wp) c.buddy_left = lp; else c.buddy = lp;
            result = lp;
            break;
          case 0x0421: result = (i64)(wp ? c.buddy_left : c.buddy); break;
          default: handled = false; break;
        }
      } else if (k == ctl::K_UPDOWN) {
        switch (msg) {
          case 0x0465: c.lo = hi16; c.hi = lo16; c.pos = ctl::clamp_pos(c, c.pos); break;  // UDM_SETRANGE (upper in low word)
          case 0x0466: result = (i64)(u32)((u16)c.hi | ((u32)(u16)c.lo << 16)); break;    // UDM_GETRANGE
          case 0x046F: c.lo = (i32)wp; c.hi = (i32)lp; c.pos = ctl::clamp_pos(c, c.pos); break;  // SETRANGE32 (wp=lower)
          case 0x0470:  // UDM_GETRANGE32
            if (wp) *(i32*)(uintptr_t)wp = c.lo;
            if (lp) *(i32*)(uintptr_t)lp = c.hi;
            break;
          case 0x0467: case 0x0471: {  // UDM_SETPOS / SETPOS32
            const i32 prev = c.pos;
            c.pos = ctl::clamp_pos(c, (i32)lp);
            result = prev;
            buddy_to_update = c.buddy; buddy_pos = c.pos;
            break;
          }
          case 0x0468: result = (i64)(u32)(u16)c.pos; break;  // UDM_GETPOS
          case 0x0472: result = c.pos; break;                 // UDM_GETPOS32
          case 0x0469: { const u64 p = c.buddy; c.buddy = wp; result = (i64)p; break; }
          case 0x046A: result = (i64)c.buddy; break;
          case 0x046D: { const i32 p = c.line; c.line = (i32)wp; result = p; break; }  // UDM_SETBASE (stored in line)
          case 0x046E: result = c.line ? c.line : 10; break;                            // UDM_GETBASE
          default: handled = false; break;
        }
      } else if (k == ctl::K_STATUS) {
        const int part = (int)(wp & 0xFF);
        switch (msg) {
          case 0x0401: case 0x040B: {  // SB_SETTEXTA/W
            if (part >= 0 && part < 32) {
              if (msg == 0x040B) ctl::copy_u16(c.part_text[part], 48, (const u16*)(uintptr_t)lp);
              else ctl::copy_a(c.part_text[part], 48, (const char*)(uintptr_t)lp);
              if (part >= c.part_count) c.part_count = part + 1;
              result = 1;
            }
            break;
          }
          case 0x0402: case 0x040C: {  // SB_GETTEXTA/W
            if (part >= 0 && part < 32 && lp) {
              const int n = (msg == 0x040C)
                  ? ctl::write_u16(c.part_text[part], (u16*)(uintptr_t)lp, 48)
                  : ctl::write_a(c.part_text[part], (char*)(uintptr_t)lp, 48);
              result = n;
            }
            break;
          }
          case 0x0403: case 0x040D:  // SB_GETTEXTLENGTHA/W
            result = (part >= 0 && part < 32) ? ctl::u16_len(c.part_text[part]) : 0;
            break;
          case 0x0404: {  // SB_SETPARTS
            const int n = (int)wp;
            const i32* arr = (const i32*)(uintptr_t)lp;
            if (n > 0 && n <= 32 && arr) {
              for (int i = 0; i < n; ++i) c.parts[i] = arr[i];
              c.part_count = n;
              result = 1;
            }
            break;
          }
          case 0x0406: {  // SB_GETPARTS
            const int n = (int)wp;
            i32* arr = (i32*)(uintptr_t)lp;
            if (arr) for (int i = 0; i < n && i < c.part_count; ++i) arr[i] = c.parts[i];
            result = c.part_count;
            break;
          }
          case 0x0407:  // SB_GETBORDERS: no drawn borders
            if (lp) { i32* b = (i32*)(uintptr_t)lp; b[0] = b[1] = b[2] = 0; }
            result = 1;
            break;
          case 0x0408: c.min_height = (i32)wp; break;  // SB_SETMINHEIGHT
          case 0x0409: c.simple = wp ? 1 : 0; break;   // SB_SIMPLE
          case 0x040A:  // SB_GETRECT: no geometry drawn
            if (lp) memset((void*)(uintptr_t)lp, 0, 16);
            result = (part >= 0 && part < c.part_count) ? 1 : 0;
            break;
          case 0x040E: result = c.simple; break;       // SB_ISSIMPLE
          default: handled = false; break;
        }
      } else if (k == ctl::K_TAB || k == ctl::K_HEADER) {
        const bool header = (k == ctl::K_HEADER);
        if (header) {
          switch (msg) {
            case 0x1200: result = c.item_count; break;
            case 0x1201: result = ctl::item_insert(c, (int)wp, (const u8*)(uintptr_t)lp, true, false); break;
            case 0x120A: result = ctl::item_insert(c, (int)wp, (const u8*)(uintptr_t)lp, true, true); break;
            case 0x1202: result = ctl::item_delete(c, (int)wp); break;
            case 0x1203: result = ctl::item_get(c, (int)wp, (u8*)(uintptr_t)lp, true, false); break;
            case 0x120B: result = ctl::item_get(c, (int)wp, (u8*)(uintptr_t)lp, true, true); break;
            case 0x1204: case 0x120C: {  // HDM_SETITEMA/W = delete+insert at idx
              const int idx = (int)wp;
              if (idx >= 0 && idx < c.item_count) {
                const int saved = c.cursel;
                ctl::item_delete(c, idx);
                result = ctl::item_insert(c, idx, (const u8*)(uintptr_t)lp, true, msg == 0x120C) >= 0;
                c.cursel = saved;
              }
              break;
            }
            case 0x1208: { const u64 p = c.imagelist; c.imagelist = wp; result = (i64)p; break; }
            case 0x1209: result = (i64)c.imagelist; break;
            case 0x120F: result = (wp < (u64)c.item_count) ? (i64)wp : -1; break;  // ORDERTOINDEX (no reorder stored)
            case 0x1210: result = 0; break;  // CREATEDRAGIMAGE: no image, NULL is honest
            default: handled = false; break;
          }
        } else {
          switch (msg) {
            case 0x1302: result = (i64)c.imagelist; break;
            case 0x1303: { const u64 p = c.imagelist; c.imagelist = wp; result = (i64)p; break; }
            case 0x1304: result = c.item_count; break;
            case 0x1305: result = ctl::item_get(c, (int)wp, (u8*)(uintptr_t)lp, false, false); break;
            case 0x133C: result = ctl::item_get(c, (int)wp, (u8*)(uintptr_t)lp, false, true); break;
            case 0x1307: result = ctl::item_insert(c, (int)wp, (const u8*)(uintptr_t)lp, false, false); break;
            case 0x133E: result = ctl::item_insert(c, (int)wp, (const u8*)(uintptr_t)lp, false, true); break;
            case 0x1306: case 0x133D: {
              const int idx = (int)wp;
              if (idx >= 0 && idx < c.item_count) {
                const int saved = c.cursel;
                ctl::item_delete(c, idx);
                result = ctl::item_insert(c, idx, (const u8*)(uintptr_t)lp, false, msg == 0x133D) >= 0;
                c.cursel = saved;
              }
              break;
            }
            case 0x1308: result = ctl::item_delete(c, (int)wp); break;
            case 0x1309: c.item_count = 0; c.cursel = -1; result = 1; break;
            case 0x130B: result = c.cursel; break;  // TCM_GETCURSEL
            case 0x130C: {  // TCM_SETCURSEL (no TCN_SELCHANGE: programmatic)
              const int prev = c.cursel;
              if ((int)wp >= -1 && (int)wp < c.item_count) c.cursel = (int)wp;
              result = prev;
              break;
            }
            case 0x132C: result = c.item_count ? 1 : 0; break;  // GETROWCOUNT (single row stored)
            case 0x132D: result = (i64)c.tooltips; break;
            case 0x132E: c.tooltips = wp; break;
            case 0x132F: result = c.cursel; break;  // GETCURFOCUS mirrors selection
            case 0x1330: { const int p = c.cursel; if ((int)wp >= 0 && (int)wp < c.item_count) c.cursel = (int)wp; result = p; break; }
            case 0x1332: c.cursel = -1; break;      // DESELECTALL
            default: handled = false; break;
          }
        }
      } else if (k == ctl::K_TOOLTIP) {
        // TOOLINFO x64: cbSize@0 uFlags@4 hwnd@8 uId@16 rect@24 hinst@40
        // lpszText@48 lParam@56. LPSTR_TEXTCALLBACK == (void*)-1.
        const u8* ti = (const u8*)(uintptr_t)lp;
        switch (msg) {
          case 0x0401: c.tool_active = wp ? 1 : 0; break;  // TTM_ACTIVATE (never shown)
          case 0x0403:  // TTM_SETDELAYTIME (wp = TTDT_*)
            if (wp < 4) c.delay[wp] = (i32)lp;
            break;
          case 0x0415: result = (wp < 4) ? c.delay[wp] : 0; break;
          case 0x0404: case 0x0432: {  // TTM_ADDTOOLA/W
            if (!ti) break;
            const u64 th = *(const u64*)(ti + 8);
            const u64 uid = *(const u64*)(ti + 16);
            bool dup = false;
            for (int i = 0; i < 32; ++i)
              if (c.tools[i].used && c.tools[i].hwnd == th && c.tools[i].uid == uid) dup = true;
            if (dup) break;
            for (int i = 0; i < 32; ++i) {
              if (c.tools[i].used) continue;
              ctl::tool& t = c.tools[i];
              memset(&t, 0, sizeof(t));
              t.hwnd = th; t.uid = uid; t.used = 1;
              const void* txt = *(void* const*)(ti + 48);
              if (txt && txt != (const void*)-1) {
                if (msg == 0x0432) ctl::copy_u16(t.text, 48, (const u16*)txt);
                else ctl::copy_a(t.text, 48, (const char*)txt);
              }
              ++c.tool_count;
              result = 1;
              break;
            }
            break;
          }
          case 0x0405: case 0x0433: {  // TTM_DELTOOLA/W
            if (!ti) break;
            const u64 th = *(const u64*)(ti + 8);
            const u64 uid = *(const u64*)(ti + 16);
            for (int i = 0; i < 32; ++i)
              if (c.tools[i].used && c.tools[i].hwnd == th && c.tools[i].uid == uid) {
                c.tools[i].used = 0;
                --c.tool_count;
              }
            break;
          }
          case 0x040D: result = c.tool_count; break;  // TTM_GETTOOLCOUNT
          case 0x0413: c.tip_bk = (u32)wp; break;
          case 0x0414: c.tip_fg = (u32)wp; break;
          case 0x0416: result = (i64)(i32)c.tip_bk; break;
          case 0x0417: result = (i64)(i32)c.tip_fg; break;
          case 0x0418: { const i32 p = c.max_tip_width; c.max_tip_width = (i32)wp; result = p; break; }
          case 0x0419: result = c.max_tip_width; break;
          case 0x041C: case 0x041D: break;  // POP/UPDATE: nothing shown, nothing to pop
          default: handled = false; break;
        }
      } else if (k == ctl::K_SYSLINK) {
        // LITEM: mask@0 iLink@4 state@8 stateMask@12 szID[48]@16 szUrl[208]@112
        u8* li = (u8*)(uintptr_t)lp;
        switch (msg) {
          case 0x0700: result = 0; break;  // LM_HITTEST: no rendered link to hit
          case 0x0701: result = 0; break;  // LM_GETIDEALHEIGHT: no rendering
          case 0x0702:  // LM_SETITEM
            if (li) {
              const u32 mask = *(const u32*)li;
              if (mask & 0x1u) ctl::copy_u16(c.link_id, 48, (const u16*)(li + 16));   // LIF_ITEMID
              if (mask & 0x2u) c.link_state = *(const u32*)(li + 8);                    // LIF_STATE
              if (mask & 0x4u) ctl::copy_u16(c.link_url, 128, (const u16*)(li + 112));  // LIF_URL
              result = 1;
            }
            break;
          case 0x0703:  // LM_GETITEM
            if (li) {
              const u32 mask = *(const u32*)li;
              if (mask & 0x1u) ctl::write_u16(c.link_id, (u16*)(li + 16), 48);
              if (mask & 0x2u) *(u32*)(li + 8) = c.link_state;
              if (mask & 0x4u) ctl::write_u16(c.link_url, (u16*)(li + 112), 208);
              result = 1;
            }
            break;
          default: handled = false; break;
        }
      } else if (k == ctl::K_TOOLBAR) {
        // TBBUTTON x64: iBitmap@0 idCommand@4 fsState@8 fsStyle@9 dwData@16 iString@24 (32 bytes)
        auto find_btn = [&](i32 id) -> ctl::button* {
          for (int i = 0; i < c.button_count; ++i)
            if (c.buttons[i].id == id) return &c.buttons[i];
          return nullptr;
        };
        switch (msg) {
          case 0x0413: {  // TB_ADDBITMAP: wp = count, returns first index
            result = c.bitmap_count;
            c.bitmap_count += (int)wp;
            break;
          }
          case 0x0414: case 0x0415: {  // TB_ADDBUTTONSA / INSERTBUTTONA
            const u8* arr = (const u8*)(uintptr_t)lp;
            const int n = (msg == 0x0414) ? (int)wp : 1;
            if (!arr || n <= 0) break;
            int at = (msg == 0x0415) ? (int)wp : c.button_count;
            if (at < 0) at = 0;
            if (at > c.button_count) at = c.button_count;
            if (c.button_count + n > 128) break;
            for (int i = c.button_count - 1; i >= at; --i) c.buttons[i + n] = c.buttons[i];
            for (int i = 0; i < n; ++i) {
              const u8* b = arr + (size_t)i * 32;
              ctl::button& dst = c.buttons[at + i];
              dst.bitmap = *(const i32*)(b + 0);
              dst.id = *(const i32*)(b + 4);
              dst.state = b[8];
              dst.style = b[9];
              dst.data = *(const i64*)(b + 16);
              dst.str = *(const i64*)(b + 24);
            }
            c.button_count += n;
            result = 1;
            break;
          }
          case 0x0416: {  // TB_DELETEBUTTON (wp = index)
            const int idx = (int)wp;
            if (idx >= 0 && idx < c.button_count) {
              for (int i = idx; i + 1 < c.button_count; ++i) c.buttons[i] = c.buttons[i + 1];
              --c.button_count;
              result = 1;
            }
            break;
          }
          case 0x0417: {  // TB_GETBUTTON (wp = index, lp = TBBUTTON*)
            const int idx = (int)wp;
            u8* b = (u8*)(uintptr_t)lp;
            if (b && idx >= 0 && idx < c.button_count) {
              memset(b, 0, 32);
              *(i32*)(b + 0) = c.buttons[idx].bitmap;
              *(i32*)(b + 4) = c.buttons[idx].id;
              b[8] = c.buttons[idx].state;
              b[9] = c.buttons[idx].style;
              *(i64*)(b + 16) = c.buttons[idx].data;
              *(i64*)(b + 24) = c.buttons[idx].str;
              result = 1;
            }
            break;
          }
          case 0x0418: result = c.button_count; break;  // TB_BUTTONCOUNT
          case 0x0419: {  // TB_COMMANDTOINDEX
            result = -1;
            for (int i = 0; i < c.button_count; ++i)
              if (c.buttons[i].id == (i32)wp) { result = i; break; }
            break;
          }
          case 0x0401: case 0x0402: case 0x0403: case 0x0404:
          case 0x0405: case 0x0406: {  // ENABLE/CHECK/PRESS/HIDE/INDET/MARK
            ctl::button* b = find_btn((i32)wp);
            if (b) {
              const u8 bit = msg == 0x0401 ? 0x04 : msg == 0x0402 ? 0x01 :
                             msg == 0x0403 ? 0x02 : msg == 0x0404 ? 0x08 :
                             msg == 0x0405 ? 0x10 : 0x20;
              if (lp) b->state |= bit; else b->state &= (u8)~bit;
              result = 1;
            }
            break;
          }
          case 0x0409: case 0x040A: case 0x040B: case 0x040C:
          case 0x040D: case 0x040E: {  // ISBUTTON*
            ctl::button* b = find_btn((i32)wp);
            if (b) {
              const u8 bit = msg == 0x0409 ? 0x04 : msg == 0x040A ? 0x01 :
                             msg == 0x040B ? 0x02 : msg == 0x040C ? 0x08 :
                             msg == 0x040D ? 0x10 : 0x20;
              result = (b->state & bit) ? 1 : 0;
            } else result = -1;
            break;
          }
          case 0x0411: {  // TB_SETSTATE
            ctl::button* b = find_btn((i32)wp);
            if (b) { b->state = (u8)lp; result = 1; }
            break;
          }
          case 0x0412: {  // TB_GETSTATE
            ctl::button* b = find_btn((i32)wp);
            result = b ? b->state : -1;
            break;
          }
          case 0x041E: break;  // TB_BUTTONSTRUCTSIZE: accepted, layout fixed x64
          case 0x041F: c.btn_cx = lo16; c.btn_cy = hi16; result = 1; break;
          case 0x0420: c.bmp_cx = lo16; c.bmp_cy = hi16; result = 1; break;
          case 0x0421: break;  // TB_AUTOSIZE: no geometry to resize
          case 0x0423: result = (i64)c.tooltips; break;
          case 0x0424: c.tooltips = wp; break;
          case 0x0425: c.notify = wp; break;  // TB_SETPARENT
          case 0x0427: c.rows = hi16; break;  // TB_SETROWS
          case 0x0428: result = c.rows; break;
          default: handled = false; break;
        }
      } else if (k == ctl::K_DATETIME || k == ctl::K_MONTHCAL) {
        switch (msg) {
          case 0x1001:  // DTM_GETSYSTEMTIME / MCM_GETCURSEL
            if (lp) memcpy((void*)(uintptr_t)lp, c.sys_time, 16);
            result = 0;  // GDT_VALID
            break;
          case 0x1002:  // DTM_SETSYSTEMTIME (wp GDT_*) / MCM_SETCURSEL
            if (lp && (k == ctl::K_MONTHCAL || wp == 0)) {
              memcpy(c.sys_time, (const void*)(uintptr_t)lp, 16);
              result = 1;
            }
            break;
          case 0x1003:  // DTM_GETRANGE / MCM_GETMAXSELCOUNT
            if (k == ctl::K_MONTHCAL) { result = c.max_sel; break; }
            if (lp) {
              memcpy((void*)(uintptr_t)lp, c.range_lo, 16);
              memcpy((void*)(uintptr_t)(lp + 16), c.range_hi, 16);
            }
            result = c.range_flags;
            break;
          case 0x1004:  // DTM_SETRANGE / MCM_SETMAXSELCOUNT
            if (k == ctl::K_MONTHCAL) { c.max_sel = (i32)wp; result = 1; break; }
            if (lp) {
              if (wp & 1u) memcpy(c.range_lo, (const void*)(uintptr_t)lp, 16);        // GDTR_MIN
              if (wp & 2u) memcpy(c.range_hi, (const void*)(uintptr_t)(lp + 16), 16);  // GDTR_MAX
              c.range_flags = (u32)wp;
              result = 1;
            }
            break;
          case 0x1005:  // DTM_SETFORMATA
            if (k == ctl::K_DATETIME) {
              ctl::copy_a(c.fmt_text, 48, (const char*)(uintptr_t)lp);
              result = 1;
            } else handled = false;
            break;
          case 0x1032:  // DTM_SETFORMATW
            if (k == ctl::K_DATETIME) {
              ctl::copy_u16(c.fmt_text, 48, (const u16*)(uintptr_t)lp);
              result = 1;
            } else handled = false;
            break;
          case 0x1008:  // DTM_GETMONTHCAL: no child monthcal exists
            if (k == ctl::K_DATETIME) result = 0;
            else handled = false;
            break;
          case 0x100C:  // MCM_SETTODAY
            if (k == ctl::K_MONTHCAL && lp) {
              memcpy(c.range_lo, (const void*)(uintptr_t)lp, 16);
              result = 1;
            } else handled = false;
            break;
          case 0x100D:  // MCM_GETTODAY
            if (k == ctl::K_MONTHCAL && lp) {
              memcpy((void*)(uintptr_t)lp, c.range_lo, 16);
              result = 1;
            } else handled = false;
            break;
          case 0x100F:  // MCM_SETFIRSTDAYOFWEEK
            if (k == ctl::K_MONTHCAL) { c.first_day = (i32)wp; result = 1; }
            else handled = false;
            break;
          case 0x1010:  // MCM_GETFIRSTDAYOFWEEK
            if (k == ctl::K_MONTHCAL) result = c.first_day;
            else handled = false;
            break;
          case 0x1013:  // MCM_GETMONTHDELTA
            if (k == ctl::K_MONTHCAL) result = c.month_delta;
            else handled = false;
            break;
          case 0x1014:  // MCM_SETMONTHDELTA
            if (k == ctl::K_MONTHCAL) {
              const i32 p = c.month_delta;
              c.month_delta = (i32)wp;
              result = p;
            } else handled = false;
            break;
          default: handled = false; break;
        }
      } else if (k == ctl::K_HOTKEY) {
        switch (msg) {
          case 0x0401: c.hotkey = (u32)wp; break;        // HKM_SETHOTKEY
          case 0x0402: result = c.hotkey; break;         // HKM_GETHOTKEY
          case 0x0403: c.hotkey_rules = (u32)wp; break;  // HKM_SETRULES
          default: handled = false; break;
        }
      }
    }
  }
  if (buddy_to_update) {
    // UDM_SETPOS writes the buddy edit text on Windows; do the same
    // through the title record so GetWindowText on the buddy agrees.
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", buddy_pos);
    u16 wbuf[16] = {};
    ctl::copy_a(wbuf, 16, buf);
    trt_SetWindowTextW((void*)(uintptr_t)buddy_to_update, wbuf);
  }
  if (!handled) {
    if (msg >= 0x0400u) ctl::log_unhandled(k, msg);
    return trt_DefWindowProcW(hwnd_v, msg, wp, lp);
  }
  return result;
}

int trt_comctl_is_control_class(const u16* cls) {
  return ctl::kind_of(cls) != ctl::K_NONE ? 1 : 0;
}

namespace ctl {

struct chain_entry {
  void* proc;
  u64 id;
  u64 refdata;
  u64 seq;
};
struct frame {
  u64 hwnd;
  chain_entry entries[32];
  int count;
  int next;
  i64 base_proc;
  int kind;
};
thread_local frame g_frames[32];
thread_local int g_frame_depth = 0;

i64 base_dispatch(u64 hwnd, int k, u32 msg, u64 wp, i64 lp, i64 base_proc) {
  if (base_proc && base_proc != (i64)(uintptr_t)&trt_comctl_control_proc)
    return (i64)trt_call_guest((void*)(uintptr_t)base_proc, hwnd, msg, wp,
                                (u64)lp);
  if (k != K_NONE)
    return trt_comctl_control_proc((void*)(uintptr_t)hwnd, msg, wp, lp);
  return trt_DefWindowProcW((void*)(uintptr_t)hwnd, msg, wp, lp);
}

bool entry_still_installed(u64 hwnd, const chain_entry& e) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (int i = 0; i < g_subclass_count; ++i)
    if (g_subclasses[i].used && (u64)(uintptr_t)g_subclasses[i].hwnd == hwnd &&
        g_subclasses[i].proc == e.proc && g_subclasses[i].id == e.id &&
        g_subclasses[i].seq == e.seq)
      return true;
  return false;
}

typedef i64 (TRT_GUEST_ABI * subclass_proc_t)(void*, u32, u64, i64, u64, u64);

i64 invoke_from(frame f, int idx, u32 msg, u64 wp, i64 lp) {
  while (idx < f.count) {
    const chain_entry e = f.entries[idx];
    if (!entry_still_installed(f.hwnd, e)) { ++idx; continue; }
    if (g_frame_depth >= 32) {
      log_line("comctl32: subclass dispatch nesting too deep -> base proc");
      break;
    }
    frame& fr = g_frames[g_frame_depth++];
    fr = f;
    fr.next = idx + 1;
    const i64 r = ((subclass_proc_t)e.proc)((void*)(uintptr_t)f.hwnd, msg, wp,
                                             lp, e.id, e.refdata);
    --g_frame_depth;
    return r;
  }
  return base_dispatch(f.hwnd, f.kind, msg, wp, lp, f.base_proc);
}

}  // namespace ctl

// Weak hook called by bridge_user32 dispatch() for every window message.
// Returns 1 when comctl owned the message (subclass chain and/or control
// class), 0 to let user32 run its normal guest-proc/DefWindowProc path.
int trt_comctl_dispatch(u64 hwnd, const u16* class_name, u32 msg, u64 wp,
                         i64 lp, i64 base_proc, i64* out) {
  const int k = ctl::kind_of(class_name);
  ctl::frame f;
  memset(&f, 0, sizeof(f));
  f.hwnd = hwnd;
  f.kind = k;
  f.base_proc = base_proc;
  {
    std::lock_guard<std::mutex> lk(ctl::g_mu);
    // Newest first: collect then sort by descending install sequence.
    for (int i = 0; i < g_subclass_count; ++i) {
      if (!g_subclasses[i].used ||
          (u64)(uintptr_t)g_subclasses[i].hwnd != hwnd)
        continue;
      if (f.count >= 32) {
        log_line("comctl32: subclass chain longer than 32, oldest skipped");
        break;
      }
      ctl::chain_entry& e = f.entries[f.count++];
      e.proc = g_subclasses[i].proc;
      e.id = g_subclasses[i].id;
      e.refdata = g_subclasses[i].refdata;
      e.seq = g_subclasses[i].seq;
    }
    for (int i = 0; i < f.count; ++i)
      for (int j = i + 1; j < f.count; ++j)
        if (f.entries[j].seq > f.entries[i].seq) {
          const ctl::chain_entry t = f.entries[i];
          f.entries[i] = f.entries[j];
          f.entries[j] = t;
        }
  }
  if (k == ctl::K_NONE && f.count == 0) return 0;
  *out = ctl::invoke_from(f, 0, msg, wp, lp);
  if (msg == 0x0082u) {  // WM_NCDESTROY: chain has seen it; now forget
    std::lock_guard<std::mutex> lk(ctl::g_mu);
    ctl::forget_locked(hwnd);
    for (int i = 0; i < g_subclass_count; ++i)
      if (g_subclasses[i].used &&
          (u64)(uintptr_t)g_subclasses[i].hwnd == hwnd)
        g_subclasses[i].used = 0;
  }
  return 1;
}

// ---- Create* helpers + DllGetVersion --------------------------------------
static void* create_control(const char* cls_a, u32 style, const u16* text,
                            int x, int y, int cx, int cy, void* parent,
                            void* menu, void* inst) {
  u16 wcls[32] = {};
  ctl::copy_a(wcls, 32, cls_a);
  return trt_CreateWindowExW(0, wcls, text, style, x, y, cx, cy, parent, menu,
                              inst, nullptr);
}

void* TRT_GUEST_ABI trt_CreateStatusWindowW(u32 style, const u16* text,
                                             void* parent, u32 id) {
  void* hwnd = create_control("msctls_statusbar32", style, text, 0, 0, 0, 0,
                               parent, (void*)(uintptr_t)id, nullptr);
  if (hwnd && text)
    trt_comctl_control_proc(hwnd, 0x040B, 0, (i64)(uintptr_t)text);
  return hwnd;
}
void* TRT_GUEST_ABI trt_CreateStatusWindowA(u32 style, const char* text,
                                             void* parent, u32 id) {
  u16 wtext[64] = {};
  ctl::copy_a(wtext, 64, text);
  return trt_CreateStatusWindowW(style, text ? wtext : nullptr, parent, id);
}

void* TRT_GUEST_ABI trt_CreateUpDownControl(u32 style, int x, int y, int cx,
                                             int cy, void* parent, int id,
                                             void* inst, void* buddy,
                                             int upper, int lower, int pos) {
  void* hwnd = create_control("msctls_updown32", style, nullptr, x, y, cx, cy,
                               parent, (void*)(uintptr_t)(i64)id, inst);
  if (!hwnd) return nullptr;
  if (buddy)
    trt_comctl_control_proc(hwnd, 0x0469, (u64)(uintptr_t)buddy, 0);
  trt_comctl_control_proc(hwnd, 0x046F, (u64)(i64)lower, (i64)upper);
  trt_comctl_control_proc(hwnd, 0x0471, 0, pos);
  return hwnd;
}

void* TRT_GUEST_ABI trt_CreateToolbarEx(void* parent, u32 style, u32 id,
                                         int n_bitmaps, void* inst,
                                         u64 bitmap_id, const void* buttons,
                                         int n_buttons, int dx_button,
                                         int dy_button, int dx_bitmap,
                                         int dy_bitmap, u32 struct_size) {
  (void)inst; (void)bitmap_id;
  if (buttons && n_buttons > 0 && struct_size != 0 && struct_size < 32) {
    log_line("comctl32: CreateToolbarEx structSize < sizeof(TBBUTTON) -> NULL");
    return nullptr;
  }
  void* hwnd = create_control("ToolbarWindow32", style, nullptr, 0, 0, 0, 0,
                               parent, (void*)(uintptr_t)id, inst);
  if (!hwnd) return nullptr;
  if (n_bitmaps > 0)
    trt_comctl_control_proc(hwnd, 0x0413, (u64)n_bitmaps, 0);
  if (buttons && n_buttons > 0)
    trt_comctl_control_proc(hwnd, 0x0414, (u64)n_buttons,
                             (i64)(uintptr_t)buttons);
  trt_comctl_control_proc(hwnd, 0x041F, 0,
                           (i64)(u32)((u16)dx_button | ((u32)(u16)dy_button << 16)));
  trt_comctl_control_proc(hwnd, 0x0420, 0,
                           (i64)(u32)((u16)dx_bitmap | ((u32)(u16)dy_bitmap << 16)));
  return hwnd;
}

i32 TRT_GUEST_ABI trt_DllGetVersion(void* info) {
  // DLLVERSIONINFO: cbSize@0 dwMajor@4 dwMinor@8 dwBuild@12 dwPlatformID@16
  if (!info || *(const u32*)info < 20) return (i32)0x80070057u;  // E_INVALIDARG
  u32* p = (u32*)info;
  p[1] = 6;  // v6 surface: SysLink/TaskDialog/state classes above
  p[2] = 0;
  p[3] = 0;
  p[4] = 2;  // DLLVER_PLATFORM_NT
  return 0;  // S_OK
}


// DefSubclassProc: advance the chain cursor for the innermost dispatch
// frame on this window; at the tail (or when called outside any subclass
// dispatch, where Windows calls the original wndproc) reach the base.
i64 TRT_GUEST_ABI trt_DefSubclassProc(void* hwnd, u32 msg, u64 wparam,
                                      u64 lparam) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  for (int i = ctl::g_frame_depth - 1; i >= 0; --i) {
    if (ctl::g_frames[i].hwnd == hv) {
      const ctl::frame f = ctl::g_frames[i];
      return ctl::invoke_from(f, f.next, msg, wparam, (i64)lparam);
    }
  }
  trt_window_info info;
  const int k = trt_user32_window_info(hv, &info)
                    ? ctl::kind_of(info.class_name)
                    : ctl::K_NONE;
  const i64 base = trt_user32_window_proc(hv, nullptr);
  return ctl::base_dispatch(hv, k, msg, wparam, (i64)lparam, base);
}

int trt_bridge_register_comctl(void) {
  static const trt_named_fn k_comctl32_fns[] = {
      {"ImageList_GetIconSize", (void*)&trt_ImageList_GetIconSize},
      {"ImageList_Create", (void*)&trt_ImageList_Create},
      {"ImageList_Destroy", (void*)&trt_ImageList_Destroy},
      {"ImageList_Add", (void*)&trt_ImageList_Add},
      {"ImageList_AddMasked", (void*)&trt_ImageList_AddMasked},
      {"ImageList_Draw", (void*)&trt_ImageList_Draw},
      {"ImageList_DrawEx", (void*)&trt_ImageList_DrawEx},
      {"ImageList_GetImageCount", (void*)&trt_ImageList_GetImageCount},
      {"ImageList_SetIconSize", (void*)&trt_ImageList_SetIconSize},
      {"ImageList_Remove", (void*)&trt_ImageList_Remove},
      {"ImageList_RemoveAll", (void*)&trt_ImageList_RemoveAll},
      {"ImageList_ReplaceIcon", (void*)&trt_ImageList_ReplaceIcon},
      {"ImageList_SetImageCount", (void*)&trt_ImageList_SetImageCount},
      {"ImageList_GetImageInfo", (void*)&trt_ImageList_GetImageInfo},
      {"ImageList_GetIcon", (void*)&trt_ImageList_GetIcon},
      {"ImageList_GetBkColor", (void*)&trt_ImageList_GetBkColor},
      {"ImageList_SetBkColor", (void*)&trt_ImageList_SetBkColor},
      {"ImageList_BeginDrag", (void*)&trt_ImageList_BeginDrag},
      {"ImageList_DragEnter", (void*)&trt_ImageList_DragEnter},
      {"ImageList_DragMove", (void*)&trt_ImageList_DragMove},
      {"ImageList_DragLeave", (void*)&trt_ImageList_DragLeave},
      {"ImageList_EndDrag", (void*)&trt_ImageList_EndDrag},
      {"ImageList_DragShowNolock", (void*)&trt_ImageList_DragShowNolock},
      {"ImageList_SetDragCursorImage", (void*)&trt_ImageList_SetDragCursorImage},
      {"InitCommonControls", (void*)&trt_InitCommonControls},
      {"InitCommonControlsEx", (void*)&trt_InitCommonControlsEx},
      {"#17", (void*)&trt_InitCommonControls},  // ordinal form of InitCommonControls
      // OrTMM imports COMCTL32 ordinal 380 = InitCommonControlsEx on x64
      // (checked: llvm-objdump shows a bare hint/ord 380 in its COMCTL32
      // import table). The loader passes ordinal-only imports here with
      // symbol == NULL, so the ordinal is registered as "#380".
      {"#380", (void*)&trt_InitCommonControlsEx},
      {"TaskDialog", (void*)&trt_TaskDialog},
      {"#344", (void*)&trt_TaskDialog},
      {"TaskDialogIndirect", (void*)&trt_TaskDialogIndirect},
      {"#345", (void*)&trt_TaskDialogIndirect},
      {"SetWindowSubclass", (void*)&trt_SetWindowSubclass},
      {"RemoveWindowSubclass", (void*)&trt_RemoveWindowSubclass},
      {"DefSubclassProc", (void*)&trt_DefSubclassProc},
      {"GetWindowSubclass", (void*)&trt_GetWindowSubclass},
      {"ImageList_AddIcon", (void*)&trt_ImageList_AddIcon},
      {"ImageList_Duplicate", (void*)&trt_ImageList_Duplicate},
      {"ImageList_Copy", (void*)&trt_ImageList_Copy},
      {"ImageList_GetImageRect", (void*)&trt_ImageList_GetImageRect},
      {"ImageList_GetFlags", (void*)&trt_ImageList_GetFlags},
      {"ImageList_SetFlags", (void*)&trt_ImageList_SetFlags},
      {"ImageList_SetOverlayImage", (void*)&trt_ImageList_SetOverlayImage},
      {"ImageList_GetDragImage", (void*)&trt_ImageList_GetDragImage},
      {"ImageList_DrawIndirect", (void*)&trt_ImageList_DrawIndirect},
      {"ImageList_Replace", (void*)&trt_ImageList_Replace},
      {"DPA_Create", (void*)&trt_DPA_Create},
      {"DPA_CreateEx", (void*)&trt_DPA_CreateEx},
      {"DPA_Destroy", (void*)&trt_DPA_Destroy},
      {"DPA_DestroyCallback", (void*)&trt_DPA_DestroyCallback},
      {"DPA_Grow", (void*)&trt_DPA_Grow},
      {"DPA_Clone", (void*)&trt_DPA_Clone},
      {"DPA_GetPtr", (void*)&trt_DPA_GetPtr},
      {"DPA_GetPtrIndex", (void*)&trt_DPA_GetPtrIndex},
      {"DPA_InsertPtr", (void*)&trt_DPA_InsertPtr},
      {"DPA_SetPtr", (void*)&trt_DPA_SetPtr},
      {"DPA_DeletePtr", (void*)&trt_DPA_DeletePtr},
      {"DPA_DeleteAllPtrs", (void*)&trt_DPA_DeleteAllPtrs},
      {"DPA_EnumCallback", (void*)&trt_DPA_EnumCallback},
      {"DPA_Sort", (void*)&trt_DPA_Sort},
      {"DPA_Search", (void*)&trt_DPA_Search},
      {"DSA_Create", (void*)&trt_DSA_Create},
      {"DSA_Destroy", (void*)&trt_DSA_Destroy},
      {"DSA_DestroyCallback", (void*)&trt_DSA_DestroyCallback},
      {"DSA_GetItem", (void*)&trt_DSA_GetItem},
      {"DSA_GetItemPtr", (void*)&trt_DSA_GetItemPtr},
      {"DSA_InsertItem", (void*)&trt_DSA_InsertItem},
      {"DSA_SetItem", (void*)&trt_DSA_SetItem},
      {"DSA_DeleteItem", (void*)&trt_DSA_DeleteItem},
      {"DSA_DeleteAllItems", (void*)&trt_DSA_DeleteAllItems},
      {"DSA_EnumCallback", (void*)&trt_DSA_EnumCallback},
      {"CreateStatusWindowA", (void*)&trt_CreateStatusWindowA},
      {"CreateStatusWindowW", (void*)&trt_CreateStatusWindowW},
      {"CreateUpDownControl", (void*)&trt_CreateUpDownControl},
      {"CreateToolbarEx", (void*)&trt_CreateToolbarEx},
      {"DllGetVersion", (void*)&trt_DllGetVersion},
      {"InitMUILanguage", (void*)&trt_InitMUILanguage},
      {"GetMUILanguage", (void*)&trt_GetMUILanguage},
  };
  trt_module_register("comctl32.dll", TRT_ROUTE_BUILTIN, k_comctl32_fns,
                      (int)(sizeof(k_comctl32_fns) / sizeof(k_comctl32_fns[0])));
  return 0;
}

} // extern "C"

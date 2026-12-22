// tiramisu/src/trt/bridge_gdi.cpp
// GDI32 bridge. See bridge_gdi.h.
//
// Object table: every object carries a type tag and its bytes (LOGFONTW
// for fonts, color for brushes/pens, pixel buffer for bitmaps/DIB sections).
// Handles are 0xGCxxxxxx-tagged values the guest treats as opaque HGDIOBJ.
// DCs are the USER32 DC records (shared with bridge_user32 via
// trt_user32_dc_*); the per-DC "selected object" state lives there.
#include "bridge_gdi.h"
#include "bridge_opengl32.h"
#include "bridge_user32.h"
#include "gdi_raster.h"
#include "input.h"
#include "thunk.h"
#include "trt.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace gdilog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) gdilog::line(s_)

// Defined later in this file (DC text state section and the DC state stack);
// declared at file scope so early callers (SaveDC, the DC forget hook) reach
// the same entities instead of anonymous-namespace duplicates.
extern "C" bool dc_text_state(void* hdc, trt_dc_text_state* st);
extern "C" void dc_saved_forget(void* hdc);

namespace {

constexpr u32 TRT_GDI_OBJ_FONT = 1;
constexpr u32 TRT_GDI_OBJ_BRUSH = 2;
constexpr u32 TRT_GDI_OBJ_PEN = 3;
constexpr u32 TRT_GDI_OBJ_REGION = 4;
constexpr u32 TRT_GDI_OBJ_BITMAP = 5;
constexpr u32 TRT_GDI_OBJ_PALETTE = 6;

// LOGFONTW is 28 fixed bytes + lfFaceName[32] * 2 bytes = 92. The old 96
// read four bytes past the caller's struct (ASan stack-buffer-overflow in
// CreateFontIndirectW) and made GetObjectW report a size nobody allocated.
constexpr u32 LF_BYTES = 92;

struct gdi_obj {
  u32 type;
  u32 size;          // payload bytes (0 = stateless, e.g. solid brush color)
  u8 data[LF_BYTES]; // LOGFONTW copy for fonts
  u32 color;         // COLORREF for brushes/pens
  i32 bm_w;          // bitmap width
  i32 bm_h;          // bitmap height
  u16 bm_bpp;        // bitmap bits per pixel
  void* bm_bits;     // allocated DIB/bitmap pixel buffer
  u16 dib_color_count;
  u32 dib_colors[256];
  u16 pal_count;
  u32 pal_entries[256];
  i32 rg_l, rg_t, rg_r, rg_b;  // region bounds (CreateRectRgn)
  // Shaped regions: kind 0 = rectangle (bounds only), 1 = ellipse inscribed
  // in the bounds, 2 = polygon (rg_n vertices in rg_pts, rg_mode is the
  // ALTERNATE/WINDING fill mode). Bounds alone used to answer PtInRegion /
  // FillRgn for ellipses and polygons, which is a different shape.
  i32 rg_kind;
  i32 rg_mode;
  i32 rg_n;
  i32 rg_pts[256];  // up to 128 polygon vertices
  i32 pen_width;    // CreatePen/ExtCreatePen width (0 = cosmetic 1px)
  u32 pen_style;
  bool used;
};
constexpr int GDI_MAX_OBJECTS = 128;
gdi_obj g_objs[GDI_MAX_OBJECTS];

constexpr u32 GDI_HANDLE_TAG = 0x67430000u; // 'gC'

u32 handle_index(u32 h) { return h & 0xFFFFu; }

void* make_handle(int slot) {
  return (void*)(uintptr_t)(GDI_HANDLE_TAG | (u32)(slot + 1));
}

gdi_obj* obj_by_handle(u32 h) {
  if ((h & 0xFFFF0000u) != GDI_HANDLE_TAG) return nullptr;
  const u32 idx = handle_index(h);
  if (idx == 0 || idx > GDI_MAX_OBJECTS) return nullptr;
  gdi_obj* o = &g_objs[idx - 1];
  return o->used ? o : nullptr;
}

int obj_alloc(u32 type) {
  for (int i = 0; i < GDI_MAX_OBJECTS; ++i) {
    if (!g_objs[i].used) {
      memset(&g_objs[i], 0, sizeof(g_objs[i]));
      g_objs[i].used = true;
      g_objs[i].type = type;
      return i;
    }
  }
  return -1;
}

// ---- shaped regions -------------------------------------------------------
// Point membership for the region shapes this bridge can represent exactly.
// Complex boolean results (union/xor of disjoint shapes) are NOT faked with
// bounding boxes in CombineRgn; they fail named there instead.
bool rg_contains(const gdi_obj* o, i32 x, i32 y) {
  if (!o || o->rg_r <= o->rg_l || o->rg_b <= o->rg_t) return false;
  if (x < o->rg_l || x >= o->rg_r || y < o->rg_t || y >= o->rg_b)
    return false;
  if (o->rg_kind == 1) {  // ellipse inscribed in the bounds
    const double cx = ((double)o->rg_l + (double)o->rg_r) / 2.0;
    const double cy = ((double)o->rg_t + (double)o->rg_b) / 2.0;
    const double rx = ((double)o->rg_r - (double)o->rg_l) / 2.0;
    const double ry = ((double)o->rg_b - (double)o->rg_t) / 2.0;
    const double dx = ((double)x + 0.5 - cx) / rx;
    const double dy = ((double)y + 0.5 - cy) / ry;
    return dx * dx + dy * dy <= 1.0;
  }
  if (o->rg_kind == 2 && o->rg_n >= 3) {  // polygon, even-odd or winding
    int winding = 0;
    bool inside = false;
    for (i32 i = 0, j = o->rg_n - 1; i < o->rg_n; j = i++) {
      const i32 xi = o->rg_pts[i * 2], yi = o->rg_pts[i * 2 + 1];
      const i32 xj = o->rg_pts[j * 2], yj = o->rg_pts[j * 2 + 1];
      if ((yi > y) != (yj > y)) {
        const double xint = (double)xi +
            (double)(y - yi) * (double)(xj - xi) / (double)(yj - yi);
        if ((double)x < xint) inside = !inside;
      }
      if (yj <= y) {
        if (yi > y && (double)(xi - xj) * (y - yj) -
                           (double)(x - xj) * (yi - yj) > 0)
          ++winding;
      } else if (yi <= y && (double)(xi - xj) * (y - yj) -
                                (double)(x - xj) * (yi - yj) < 0) {
        --winding;
      }
    }
    return o->rg_mode == 2 ? winding != 0 : inside;  // WINDING / ALTERNATE
  }
  return true;  // rectangle: bounds test above is the whole shape
}

void rg_set_rect(gdi_obj* o, i32 l, i32 t, i32 r, i32 b) {
  o->rg_l = l; o->rg_t = t; o->rg_r = r; o->rg_b = b;
  o->rg_kind = 0; o->rg_n = 0; o->rg_mode = 1;
}

// Flattened outline points for clip/fill of a shaped region.
void rg_outline(const gdi_obj* o, std::vector<i32>* xy) {
  xy->clear();
  if (o->rg_kind == 2 && o->rg_n >= 3) {
    for (i32 i = 0; i < o->rg_n; ++i) {
      xy->push_back(o->rg_pts[i * 2]);
      xy->push_back(o->rg_pts[i * 2 + 1]);
    }
    return;
  }
  if (o->rg_kind == 1) {
    const double cx = ((double)o->rg_l + (double)o->rg_r) / 2.0;
    const double cy = ((double)o->rg_t + (double)o->rg_b) / 2.0;
    const double rx = ((double)o->rg_r - (double)o->rg_l) / 2.0;
    const double ry = ((double)o->rg_b - (double)o->rg_t) / 2.0;
    const int steps = 72;
    for (int i = 0; i < steps; ++i) {
      const double a = 6.283185307179586 * (double)i / (double)steps;
      xy->push_back((i32)(cx + rx * cos(a)));
      xy->push_back((i32)(cy + ry * sin(a)));
    }
    return;
  }
  const i32 rect[8] = {o->rg_l, o->rg_t, o->rg_r, o->rg_t,
                       o->rg_r, o->rg_b, o->rg_l, o->rg_b};
  xy->assign(rect, rect + 8);
}

// ---- per-DC selection ----------------------------------------------------
// Real GDI keeps one current pen, brush, font, bitmap and palette per DC.
// The user32 DC record only carries a single "selected" slot, so a UI that
// selected a brush to fill a control erased the selected font and every later
// TextOut would measure with brush metrics. Keep the real per-type selection
// here and mirror the most recent one into the DC record for compatibility.
constexpr u32 STOCK_PEN_BLACK = 0x80000017u;
constexpr u32 STOCK_BRUSH_WHITE = 0x80000010u;
constexpr u32 STOCK_FONT_SYSTEM = 0x8000001Eu;

struct dc_selection {
  void* hdc;
  void* pen;
  void* brush;
  void* font;
  void* bitmap;
  void* palette;
  i32 cur_x, cur_y;    // current position (MoveToEx/LineTo)
  i32 vp_x, vp_y;      // viewport origin (SetViewportOrgEx), added to drawing
  i32 win_x, win_y;    // window origin (SetWindowOrgEx)
  i32 vp_ext_x, vp_ext_y;    // viewport extents (0 = default 1)
  i32 win_ext_x, win_ext_y;  // window extents (0 = default 1)
  i32 map_mode;        // SetMapMode (0 = default MM_TEXT)
  u32 rop2;            // SetROP2 (0 = default R2_COPYPEN)
  u32 layout;          // SetLayout flags
  u32 brush_color;     // SetDCBrushColor, for the DC_BRUSH stock object
  u32 pen_color;       // SetDCPenColor
  bool used;
};
constexpr int GDI_MAX_DC_STATE = 32;
dc_selection g_sel[GDI_MAX_DC_STATE];
std::mutex g_sel_mu;

dc_selection* dc_sel(void* hdc, bool create) {
  if (!hdc) return nullptr;
  for (int i = 0; i < GDI_MAX_DC_STATE; ++i)
    if (g_sel[i].used && g_sel[i].hdc == hdc) return &g_sel[i];
  if (!create) return nullptr;
  for (int i = 0; i < GDI_MAX_DC_STATE; ++i) {
    if (!g_sel[i].used) {
      memset(&g_sel[i], 0, sizeof(g_sel[i]));
      g_sel[i].used = true;
      g_sel[i].hdc = hdc;
      g_sel[i].pen = (void*)(uintptr_t)STOCK_PEN_BLACK;
      g_sel[i].brush = (void*)(uintptr_t)STOCK_BRUSH_WHITE;
      g_sel[i].font = (void*)(uintptr_t)STOCK_FONT_SYSTEM;
      g_sel[i].palette = (void*)(uintptr_t)0x8000001Fu;  // DEFAULT_PALETTE
      // Real GDI hands a fresh memory DC a 1x1 monochrome bitmap, so
      // SelectObject(bitmap) has a non-NULL previous object.
      g_sel[i].bitmap = (void*)(uintptr_t)0x80000026u;
      g_sel[i].brush_color = 0x00FFFFFFu;
      g_sel[i].pen_color = 0x00000000u;
      return &g_sel[i];
    }
  }
  // Table full: recycle slot 0 with a named line rather than a wrong answer.
  log_line("gdi32: DC selection table full -> recycled slot 0");
  memset(&g_sel[0], 0, sizeof(g_sel[0]));
  g_sel[0].used = true;
  g_sel[0].hdc = hdc;
  g_sel[0].pen = (void*)(uintptr_t)STOCK_PEN_BLACK;
  g_sel[0].brush = (void*)(uintptr_t)STOCK_BRUSH_WHITE;
  g_sel[0].font = (void*)(uintptr_t)STOCK_FONT_SYSTEM;
  g_sel[0].palette = (void*)(uintptr_t)0x8000001Fu;  // DEFAULT_PALETTE
  g_sel[0].bitmap = (void*)(uintptr_t)0x80000026u;
  g_sel[0].brush_color = 0x00FFFFFFu;
  return &g_sel[0];
}

void dc_sel_forget(void* hdc) {
  for (int i = 0; i < GDI_MAX_DC_STATE; ++i)
    if (g_sel[i].used && g_sel[i].hdc == hdc) g_sel[i].used = false;
}

// Colour of an object handle (brush/pen), with the stock defaults.
u32 obj_color(void* hobj, u32 fallback) {
  const u32 h = (u32)(uintptr_t)hobj;
  switch (h) {
    case 0x80000010u: return 0x00FFFFFFu;  // WHITE_BRUSH / WHITE_PEN
    case 0x80000011u: return 0x00C0C0C0u;  // LTGRAY_BRUSH
    case 0x80000012u: return 0x00808080u;  // GRAY_BRUSH
    case 0x80000013u: return 0x00404040u;  // DKGRAY_BRUSH
    case 0x80000014u: return 0x00000000u;  // BLACK_BRUSH
    case 0x80000005u: return fallback;     // NULL_BRUSH: caller skips the fill
    case 0x80000006u: return 0x00FFFFFFu;  // WHITE_PEN
    case 0x80000017u: return 0x00000000u;  // BLACK_PEN
    default: break;
  }
  gdi_obj* o = obj_by_handle(h);
  return o ? o->color : fallback;
}


// ---- path recording ------------------------------------------------------
// BeginPath/EndPath record geometry instead of painting it; FillPath,
// StrokePath and SelectClipPath replay it. GDI also records the shape entry
// points (Rectangle/Ellipse/RoundRect/Polygon/Arc) into an open path, which is
// how applications build rounded and elliptical clip regions.
constexpr u8 PATH_START = 2;  // vertex begins a subpath (PT_MOVETO)
constexpr u8 PATH_CLOSE = 1;  // vertex closes its subpath (PT_CLOSEFIGURE)
constexpr int GDI_MAX_PATHS = 32;

struct path_vertex {
  i32 x, y;
  u8 flags;
};

struct path_rec {
  void* hdc;
  bool used;
  bool open;      // between BeginPath and EndPath
  bool closed;    // EndPath succeeded: the path is replayable
  int fill_mode;  // 1 = ALTERNATE (default), 2 = WINDING
  i32 cur_x, cur_y;
  std::vector<path_vertex> v;
};
path_rec g_paths[GDI_MAX_PATHS];
std::mutex g_path_mu;

path_rec* path_find(void* hdc, bool create) {
  if (!hdc) return nullptr;
  std::lock_guard<std::mutex> lk(g_path_mu);
  for (int i = 0; i < GDI_MAX_PATHS; ++i)
    if (g_paths[i].used && g_paths[i].hdc == hdc) return &g_paths[i];
  if (!create) return nullptr;
  int slot = -1;
  for (int i = 0; i < GDI_MAX_PATHS; ++i)
    if (!g_paths[i].used) { slot = i; break; }
  if (slot < 0) {
    log_line("gdi32: path table full -> recycled slot 0");
    slot = 0;
  }
  path_rec* p = &g_paths[slot];
  p->used = true;
  p->hdc = hdc;
  p->open = false;
  p->closed = false;
  p->fill_mode = 1;
  p->cur_x = 0;
  p->cur_y = 0;
  p->v.clear();
  return p;
}

bool path_recording(void* hdc) {
  path_rec* p = path_find(hdc, false);
  return p && p->open;
}

void path_start(path_rec* p, i32 x, i32 y) {
  if (!p || !p->open) return;
  path_vertex v;
  v.x = x;
  v.y = y;
  v.flags = PATH_START;
  p->v.push_back(v);
  p->cur_x = x;
  p->cur_y = y;
}

void path_to(path_rec* p, i32 x, i32 y) {
  if (!p || !p->open) return;
  if (p->v.empty()) {  // GDI starts an implicit subpath here
    path_start(p, x, y);
    return;
  }
  path_vertex v;
  v.x = x;
  v.y = y;
  v.flags = 0;
  p->v.push_back(v);
  p->cur_x = x;
  p->cur_y = y;
}

void path_close(path_rec* p) {
  if (!p || !p->open || p->v.empty()) return;
  p->v.back().flags |= PATH_CLOSE;
}

void path_record_rect(path_rec* p, i32 l, i32 t, i32 r, i32 b) {
  path_start(p, l, t);
  path_to(p, r, t);
  path_to(p, r, b);
  path_to(p, l, b);
  path_close(p);
}

// Ellipses are recorded as flattened polygons: the raster surface has no
// curve machinery, and filling/stroking the flattened outline is what the
// pixels would look like anyway at these sizes.
void path_record_ellipse(path_rec* p, i32 l, i32 t, i32 r, i32 b) {
  const float cx = ((float)l + (float)r) / 2.0f;
  const float cy = ((float)t + (float)b) / 2.0f;
  const float rx = ((float)r - (float)l) / 2.0f;
  const float ry = ((float)b - (float)t) / 2.0f;
  if (rx <= 0.0f || ry <= 0.0f) return;
  const float rad = rx > ry ? rx : ry;
  int steps = (int)(rad * 2.0f) + 16;
  if (steps < 16) steps = 16;
  if (steps > 720) steps = 720;
  for (int i = 0; i <= steps; ++i) {
    const float ang = 6.28318530718f * (float)i / (float)steps;
    const i32 x = (i32)(cx + rx * cosf(ang));
    const i32 y = (i32)(cy + ry * sinf(ang));
    if (i == 0) path_start(p, x, y);
    else path_to(p, x, y);
  }
  path_close(p);
}

// mode 0 = arc, 1 = pie (through the centre), 2 = chord.
void path_record_arc(path_rec* p, i32 l, i32 t, i32 r, i32 b, i32 sx, i32 sy,
                     i32 ex, i32 ey, int mode) {
  const float cx = ((float)l + (float)r) / 2.0f;
  const float cy = ((float)t + (float)b) / 2.0f;
  const float rx = ((float)r - (float)l) / 2.0f;
  const float ry = ((float)b - (float)t) / 2.0f;
  if (rx <= 0.0f || ry <= 0.0f) return;
  constexpr float kPi = 3.14159265358979f;
  const float a0 = atan2f(((float)sy - cy) / ry, ((float)sx - cx) / rx);
  const float a1 = atan2f(((float)ey - cy) / ry, ((float)ex - cx) / rx);
  float sweep = a1 - a0;
  while (sweep <= 0.0f) sweep += 2.0f * kPi;
  const int steps = (int)((rx > ry ? rx : ry) * 4.0f) + 8;
  for (int i = 0; i <= steps; ++i) {
    const float ang = a0 + sweep * (float)i / (float)steps;
    const i32 x = (i32)(cx + rx * cosf(ang));
    const i32 y = (i32)(cy + ry * sinf(ang));
    if (i == 0) path_start(p, x, y);
    else path_to(p, x, y);
  }
  if (mode == 1) {
    path_to(p, (i32)cx, (i32)cy);
    path_close(p);
  } else if (mode == 2) {
    path_close(p);
  }
}

// Flat sides plus four elliptical corner arcs (ew x eh corner ellipse).
void path_record_round_rect(path_rec* p, i32 l, i32 t, i32 r, i32 b, i32 ew,
                            i32 eh) {
  if (r < l) { const i32 tmp = l; l = r; r = tmp; }
  if (b < t) { const i32 tmp = t; t = b; b = tmp; }
  const float rx = (float)(ew > 0 ? ew : 1) / 2.0f;
  const float ry = (float)(eh > 0 ? eh : 1) / 2.0f;
  if (rx * 2.0f > (float)(r - l)) return;  // degenerate: keep the caller's pixels
  if (ry * 2.0f > (float)(b - t)) return;
  constexpr float kPi = 3.14159265358979f;
  auto corner = [&](float ccx, float ccy, float a0, float a1, bool first) {
    const int steps = 12;
    for (int i = 0; i <= steps; ++i) {
      const float ang = a0 + (a1 - a0) * (float)i / (float)steps;
      const i32 x = (i32)(ccx + rx * cosf(ang));
      const i32 y = (i32)(ccy + ry * sinf(ang));
      if (first && i == 0) path_start(p, x, y);
      else path_to(p, x, y);
    }
  };
  const float crx = (float)r - rx, clx = (float)l + rx;
  const float cby = (float)b - ry, cty = (float)t + ry;
  corner(crx, cty, -kPi / 2.0f, 0.0f, true);   // top-right
  corner(crx, cby, 0.0f, kPi / 2.0f, false);   // bottom-right
  corner(clx, cby, kPi / 2.0f, kPi, false);    // bottom-left
  corner(clx, cty, kPi, kPi * 1.5f, false);    // top-left
  path_close(p);
}
} // namespace

extern "C" {

// Called from the DC release path (bridge_user32.cpp) so a released DC drops
// its selection, saved states and raster surface instead of leaking them.
void trt_gdi_forget_dc(void* hdc) {
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_sel_forget(hdc);
  }
  {
    std::lock_guard<std::mutex> lk(g_path_mu);
    for (int i = 0; i < GDI_MAX_PATHS; ++i) {
      if (g_paths[i].used && g_paths[i].hdc == hdc) {
        g_paths[i].v.clear();
        g_paths[i].used = false;
        g_paths[i].open = false;
        g_paths[i].closed = false;
      }
    }
  }
  dc_saved_forget(hdc);
  trt_raster::release(hdc);
}

void trt_gdi_surface_hint(void* hdc, i32 w, i32 h) {
  trt_raster::get(hdc, w, h);
}

u32 trt_gdi_brush_color(void* hbrush) {
  // NULL_BRUSH/stock colours resolve through obj_color; an unknown handle
  // paints nothing visible, so it falls back to white rather than black.
  return obj_color(hbrush, 0x00FFFFFFu);
}

void trt_gdi_forget_draw_state(void* hdc) {
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_sel_forget(hdc);
  }
  dc_saved_forget(hdc);
  const i32 w = trt_raster::width(hdc);
  const i32 h = trt_raster::height(hdc);
  if (w > 0 && h > 0) trt_raster::set_clip(hdc, 0, 0, w, h);
}

// ---- objects ----

void* TRT_GUEST_ABI trt_CreateFontIndirectW(const void* logfont) {
  if (!logfont) {
    log_line("gdi32: CreateFontIndirectW(NULL) -> NULL");
    return nullptr;
  }
  const u8* lf = (const u8*)logfont;
  const i32 height = (i32)((u32)lf[0] | ((u32)lf[1] << 8) | ((u32)lf[2] << 16) |
                           ((u32)lf[3] << 24));
  const int slot = obj_alloc(TRT_GDI_OBJ_FONT);
  if (slot < 0) {
    log_line("gdi32: object table full -> NULL");
    return nullptr;
  }
  g_objs[slot].size = LF_BYTES;
  memcpy(g_objs[slot].data, lf, LF_BYTES);
  void* h = make_handle(slot);
  char line[128];
  snprintf(line, sizeof(line),
           "gdi32: CreateFontIndirectW h=%p lfHeight=%d -> font object", h,
           height);
  log_line(line);
  return h;
}

void* TRT_GUEST_ABI trt_CreateFontIndirectA(const void* logfont) {
  if (!logfont) return nullptr;
  u8 lfw[LF_BYTES] = {};
  memcpy(lfw, logfont, 28);
  const char* face = (const char*)logfont + 28;
  u16* wface = (u16*)(lfw + 28);
  for (int i = 0; i < 31 && face[i]; ++i) wface[i] = (u16)(u8)face[i];
  return trt_CreateFontIndirectW(lfw);
}

void* TRT_GUEST_ABI trt_CreateFontW(int cHeight, int cWidth, int cEscapement,
                                    int cOrientation, int cWeight, u32 bItalic,
                                    u32 bUnderline, u32 bStrikeOut,
                                    u32 iCharSet, u32 iOutPrecision,
                                    u32 iClipPrecision, u32 iQuality,
                                    u32 iPitchAndFamily, const u16* pszFaceName) {
  (void)bItalic; (void)bUnderline; (void)bStrikeOut; (void)iCharSet;
  (void)iOutPrecision; (void)iClipPrecision; (void)iQuality;
  (void)iPitchAndFamily; (void)pszFaceName;
  u8 lfw[LF_BYTES] = {};
  *(i32*)(lfw + 0) = cHeight;
  *(i32*)(lfw + 4) = cWidth;
  *(i32*)(lfw + 8) = cEscapement;
  *(i32*)(lfw + 12) = cOrientation;
  *(i32*)(lfw + 16) = cWeight;
  return trt_CreateFontIndirectW(lfw);
}

void* TRT_GUEST_ABI trt_CreateFontA(int cHeight, int cWidth, int cEscapement,
                                    int cOrientation, int cWeight, u32 bItalic,
                                    u32 bUnderline, u32 bStrikeOut,
                                    u32 iCharSet, u32 iOutPrecision,
                                    u32 iClipPrecision, u32 iQuality,
                                    u32 iPitchAndFamily, const char* pszFaceName) {
  (void)pszFaceName;
  return trt_CreateFontW(cHeight, cWidth, cEscapement, cOrientation, cWeight,
                         bItalic, bUnderline, bStrikeOut, iCharSet,
                         iOutPrecision, iClipPrecision, iQuality,
                         iPitchAndFamily, nullptr);
}

void* TRT_GUEST_ABI trt_CreateSolidBrush(u32 color) {
  const int slot = obj_alloc(TRT_GDI_OBJ_BRUSH);
  if (slot < 0) return nullptr;
  g_objs[slot].color = color;
  return make_handle(slot);
}

void* TRT_GUEST_ABI trt_CreateBrushIndirect(const void* plbrush) {
  if (!plbrush) {
    log_line("gdi32: CreateBrushIndirect(NULL) -> NULL");
    return nullptr;
  }
  // LOGBRUSH { UINT lbStyle; COLORREF lbColor; ULONG_PTR lbHatch; }
  const u32* b = (const u32*)plbrush;
  if (b[0] == 1) return (void*)(uintptr_t)0x80000005u;  // BS_NULL stock
  if (b[0] != 0) {  // BS_HATCHED / BS_PATTERN / BS_DIBPATTERN...
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: CreateBrushIndirect(style %u) -> NULL (only BS_SOLID "
             "brushes implemented)", b[0]);
    log_line(line);
    return nullptr;
  }
  return trt_CreateSolidBrush(b[1]);
}
void* TRT_GUEST_ABI trt_CreatePatternBrush(void* hbm) {
  // The raster fills through a single brush colour; there is no pattern
  // tile in the fill path. A black solid brush would paint the wrong
  // pixels while claiming success, so this fails named instead.
  char line[128];
  snprintf(line, sizeof(line),
           "gdi32: CreatePatternBrush(hbm=%p) -> NULL (pattern brush "
           "fills not implemented)", hbm);
  log_line(line);
  return nullptr;
}
void* TRT_GUEST_ABI trt_CreateDIBPatternBrushPt(const void* lpPackedDIB, u32 iUsage) {
  (void)iUsage;
  char line[144];
  snprintf(line, sizeof(line),
           "gdi32: CreateDIBPatternBrushPt(dib=%p) -> NULL (pattern brush "
           "fills not implemented)", lpPackedDIB);
  log_line(line);
  return nullptr;
}

void* TRT_GUEST_ABI trt_CreatePen(int iStyle, int cWidth, u32 color) {
  const int slot = obj_alloc(TRT_GDI_OBJ_PEN);
  if (slot < 0) return nullptr;
  g_objs[slot].color = color;
  g_objs[slot].pen_style = (u32)iStyle;
  g_objs[slot].pen_width = cWidth > 0 ? cWidth : 1;
  return make_handle(slot);
}
void* TRT_GUEST_ABI trt_CreatePenIndirect(const void* plpen) {
  if (!plpen) {
    log_line("gdi32: CreatePenIndirect(NULL) -> NULL");
    return nullptr;
  }
  // LOGPEN { UINT lopnStyle; POINT lopnWidth; COLORREF lopnColor; }
  const u32* p = (const u32*)plpen;
  return trt_CreatePen((int)p[0], (int)p[1], p[3]);
}
void* TRT_GUEST_ABI trt_ExtCreatePen(u32 iPenStyle, u32 cWidth,
                                     const void* plbrush, u32 cStyle,
                                     const u32* pstyle) {
  (void)cStyle; (void)pstyle;
  if (!plbrush) {
    log_line("gdi32: ExtCreatePen(NULL brush) -> NULL");
    return nullptr;
  }
  // LOGBRUSH { UINT lbStyle; COLORREF lbColor; ULONG_PTR lbHatch; }
  // Only solid pens have a colour to carry; a hatch or pattern pen would
  // paint solid here, so name that instead.
  const u32* b = (const u32*)plbrush;
  if (b[0] != 0) {  // BS_SOLID
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: ExtCreatePen(brush style %u) -> NULL (only BS_SOLID "
             "pens implemented)", b[0]);
    log_line(line);
    return nullptr;
  }
  void* h = trt_CreatePen((int)(iPenStyle & 0xFFu), (int)cWidth, b[1]);
  if (h) {
    gdi_obj* o = obj_by_handle((u32)(uintptr_t)h);
    if (o) o->pen_style = iPenStyle;
  }
  return h;
}

void* TRT_GUEST_ABI trt_CreateRectRgn(i32 a, i32 b, i32 c, i32 d) {
  const int slot = obj_alloc(TRT_GDI_OBJ_REGION);
  if (slot < 0) return nullptr;
  g_objs[slot].rg_l = a;
  g_objs[slot].rg_t = b;
  g_objs[slot].rg_r = c;
  g_objs[slot].rg_b = d;
  return make_handle(slot);
}
void* TRT_GUEST_ABI trt_CreateRectRgnIndirect(const void* lprect) {
  if (!lprect) return trt_CreateRectRgn(0, 0, 0, 0);
  const i32* r = (const i32*)lprect;
  return trt_CreateRectRgn(r[0], r[1], r[2], r[3]);
}
void* TRT_GUEST_ABI trt_CreatePolygonRgn(const void* pptl, int cPoint, int iMode) {
  if (!pptl || cPoint < 3 || (iMode != 1 && iMode != 2)) {
    log_line("gdi32: CreatePolygonRgn -> NULL (bad points or fill mode)");
    return nullptr;
  }
  if (cPoint > 128) {
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: CreatePolygonRgn(%d points) -> NULL (region model "
             "holds 128 vertices)", cPoint);
    log_line(line);
    return nullptr;
  }
  const i32* pts = (const i32*)pptl;
  const int slot = obj_alloc(TRT_GDI_OBJ_REGION);
  if (slot < 0) return nullptr;
  gdi_obj* o = &g_objs[slot];
  i32 l = pts[0], r = pts[0], t = pts[1], b = pts[1];
  for (int i = 0; i < cPoint; ++i) {
    o->rg_pts[i * 2] = pts[i * 2];
    o->rg_pts[i * 2 + 1] = pts[i * 2 + 1];
    if (pts[i * 2] < l) l = pts[i * 2];
    if (pts[i * 2] > r) r = pts[i * 2];
    if (pts[i * 2 + 1] < t) t = pts[i * 2 + 1];
    if (pts[i * 2 + 1] > b) b = pts[i * 2 + 1];
  }
  o->rg_l = l; o->rg_t = t; o->rg_r = r; o->rg_b = b;
  o->rg_kind = 2;
  o->rg_mode = iMode;
  o->rg_n = cPoint;
  return make_handle(slot);
}
void* TRT_GUEST_ABI trt_CreateEllipticRgn(int x1, int y1, int x2, int y2) {
  const int slot = obj_alloc(TRT_GDI_OBJ_REGION);
  if (slot < 0) return nullptr;
  gdi_obj* o = &g_objs[slot];
  o->rg_l = x1 < x2 ? x1 : x2;
  o->rg_r = x1 < x2 ? x2 : x1;
  o->rg_t = y1 < y2 ? y1 : y2;
  o->rg_b = y1 < y2 ? y2 : y1;
  o->rg_kind = 1;
  o->rg_mode = 1;
  o->rg_n = 0;
  return make_handle(slot);
}
void* TRT_GUEST_ABI trt_CreateEllipticRgnIndirect(const void* lprect) {
  if (!lprect) {
    log_line("gdi32: CreateEllipticRgnIndirect(NULL) -> NULL");
    return nullptr;
  }
  const i32* r = (const i32*)lprect;
  return trt_CreateEllipticRgn(r[0], r[1], r[2], r[3]);
}
int TRT_GUEST_ABI trt_CombineRgn(void* hrgnDst, void* hrgnSrc1, void* hrgnSrc2, int iMode) {
  gdi_obj* dst = obj_by_handle((u32)(uintptr_t)hrgnDst);
  gdi_obj* s1 = obj_by_handle((u32)(uintptr_t)hrgnSrc1);
  gdi_obj* s2 = obj_by_handle((u32)(uintptr_t)hrgnSrc2);
  if (!dst || dst->type != TRT_GDI_OBJ_REGION || !s1 || s1->type != TRT_GDI_OBJ_REGION) {
    log_line("gdi32: CombineRgn(bad handle) -> ERROR");
    return 0;
  }
  if (iMode == 5) { // RGN_COPY
    dst->rg_l = s1->rg_l; dst->rg_t = s1->rg_t;
    dst->rg_r = s1->rg_r; dst->rg_b = s1->rg_b;
    dst->rg_kind = s1->rg_kind; dst->rg_mode = s1->rg_mode;
    dst->rg_n = s1->rg_n;
    memcpy(dst->rg_pts, s1->rg_pts, sizeof(dst->rg_pts));
  } else if (iMode == 3 || s1->rg_kind != 0 ||
             (s2 && s2->rg_kind != 0)) {
    // The region model holds one shape; a complex boolean result cannot
    // be represented, and a bounding box would claim pixels the result
    // does not contain. ERROR is the honest answer.
    char line[144];
    snprintf(line, sizeof(line),
             "gdi32: CombineRgn(mode %d) -> ERROR (complex region result "
             "not representable)", iMode);
    log_line(line);
    return 0;
  } else if (iMode == 1) { // RGN_AND
    if (!s2 || s2->type != TRT_GDI_OBJ_REGION) return 0;
    dst->rg_l = (s1->rg_l > s2->rg_l) ? s1->rg_l : s2->rg_l;
    dst->rg_t = (s1->rg_t > s2->rg_t) ? s1->rg_t : s2->rg_t;
    dst->rg_r = (s1->rg_r < s2->rg_r) ? s1->rg_r : s2->rg_r;
    dst->rg_b = (s1->rg_b < s2->rg_b) ? s1->rg_b : s2->rg_b;
  } else if (iMode == 2) { // RGN_OR
    if (!s2 || s2->type != TRT_GDI_OBJ_REGION) return 0;
    dst->rg_l = (s1->rg_l < s2->rg_l) ? s1->rg_l : s2->rg_l;
    dst->rg_t = (s1->rg_t < s2->rg_t) ? s1->rg_t : s2->rg_t;
    dst->rg_r = (s1->rg_r > s2->rg_r) ? s1->rg_r : s2->rg_r;
    dst->rg_b = (s1->rg_b > s2->rg_b) ? s1->rg_b : s2->rg_b;
  } else if (iMode == 4) { // RGN_DIFF (s1 - s2)
    if (!s2 || s2->type != TRT_GDI_OBJ_REGION) return 0;
    if (s2->rg_l <= s1->rg_l && s2->rg_t <= s1->rg_t &&
        s2->rg_r >= s1->rg_r && s2->rg_b >= s1->rg_b) {
      dst->rg_l = dst->rg_t = dst->rg_r = dst->rg_b = 0;
    } else {
      dst->rg_l = s1->rg_l; dst->rg_t = s1->rg_t;
      dst->rg_r = s1->rg_r; dst->rg_b = s1->rg_b;
    }
  }
  if (dst->rg_r <= dst->rg_l || dst->rg_b <= dst->rg_t) return 1; // NULLREGION
  return dst->rg_kind == 0 ? 2 : 3;  // SIMPLEREGION / COMPLEXREGION
}
int TRT_GUEST_ABI trt_OffsetRgn(void* hrgn, int x, int y) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) {
    log_line("gdi32: OffsetRgn(bad handle) -> ERROR");
    return 0;
  }
  o->rg_l += x; o->rg_r += x;
  o->rg_t += y; o->rg_b += y;
  for (i32 i = 0; i < o->rg_n; ++i) {
    o->rg_pts[i * 2] += x;
    o->rg_pts[i * 2 + 1] += y;
  }
  if (o->rg_r <= o->rg_l || o->rg_b <= o->rg_t) return 1;  // NULLREGION
  return o->rg_kind == 0 ? 2 : 3;  // SIMPLE / COMPLEX
}
int TRT_GUEST_ABI trt_PtInRegion(void* hrgn, int x, int y) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) {
    log_line("gdi32: PtInRegion(bad handle) -> 0");
    return 0;
  }
  return rg_contains(o, x, y) ? 1 : 0;
}
int TRT_GUEST_ABI trt_RectInRegion(void* hrgn, const void* lprect) {
  if (!lprect) return 0;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) {
    log_line("gdi32: RectInRegion(bad handle) -> 0");
    return 0;
  }
  if (o->rg_r <= o->rg_l || o->rg_b <= o->rg_t) return 0;
  const i32* r = (const i32*)lprect;
  i32 rl = r[0], rt = r[1], rr = r[2], rb = r[3];
  if (rr <= rl || rb <= rt) return 0;
  i32 il = (rl > o->rg_l) ? rl : o->rg_l;
  i32 it = (rt > o->rg_t) ? rt : o->rg_t;
  i32 ir = (rr < o->rg_r) ? rr : o->rg_r;
  i32 ib = (rb < o->rg_b) ? rb : o->rg_b;
  if (ir <= il || ib <= it) return 0;
  if (o->rg_kind == 0) return 1;
  // Shaped region: the rect must share a pixel with the shape, not just
  // with its bounding box (an ellipse corner rect shares none). Sample
  // the overlap border/centre, then scan it when it is small enough.
  const i32 probes[5][2] = {{il, it}, {ir - 1, it}, {il, ib - 1},
                            {ir - 1, ib - 1}, {(il + ir) / 2, (it + ib) / 2}};
  for (auto& p : probes)
    if (rg_contains(o, p[0], p[1])) return 1;
  if ((i64)(ir - il) * (i64)(ib - it) > 262144) return 1;  // large: bounds hit
  for (i32 y = it; y < ib; ++y)
    for (i32 x = il; x < ir; ++x)
      if (rg_contains(o, x, y)) return 1;
  return 0;
}
int TRT_GUEST_ABI trt_GetRgnBox(void* hrgn, void* lprc) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) {
    log_line("gdi32: GetRgnBox(bad handle) -> ERROR");
    return 0;
  }
  if (lprc) {
    i32* r = (i32*)lprc;
    r[0] = o->rg_l; r[1] = o->rg_t; r[2] = o->rg_r; r[3] = o->rg_b;
  }
  if (o->rg_r <= o->rg_l || o->rg_b <= o->rg_t) return 1;  // NULLREGION
  return o->rg_kind == 0 ? 2 : 3;  // SIMPLEREGION / COMPLEXREGION
}

void* TRT_GUEST_ABI trt_GetStockObject(i32 obj) {
  switch (obj) {
    case 0:  return (void*)(uintptr_t)0x80000010u;  // WHITE_BRUSH
    case 1:  return (void*)(uintptr_t)0x80000011u;  // LTGRAY_BRUSH
    case 2:  return (void*)(uintptr_t)0x80000012u;  // GRAY_BRUSH
    case 3:  return (void*)(uintptr_t)0x80000013u;  // DKGRAY_BRUSH
    case 4:  return (void*)(uintptr_t)0x80000014u;  // BLACK_BRUSH
    case 5:  return (void*)(uintptr_t)0x80000005u;  // NULL_BRUSH
    case 6:  return (void*)(uintptr_t)0x80000006u;  // WHITE_PEN
    case 7:  return (void*)(uintptr_t)0x80000017u;  // BLACK_PEN
    case 8:  return (void*)(uintptr_t)0x80000018u;  // NULL_PEN
    case 10: return (void*)(uintptr_t)0x80000019u;  // OEM_FIXED_FONT
    case 11: return (void*)(uintptr_t)0x8000001Bu;  // ANSI_FIXED_FONT
    case 12: return (void*)(uintptr_t)0x8000001Cu;  // ANSI_VAR_FONT
    case 13: return (void*)(uintptr_t)0x8000001Du;  // SYSTEM_FONT
    case 14: return (void*)(uintptr_t)0x8000001Eu;  // DEVICE_DEFAULT_FONT
    case 15: return (void*)(uintptr_t)0x8000001Fu;  // DEFAULT_PALETTE
    case 16: return (void*)(uintptr_t)0x80000020u;  // SYSTEM_FIXED_FONT
    case 17: return (void*)(uintptr_t)0x80000021u;  // DEFAULT_GUI_FONT
    case 18: return (void*)(uintptr_t)0x80000022u;  // DC_BRUSH
    case 19: return (void*)(uintptr_t)0x80000023u;  // DC_PEN
    default: {
      char line[96];
      snprintf(line, sizeof(line),
               "gdi32: GetStockObject(%d) unknown -> NULL", obj);
      log_line(line);
      return nullptr;
    }
  }
}

// ---- DCs & Bitmaps / DIBs ----

void* TRT_GUEST_ABI trt_CreateCompatibleDC(void* hdc) {
  (void)hdc;
  return trt_user32_dc_alloc();
}
namespace {
// The console has one display and no printer. DISPLAY (or an empty
// driver/device, which GDI treats as the display) is real; anything else
// (WINSPOOL, a printer name, a port) fails named instead of handing back
// a display DC that would silently swallow a print job.
bool display_name_a(const char* s) {
  if (!s || !*s) return true;
  const char* want = "DISPLAY";
  for (int i = 0; want[i]; ++i) {
    char c = s[i];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c != want[i]) return false;
  }
  return s[7] == 0;
}
bool display_name_w(const u16* s) {
  if (!s || !*s) return true;
  const char* want = "DISPLAY";
  for (int i = 0; want[i]; ++i) {
    u16 c = s[i];
    if (c >= 'a' && c <= 'z') c = (u16)(c - 'a' + 'A');
    if (c != (u16)want[i]) return false;
  }
  return s[7] == 0;
}
}  // namespace
void* TRT_GUEST_ABI trt_CreateDCW(const u16* pwszDriver, const u16* pwszDevice,
                                  const u16* pszPort, const void* pdm) {
  (void)pszPort; (void)pdm;
  if (!display_name_w(pwszDriver) ||
      (pwszDevice && *pwszDevice && !display_name_w(pwszDevice) &&
       !(pwszDevice[0] == '\\' && pwszDevice[1] == '\\'))) {
    log_line("gdi32: CreateDCW -> NULL (no printer/device DC on console; "
             "only DISPLAY exists)");
    return nullptr;
  }
  return trt_user32_dc_alloc();
}
void* TRT_GUEST_ABI trt_CreateDCA(const char* pszDriver, const char* pszDevice,
                                  const char* pszPort, const void* pdm) {
  (void)pszPort; (void)pdm;
  if (!display_name_a(pszDriver) ||
      (pszDevice && *pszDevice && !display_name_a(pszDevice) &&
       !(pszDevice[0] == '\\' && pszDevice[1] == '\\'))) {
    log_line("gdi32: CreateDCA -> NULL (no printer/device DC on console; "
             "only DISPLAY exists)");
    return nullptr;
  }
  return trt_user32_dc_alloc();
}
int TRT_GUEST_ABI trt_DeleteDC(void* hdc) {
  trt_gdi_forget_dc(hdc);
  return trt_user32_dc_release(hdc);
}
// ---- DC state stack ----------------------------------------------------
// SaveDC/RestoreDC used to log that nothing was saved while still returning
// success, so a dialog that set a font, painted, and restored got the wrong
// font on the next paint. This keeps a real per-DC stack of the selectable
// objects, text attributes, current position, viewport origin and clip.
struct dc_saved {
  void* hdc;
  void* pen;
  void* brush;
  void* font;
  i32 cur_x, cur_y, vp_x, vp_y, win_x, win_y;
  i32 vp_ext_x, vp_ext_y, win_ext_x, win_ext_y, map_mode;
  u32 rop2, layout;
  u32 brush_color, pen_color;
  trt_dc_text_state ts;
  i32 clip[4];
  bool has_clip;
  trt_raster::clip_state clip_st;  // bounds + mask (boolean/path clips)
  int level;
};
std::vector<dc_saved> g_saved;
std::mutex g_saved_mu;

void dc_saved_forget(void* hdc) {
  std::lock_guard<std::mutex> lk(g_saved_mu);
  for (size_t i = g_saved.size(); i-- > 0;)
    if (g_saved[i].hdc == hdc) g_saved.erase(g_saved.begin() + (long)i);
}

int TRT_GUEST_ABI trt_SaveDC(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: SaveDC -> 0 (not a user32 DC)");
    return 0;
  }
  dc_saved f{};
  f.hdc = hdc;
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_selection* s = dc_sel(hdc, true);
    if (!s) return 0;
    f.pen = s->pen;
    f.brush = s->brush;
    f.font = s->font;
    f.cur_x = s->cur_x;
    f.cur_y = s->cur_y;
    f.vp_x = s->vp_x;
    f.vp_y = s->vp_y;
    f.win_x = s->win_x;
    f.win_y = s->win_y;
    f.vp_ext_x = s->vp_ext_x;
    f.vp_ext_y = s->vp_ext_y;
    f.win_ext_x = s->win_ext_x;
    f.win_ext_y = s->win_ext_y;
    f.map_mode = s->map_mode;
    f.rop2 = s->rop2;
    f.layout = s->layout;
    f.brush_color = s->brush_color;
    f.pen_color = s->pen_color;
  }
  trt_dc_text_state ts;
  if (!dc_text_state(hdc, &ts)) return 0;
  f.ts = ts;
  f.has_clip = trt_raster::clip_box(hdc, &f.clip[0], &f.clip[1], &f.clip[2],
                                    &f.clip[3]);
  trt_raster::clip_snapshot(hdc, &f.clip_st);
  std::lock_guard<std::mutex> lk(g_saved_mu);
  int level = 1;
  for (const dc_saved& e : g_saved)
    if (e.hdc == hdc && e.level >= level) level = e.level + 1;
  f.level = level;
  g_saved.push_back(f);
  char line[96];
  snprintf(line, sizeof(line), "gdi32: SaveDC -> level %d", level);
  log_line(line);
  return level;
}

int TRT_GUEST_ABI trt_RestoreDC(void* hdc, int nSavedDC) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: RestoreDC -> FALSE (not a user32 DC)");
    return 0;
  }
  dc_saved f{};
  bool found = false;
  {
    std::lock_guard<std::mutex> lk(g_saved_mu);
    if (nSavedDC < 0) {  // most recent state for this DC
      for (size_t i = g_saved.size(); i-- > 0;) {
        if (g_saved[i].hdc == hdc) {
          f = g_saved[i];
          g_saved.erase(g_saved.begin() + (long)i);
          found = true;
          break;
        }
      }
    } else {
      for (size_t i = g_saved.size(); i-- > 0;) {
        if (g_saved[i].hdc == hdc && g_saved[i].level == nSavedDC) {
          f = g_saved[i];
          g_saved.erase(g_saved.begin() + (long)i, g_saved.end());
          found = true;
          break;
        }
      }
    }
  }
  if (!found) {
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: RestoreDC(%d) -> FALSE (no saved state at that level)",
             nSavedDC);
    log_line(line);
    return 0;
  }
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_selection* s = dc_sel(hdc, true);
    if (s) {
      s->pen = f.pen;
      s->brush = f.brush;
      s->font = f.font;
      s->cur_x = f.cur_x;
      s->cur_y = f.cur_y;
      s->vp_x = f.vp_x;
      s->vp_y = f.vp_y;
      s->win_x = f.win_x;
      s->win_y = f.win_y;
      s->vp_ext_x = f.vp_ext_x;
      s->vp_ext_y = f.vp_ext_y;
      s->win_ext_x = f.win_ext_x;
      s->win_ext_y = f.win_ext_y;
      s->map_mode = f.map_mode;
      s->rop2 = f.rop2;
      s->layout = f.layout;
      s->brush_color = f.brush_color;
      s->pen_color = f.pen_color;
    }
  }
  trt_user32_dc_set_text_state(hdc, &f.ts);
  if (f.clip_st.valid)
    trt_raster::clip_restore(hdc, f.clip_st);
  else if (f.has_clip)
    trt_raster::set_clip(hdc, f.clip[0], f.clip[1], f.clip[2], f.clip[3]);
  char line[96];
  snprintf(line, sizeof(line), "gdi32: RestoreDC(level %d) restored",
           f.level);
  log_line(line);
  return 1;
}

void* TRT_GUEST_ABI trt_CreateBitmap(int nWidth, int nHeight, u32 nPlanes,
                                     u32 nBitCount, const void* lpBits) {
  (void)nPlanes;
  const int slot = obj_alloc(TRT_GDI_OBJ_BITMAP);
  if (slot < 0) return nullptr;
  i32 w = nWidth > 0 ? nWidth : 1;
  // nHeight == INT_MIN: negating it as i32 is undefined.
  i32 h = nHeight < 0 ? (i32)std::min<long long>(-(long long)nHeight, 2147483647LL)
                      : (nHeight > 0 ? nHeight : 1);
  u16 bpp = (u16)(nBitCount ? nBitCount : 32);
  size_t stride = (((size_t)w * bpp + 31) / 32) * 4;
  size_t bytes = stride * (size_t)h;
  void* buf = calloc(1, bytes ? bytes : 4);
  if (buf && lpBits && bytes) memcpy(buf, lpBits, bytes);
  g_objs[slot].bm_w = w;
  g_objs[slot].bm_h = h;
  g_objs[slot].bm_bpp = bpp;
  g_objs[slot].bm_bits = buf;
  return make_handle(slot);
}

void* TRT_GUEST_ABI trt_CreateCompatibleBitmap(void* hdc, int cx, int cy) {
  (void)hdc;
  return trt_CreateBitmap(cx, cy, 1, 32, nullptr);
}

void* TRT_GUEST_ABI trt_CreateDIBSection(void* hdc, const void* pbmi,
                                         u32 usage, void** ppvBits,
                                         void* hSection, u32 offset) {
  (void)hdc; (void)usage; (void)hSection; (void)offset;
  i32 w = 64, h = 64;
  u16 bpp = 32;
  if (pbmi) {
    // BITMAPINFOHEADER: biSize(0), biWidth(4), biHeight(8), biPlanes(12), biBitCount(14)
    const u8* b = (const u8*)pbmi;
    w = *(const i32*)(b + 4);
    h = *(const i32*)(b + 8);
    bpp = *(const u16*)(b + 14);
    if (w <= 0) w = 1;
    if (h < 0) h = -h;
    if (h == 0) h = 1;
    if (bpp == 0) bpp = 32;
  }
  const int slot = obj_alloc(TRT_GDI_OBJ_BITMAP);
  if (slot < 0) {
    if (ppvBits) *ppvBits = nullptr;
    return nullptr;
  }
  size_t stride = (((size_t)w * bpp + 31) / 32) * 4;
  size_t bytes = stride * (size_t)h;
  void* buf = calloc(1, bytes ? bytes : 4);
  g_objs[slot].bm_w = w;
  g_objs[slot].bm_h = h;
  g_objs[slot].bm_bpp = bpp;
  g_objs[slot].bm_bits = buf;
  if (ppvBits) *ppvBits = buf;
  return make_handle(slot);
}

int TRT_GUEST_ABI trt_GetDIBits(void* hdc, void* hbm, u32 start, u32 cLines,
                                void* lpvBits, void* lpbmi, u32 usage) {
  (void)hdc; (void)start; (void)usage;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP) return 0;
  if (lpbmi) {
    u8* b = (u8*)lpbmi;
    *(i32*)(b + 4) = o->bm_w;
    *(i32*)(b + 8) = o->bm_h;
    *(u16*)(b + 12) = 1;
    *(u16*)(b + 14) = o->bm_bpp;
  }
  if (lpvBits && o->bm_bits && cLines > 0) {
    u32 lines = cLines < (u32)o->bm_h ? cLines : (u32)o->bm_h;
    size_t stride = (((size_t)o->bm_w * o->bm_bpp + 31) / 32) * 4;
    memcpy(lpvBits, o->bm_bits, stride * lines);
    return (int)lines;
  }
  return o->bm_h;
}

int TRT_GUEST_ABI trt_SetDIBits(void* hdc, void* hbm, u32 start, u32 cLines,
                                const void* lpBits, const void* lpbmi, u32 fuColorUse) {
  (void)hdc; (void)start; (void)lpbmi; (void)fuColorUse;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP || !lpBits || !o->bm_bits) return 0;
  u32 lines = cLines < (u32)o->bm_h ? cLines : (u32)o->bm_h;
  size_t stride = (((size_t)o->bm_w * o->bm_bpp + 31) / 32) * 4;
  memcpy(o->bm_bits, lpBits, stride * lines);
  return (int)lines;
}

int TRT_GUEST_ABI trt_SetDIBitsToDevice(void* hdc, int xDest, int yDest, u32 w,
                                        u32 h, int xSrc, int ySrc, u32 StartScan,
                                        u32 cLines, const void* lpvBits,
                                        const void* lpbmi, u32 ColorUse) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: SetDIBitsToDevice -> 0 (not a user32 DC)");
    return 0;
  }
  const i32 lines = h ? (i32)h : (i32)cLines;
  // StartScan is the first DIB scan line the call covers; fold it into the
  // source origin, which is what it means for a single-band blit like this.
  const i32 sy = ySrc + (i32)StartScan;
  if (!trt_raster::dib(hdc, xDest, yDest, (i32)w, lines, lpvBits, lpbmi,
                       ColorUse, xSrc, sy, (i32)w, lines, 0x00CC0020u)) {
    char line[176];
    snprintf(line, sizeof(line),
             "gdi32: SetDIBitsToDevice %ux%u @(%d,%d) -> 0 (DIB format "
             "not decoded: fail-visible)", w, h, xDest, yDest);
    log_line(line);
    return 0;
  }
  return (int)(cLines ? cLines : h);
}

int TRT_GUEST_ABI trt_StretchDIBits(void* hdc, int xDest, int yDest,
                                    int DestWidth, int DestHeight, int xSrc,
                                    int ySrc, int SrcWidth, int SrcHeight,
                                    const void* lpBits, const void* lpbmi,
                                    u32 iUsage, u32 rop) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: StretchDIBits -> 0 (not a user32 DC)");
    return 0;
  }
  if (!trt_raster::dib(hdc, xDest, yDest, DestWidth, DestHeight, lpBits, lpbmi,
                       iUsage, xSrc, ySrc, SrcWidth, SrcHeight, rop)) {
    char line[176];
    snprintf(line, sizeof(line),
             "gdi32: StretchDIBits %dx%d -> %dx%d @(%d,%d) -> 0 (DIB format "
             "or ROP 0x%x not decoded: fail-visible)",
             SrcWidth, SrcHeight, DestWidth, DestHeight, xDest, yDest, rop);
    log_line(line);
    return 0;
  }
  return SrcHeight;
}

// Current brush/pen colour for a DC (stock objects included). DC_BRUSH and
// DC_PEN resolve to the per-DC colour SetDCBrushColor/SetDCPenColor set.
static u32 dc_brush_color(void* hdc) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0x00FFFFFFu;
  if ((u32)(uintptr_t)s->brush == 0x80000022u) return s->brush_color;  // DC_BRUSH
  return obj_color(s->brush, s->brush_color);
}
static u32 dc_pen_color(void* hdc) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0x00000000u;
  if ((u32)(uintptr_t)s->pen == 0x80000023u) return s->pen_color;  // DC_PEN
  return obj_color(s->pen, s->pen_color);
}
static bool dc_brush_is_null(void* hdc) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  return s && (u32)(uintptr_t)s->brush == 0x80000005u;  // NULL_BRUSH
}
static bool dc_pen_is_null(void* hdc) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  return s && (u32)(uintptr_t)s->pen == 0x80000018u;  // NULL_PEN
}

int TRT_GUEST_ABI trt_BitBlt(void* hdc, int x, int y, int cx, int cy,
                             void* hdcSrc, int x1, int y1, u32 rop) {
  if (!trt_user32_dc_is_valid(hdc) || !trt_user32_dc_is_valid(hdcSrc)) {
    log_line("gdi32: BitBlt -> FALSE (destination or source is not a DC)");
    return 0;
  }
  if (!trt_raster::blit(hdc, x, y, cx, cy, hdcSrc, x1, y1, rop,
                        dc_brush_color(hdc))) {
    char line[144];
    snprintf(line, sizeof(line),
             "gdi32: BitBlt -> FALSE (ROP 0x%x not implemented by the "
             "raster surface)", rop);
    log_line(line);
    return 0;
  }
  char done[144];
  snprintf(done, sizeof(done),
           "gdi32: BitBlt %dx%d @(%d,%d) rop=0x%x (drawn)", cx, cy, x, y, rop);
  log_line(done);
  return 1;
}
int TRT_GUEST_ABI trt_StretchBlt(void* hdcDest, int xDest, int yDest, int wDest,
                                 int hDest, void* hdcSrc, int xSrc, int ySrc,
                                 int wSrc, int hSrc, u32 rop) {
  if (!trt_user32_dc_is_valid(hdcDest) || !trt_user32_dc_is_valid(hdcSrc)) {
    log_line("gdi32: StretchBlt -> FALSE (destination or source is not a DC)");
    return 0;
  }
  if (!trt_raster::stretch(hdcDest, xDest, yDest, wDest, hDest, hdcSrc, xSrc,
                           ySrc, wSrc, hSrc, rop, dc_brush_color(hdcDest))) {
    char line[160];
    snprintf(line, sizeof(line),
             "gdi32: StretchBlt -> FALSE (ROP 0x%x or a zero-size source "
             "not implemented by the raster surface)", rop);
    log_line(line);
    return 0;
  }
  char done[176];
  snprintf(done, sizeof(done),
           "gdi32: StretchBlt %dx%d -> %dx%d @(%d,%d) rop=0x%x (drawn)",
           wSrc, hSrc, wDest, hDest, xDest, yDest, rop);
  log_line(done);
  return 1;
}
// ---- stretch-blit mode (per-DC GDI state) ----
// Real GDI keeps a stretch mode per DC, defaulting to COLORONCOLOR (3).
// Games set HALFTONE before scaling a loading screen and read it back; an
// unresolved SetStretchBltMode is a LOAD-time import failure (measured on
// binkw32.dll), not a cosmetic gap. The mode is recorded — the blit itself
// already names itself as not drawn.
struct stretch_mode_rec {
  void* hdc;
  i32 mode;
};
constexpr int GDI_MAX_STRETCH_DCS = 32;
constexpr i32 GDI_STRETCH_DEFAULT = 3;  // COLORONCOLOR
stretch_mode_rec g_stretch[GDI_MAX_STRETCH_DCS];
std::mutex g_stretch_mu;

int TRT_GUEST_ABI trt_SetStretchBltMode(void* hdc, i32 mode) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: SetStretchBltMode -> 0 (not a user32 DC)");
    return 0;
  }
  if (mode < 1 || mode > 4) {  // BLACKONWHITE..HALFTONE
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: SetStretchBltMode mode=%d -> 0 (invalid mode, want 1..4)",
             mode);
    log_line(line);
    return 0;
  }
  std::lock_guard<std::mutex> lk(g_stretch_mu);
  for (int i = 0; i < GDI_MAX_STRETCH_DCS; ++i) {
    if (g_stretch[i].hdc == hdc) {
      const i32 prev = g_stretch[i].mode;
      g_stretch[i].mode = mode;
      return (int)prev;
    }
  }
  for (int i = 0; i < GDI_MAX_STRETCH_DCS; ++i) {
    if (!g_stretch[i].hdc) {
      g_stretch[i].hdc = hdc;
      g_stretch[i].mode = mode;
      return (int)GDI_STRETCH_DEFAULT;
    }
  }
  // table full: recycle slot 0 with a named line (never a silent wrong mode)
  g_stretch[0].hdc = hdc;
  g_stretch[0].mode = mode;
  log_line("gdi32: SetStretchBltMode DC table full -> recycled slot 0");
  return (int)GDI_STRETCH_DEFAULT;
}

i32 TRT_GUEST_ABI trt_GetStretchBltMode(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: GetStretchBltMode -> 0 (not a user32 DC)");
    return 0;
  }
  std::lock_guard<std::mutex> lk(g_stretch_mu);
  for (int i = 0; i < GDI_MAX_STRETCH_DCS; ++i)
    if (g_stretch[i].hdc == hdc) return g_stretch[i].mode;
  return GDI_STRETCH_DEFAULT;
}

int TRT_GUEST_ABI trt_PatBlt(void* hdc, int x, int y, int w, int h, u32 rop) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: PatBlt -> FALSE (not a user32 DC)");
    return 0;
  }
  switch (rop) {
    case 0x00F00021u:  // PATCOPY
      trt_raster::fill(hdc, x, y, x + w, y + h, dc_brush_color(hdc));
      return 1;
    case 0x00000042u:  // BLACKNESS
      trt_raster::fill(hdc, x, y, x + w, y + h, 0x00000000u);
      return 1;
    case 0x00FF0062u:  // WHITENESS
      trt_raster::fill(hdc, x, y, x + w, y + h, 0x00FFFFFFu);
      return 1;
    case 0x00550009u:  // DSTINVERT
      return trt_raster::blit(hdc, x, y, w, h, hdc, x, y, rop, 0) ? 1 : 0;
    case 0x005A0049u:  // PATINVERT
      return trt_raster::blit(hdc, x, y, w, h, hdc, x, y, rop,
                              dc_brush_color(hdc)) ? 1 : 0;
    default: {
      char line[144];
      snprintf(line, sizeof(line),
               "gdi32: PatBlt -> FALSE (ROP 0x%x not implemented by the "
               "raster surface)", rop);
      log_line(line);
      return 0;
    }
  }
}
u32 TRT_GUEST_ABI trt_GetPixel(void* hdc, int x, int y) {
  bool ok = false;
  const u32 c = trt_raster::get_pixel(hdc, x, y, &ok);
  if (!ok) {
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: GetPixel(%d,%d) -> CLR_INVALID (no surface or outside)",
             x, y);
    log_line(line);
    return 0xFFFFFFFFu;
  }
  return c;
}
u32 TRT_GUEST_ABI trt_SetPixel(void* hdc, int x, int y, u32 color) {
  if (!trt_raster::set_pixel(hdc, x, y, color)) {
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: SetPixel(%d,%d) -> CLR_INVALID (no surface or outside)",
             x, y);
    log_line(line);
    return 0xFFFFFFFFu;
  }
  return color;
}

// ---- DC-coupled ----

void* TRT_GUEST_ABI trt_SelectObject(void* hdc, void* hobj) {
  if (!trt_user32_dc_is_valid(hdc)) {
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: SelectObject(hdc=%p) not a user32 DC -> NULL", hdc);
    log_line(line);
    return nullptr;
  }
  const u32 h = (u32)(uintptr_t)hobj;
  const bool is_stock = (h & 0xFFFF0000u) == 0x80000000u;
  gdi_obj* o = is_stock ? nullptr : obj_by_handle(h);
  if (!is_stock && !o) {
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: SelectObject bad object handle 0x%x -> NULL", h);
    log_line(line);
    return nullptr;
  }
  // Object type: from the record, or from the stock ordinal. These are
  // the handles GetStockObject actually returns (0x80000010+ordinal for
  // most, 0x80000005/06/08 for NULL_BRUSH/WHITE_PEN/NULL_PEN).
  u32 type = o ? o->type : 0;
  if (!o) {
    const u32 ord = h & 0xFFFFu;
    switch (ord) {
      case 0x10u: case 0x11u: case 0x12u: case 0x13u: case 0x14u:  // *_BRUSH
      case 0x05u:  // NULL_BRUSH (HOLLOW_BRUSH)
      case 0x22u:  // DC_BRUSH
        type = TRT_GDI_OBJ_BRUSH;
        break;
      case 0x06u: case 0x17u: case 0x18u:  // WHITE/BLACK/NULL_PEN
      case 0x23u:  // DC_PEN
        type = TRT_GDI_OBJ_PEN;
        break;
      case 0x1Fu:  // DEFAULT_PALETTE
        type = TRT_GDI_OBJ_PALETTE;
        break;
      case 0x19u: case 0x1Bu: case 0x1Cu: case 0x1Du: case 0x1Eu:
      case 0x20u: case 0x21u:  // *_FONT (0x19 is OEM_FIXED_FONT's handle)
        type = TRT_GDI_OBJ_FONT;
        break;
      default: {
        char line[128];
        snprintf(line, sizeof(line),
                 "gdi32: SelectObject no stock object for ordinal 0x%x -> NULL",
                 ord);
        log_line(line);
        return nullptr;
      }
    }
  }
  void* prev = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_selection* s = dc_sel(hdc, true);
    if (!s) return nullptr;
    switch (type) {
      case TRT_GDI_OBJ_PEN: prev = s->pen; s->pen = hobj; break;
      case TRT_GDI_OBJ_BRUSH: prev = s->brush; s->brush = hobj; break;
      case TRT_GDI_OBJ_BITMAP: prev = s->bitmap; s->bitmap = hobj; break;
      case TRT_GDI_OBJ_PALETTE: prev = s->palette; s->palette = hobj; break;
      default: prev = s->font; s->font = hobj; break;
    }
  }
  // Release g_sel_mu before updating user32's DC record so g_sel_mu -> g_dc_mu
  // never nests (breaks deadlock inversion with trt_user32_dc_release).
  trt_user32_dc_set_selected(hdc, hobj);
  return prev;
}

int TRT_GUEST_ABI trt_DeleteObject(void* hobj) {
  const u32 h = (u32)(uintptr_t)hobj;
  if ((h & 0xFFFF0000u) == 0x80000000u) return 1;  // stock objects
  gdi_obj* o = obj_by_handle(h);
  if (!o) {
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: DeleteObject bad/stale handle 0x%x -> FALSE", h);
    log_line(line);
    return 0;
  }
  if (o->bm_bits) {
    free(o->bm_bits);
    o->bm_bits = nullptr;
  }
  o->used = false;
  char line[96];
  snprintf(line, sizeof(line), "gdi32: DeleteObject h=0x%x -> TRUE (freed)", h);
  log_line(line);
  return 1;
}

// ---- state setters & text / drawing ----

// ---- per-DC text state (real GDI semantics) ----
// The mode/colour/alignment values live in the user32 DC record, so they
// survive across GetDC/ReleaseDC reuse correctly (a fresh DC is OPAQUE,
// black-on-white, TA_LEFT|TA_TOP) and SelectObject(hdc, font) is what the
// metrics below read. Before this the setters logged and returned constants:
// apps that read back a mode got a lie, and every font measured 8x16.
bool dc_text_state(void* hdc, trt_dc_text_state* st) {
  return trt_user32_dc_get_text_state(hdc, st) != 0;
}

// GDI cell metrics model. No font file is decoded offline, so the only font
// data is the selected LOGFONTW record: lfHeight/lfWidth define the cell and
// everything else scales from it. This replaces the old fixed 8x16 answer.
struct gdi_font_metrics {
  i32 height;
  i32 ascent;
  i32 descent;
  i32 ave_w;
  i32 max_w;
  u32 charset;
  bool italic;
  bool underline;
  bool strikeout;
};

// The font a DC measures/draws with is the FONT selection, never whatever
// object was selected most recently (a brush selection must not change text).
void* dc_font(void* hdc) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  return s ? s->font : nullptr;
}

static void gdi_metrics(void* hdc, gdi_font_metrics* m) {
  i32 lf_height = 0, lf_width = 0;
  u32 charset = 0;
  bool italic = false, underline = false, strikeout = false;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)dc_font(hdc));
  if (o && o->type == TRT_GDI_OBJ_FONT) {
    memcpy(&lf_height, o->data, 4);
    memcpy(&lf_width, o->data + 4, 4);
    charset = o->data[23];  // lfCharSet
    italic = o->data[20] != 0;
    underline = o->data[21] != 0;
    strikeout = o->data[22] != 0;
  }
  i32 h = lf_height < 0 ? -lf_height : lf_height;
  if (h <= 0) h = 16;         // stock SYSTEM_FONT cell
  if (h > 4096) h = 4096;     // reject absurd requests rather than overflow
  m->height = h;
  m->ascent = (h * 13) / 16;
  m->descent = h - m->ascent;
  m->ave_w = lf_width > 0 ? lf_width : (h + 1) / 2;
  m->max_w = m->ave_w * 2;
  m->charset = charset;
  m->italic = italic;
  m->underline = underline;
  m->strikeout = strikeout;
}

// Fill the raster's text attributes from the DC: colour/bk/alignment come from
// the DC record, the cell from the selected LOGFONTW.
static void fill_text_style(void* hdc, trt_raster::text_style* st) {
  trt_dc_text_state ts;
  if (!dc_text_state(hdc, &ts)) {
    ts.bk_mode = 2;
    ts.text_color = 0;
    ts.bk_color = 0x00FFFFFFu;
    ts.text_align = 0;
  }
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  st->fg = ts.text_color;
  st->bg = ts.bk_color;
  st->bk_mode = ts.bk_mode;
  st->align = ts.text_align;
  st->height = m.height;
  st->advance = m.ave_w;
  st->ascent = m.ascent;
  st->italic = m.italic;
  st->underline = m.underline;
  st->strikeout = m.strikeout;
  st->dx = nullptr;
}

int trt_gdi_draw_text(void* hdc, const u16* text, int count, void* rect,
                      u32 format) {
  constexpr u32 DT_CENTER_ = 0x0001u, DT_RIGHT_ = 0x0002u;
  constexpr u32 DT_VCENTER_ = 0x0004u, DT_BOTTOM_ = 0x0008u;
  constexpr u32 DT_WORDBREAK_ = 0x0010u, DT_SINGLELINE_ = 0x0020u;
  constexpr u32 DT_EXPANDTABS_ = 0x0040u, DT_CALCRECT_ = 0x0400u;
  constexpr u32 DT_NOPREFIX_ = 0x0800u;
  if (!trt_user32_dc_is_valid(hdc) || !text || count < 0 || !rect) {
    log_line("user32: DrawText -> 0 (bad DC, text or rect)");
    return 0;
  }
  i32* rc = (i32*)rect;
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  trt_raster::text_style st;
  fill_text_style(hdc, &st);

  // Build the text the caller asked for: drop '&' accelerators unless
  // DT_NOPREFIX, expand tabs, and keep explicit newlines as breaks.
  std::vector<u16> cleaned;
  cleaned.reserve((size_t)count);
  for (int i = 0; i < count; ++i) {
    const u16 ch = text[i];
    if (ch == '&' && (format & DT_NOPREFIX_) == 0) continue;
    if (ch == '\t' && (format & DT_EXPANDTABS_)) {
      for (int k = 0; k < 4; ++k) cleaned.push_back(' ');
      continue;
    }
    cleaned.push_back(ch);
  }

  const i32 width = rc[2] - rc[0];
  const bool wrap = (format & DT_SINGLELINE_) == 0 &&
                    (format & DT_WORDBREAK_) != 0 && width > 0;
  const i32 max_chars = m.ave_w > 0 ? width / m.ave_w : 0;

  std::vector<std::pair<int, int>> lines;  // (start, length)
  int start = 0;
  for (int i = 0; i <= (int)cleaned.size(); ++i) {
    const bool eol = i == (int)cleaned.size() || cleaned[(size_t)i] == '\n';
    if (!eol) {
      if (wrap && max_chars > 0 && i - start >= max_chars) {
        // break at the last space if there is one, else at the limit
        int brk = i;
        for (int k = i; k > start; --k)
          if (cleaned[(size_t)k - 1] == ' ') { brk = k - 1; break; }
        lines.push_back({start, brk - start});
        start = brk;
        while (start < i && cleaned[(size_t)start] == ' ') ++start;
      }
      continue;
    }
    lines.push_back({start, i - start});
    start = i + 1;
  }
  if (lines.empty()) lines.push_back({0, 0});

  i32 widest = 0;
  for (const auto& l : lines) {
    const i32 w = l.second * m.ave_w;
    if (w > widest) widest = w;
  }
  const i32 total_h = (i32)lines.size() * m.height;

  if (format & DT_CALCRECT_) {
    rc[2] = rc[0] + widest;
    rc[3] = rc[1] + total_h;
    char line[128];
    snprintf(line, sizeof(line),
             "user32: DrawText CALCRECT -> %dx%d (%zu line(s))", widest,
             total_h, lines.size());
    log_line(line);
    return total_h;
  }

  i32 y = rc[1];
  if ((format & DT_BOTTOM_) && (format & DT_SINGLELINE_))
    y = rc[3] - m.height;
  else if ((format & DT_VCENTER_) && (format & DT_SINGLELINE_))
    y = rc[1] + (rc[3] - rc[1] - m.height) / 2;

  int drawn = 0;
  for (const auto& l : lines) {
    i32 x = rc[0];
    const i32 w = l.second * m.ave_w;
    if (format & DT_CENTER_) x = rc[0] + (width - w) / 2;
    else if (format & DT_RIGHT_) x = rc[2] - w;
    if (l.second > 0)
      trt_raster::text(hdc, x, y, cleaned.data() + l.first, l.second, st);
    y += m.height;
    drawn += l.second;
  }
  char line[144];
  snprintf(line, sizeof(line),
           "user32: DrawText fmt=0x%x -> %d char(s), %zu line(s), %d px tall",
           format, drawn, lines.size(), total_h);
  log_line(line);
  return total_h;
}


int TRT_GUEST_ABI trt_SetBkMode(void* hdc, i32 mode) {
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return 0;
  if (mode != 1 && mode != 2) {
    log_line("gdi32: SetBkMode -> 0 (mode must be TRANSPARENT(1) or OPAQUE(2))");
    return 0;
  }
  const i32 prev = st.bk_mode;
  st.bk_mode = mode;
  trt_user32_dc_set_text_state(hdc, &st);
  char line[96];
  snprintf(line, sizeof(line), "gdi32: SetBkMode mode=%d (prev=%d)", mode, prev);
  log_line(line);
  return prev;
}

int TRT_GUEST_ABI trt_GetBkMode(void* hdc) {
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return 0;
  return st.bk_mode;
}

u32 TRT_GUEST_ABI trt_SetTextColor(void* hdc, u32 color) {
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return (u32)-1;  // CLR_INVALID
  const u32 prev = st.text_color;
  st.text_color = color & 0x00FFFFFFu;
  trt_user32_dc_set_text_state(hdc, &st);
  char line[96];
  snprintf(line, sizeof(line), "gdi32: SetTextColor color=0x%06x (prev=0x%06x)",
           color & 0xFFFFFFu, prev);
  log_line(line);
  return prev;
}

u32 TRT_GUEST_ABI trt_SetBkColor(void* hdc, u32 color) {
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return (u32)-1;  // CLR_INVALID
  const u32 prev = st.bk_color;
  st.bk_color = color & 0x00FFFFFFu;
  trt_user32_dc_set_text_state(hdc, &st);
  char line[96];
  snprintf(line, sizeof(line), "gdi32: SetBkColor color=0x%06x (prev=0x%06x)",
           color & 0xFFFFFFu, prev);
  log_line(line);
  return prev;
}

// TA_* flags a DC can hold. Anything outside this set is GDI_ERROR in real
// GDI, and a caller that trusted a stored bad value draws in the wrong place.
constexpr u32 GDI_TA_VALID = 0x000001FFu;

u32 TRT_GUEST_ABI trt_SetTextAlign(void* hdc, u32 flags) {
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return (u32)-1;  // GDI_ERROR
  if (flags & ~GDI_TA_VALID) {
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: SetTextAlign flags=0x%x -> GDI_ERROR (unknown TA_ bit)",
             flags);
    log_line(line);
    return (u32)-1;
  }
  const u32 prev = st.text_align;
  st.text_align = flags;
  trt_user32_dc_set_text_state(hdc, &st);
  return prev;
}

u32 TRT_GUEST_ABI trt_GetTextAlign(void* hdc) {
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return (u32)-1;  // GDI_ERROR
  return st.text_align;
}

// OBJ_* selectors GetCurrentObject accepts, answered from the real per-type
// selection (OBJ_PEN=1, OBJ_BRUSH=2, OBJ_PAL=5, OBJ_FONT=6, OBJ_BITMAP=7).
void* TRT_GUEST_ABI trt_GetCurrentObject(void* hdc, u32 type) {
  if (!trt_user32_dc_is_valid(hdc)) return nullptr;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return nullptr;
  switch (type) {
    case 1: return s->pen;
    case 2: return s->brush;
    case 5: return s->palette;
    case 6: return s->font;
    case 7: return s->bitmap;
    default:
      log_line("gdi32: GetCurrentObject -> NULL (type outside OBJ_PEN..OBJ_PAL)");
      return nullptr;
  }
}

int TRT_GUEST_ABI trt_GetObjectW(void* handle, int cap, void* out) {
  const u32 h = (u32)(uintptr_t)handle;
  // Handle stock font objects (OEM_FIXED_FONT=10, ANSI_FIXED_FONT=11, ANSI_VAR_FONT=12,
  // SYSTEM_FONT=13, DEVICE_DEFAULT_FONT=14, SYSTEM_FIXED_FONT=16, DEFAULT_GUI_FONT=17)
  if ((h >= 0x80000019u && h <= 0x8000001Eu) || h == 0x80000020u || h == 0x80000021u) {
    constexpr int k_logfontw_bytes = 92;
    if (!out) return k_logfontw_bytes;
    if (cap < k_logfontw_bytes) return 0;
    u8* d = (u8*)out;
    memset(d, 0, k_logfontw_bytes);
    *(i32*)(d + 0) = -12;  // lfHeight
    *(i32*)(d + 4) = 0;    // lfWidth
    *(i32*)(d + 16) = 400; // lfWeight (FW_NORMAL)
    d[23] = 1;             // lfCharSet (DEFAULT_CHARSET)
    d[26] = 5;             // lfQuality (CLEARTYPE_QUALITY)
    const wchar_t* face = L"Segoe UI";
    u16* dst_face = (u16*)(d + 28);
    for (int i = 0; face[i] && i < 31; ++i) dst_face[i] = (u16)face[i];
    return k_logfontw_bytes;
  }
  // Handle stock brush objects (WHITE_BRUSH..BLACK_BRUSH, NULL_BRUSH, DC_BRUSH)
  if ((h >= 0x80000010u && h <= 0x80000014u) || h == 0x80000005u || h == 0x80000022u) {
    struct win64_logbrush {
      u32 lbStyle;
      u32 lbColor;
      u64 lbHatch;
    };
    if (!out) return (int)sizeof(win64_logbrush);
    if (cap < (int)sizeof(win64_logbrush)) return 0;
    win64_logbrush* b = (win64_logbrush*)out;
    b->lbStyle = (h == 0x80000005u) ? 1 : 0;  // BS_HOLLOW / BS_SOLID
    b->lbColor = obj_color(handle, 0);
    b->lbHatch = 0;
    return (int)sizeof(win64_logbrush);
  }
  gdi_obj* o = obj_by_handle(h);
  if (!o) return 0;
  if (o->type == TRT_GDI_OBJ_BITMAP) {
    // Win64 BITMAP struct is 32 bytes: bmType(4), bmWidth(4), bmHeight(4),
    // bmWidthBytes(4), bmPlanes(2), bmBitsPixel(2), _pad(4), bmBits(8)
    struct win64_bitmap {
      i32 bmType; i32 bmWidth; i32 bmHeight; i32 bmWidthBytes;
      u16 bmPlanes; u16 bmBitsPixel; u32 _pad; void* bmBits;
    };
    static_assert(sizeof(win64_bitmap) == 32, "Win64 BITMAP size");
    if (!out) return 32;
    if (cap < 32) return 0;
    win64_bitmap* b = (win64_bitmap*)out;
    b->bmType = 0;
    b->bmWidth = o->bm_w;
    b->bmHeight = o->bm_h;
    b->bmWidthBytes = ((o->bm_w * o->bm_bpp + 31) / 32) * 4;
    b->bmPlanes = 1;
    b->bmBitsPixel = o->bm_bpp;
    b->_pad = 0;
    b->bmBits = o->bm_bits;
    return 32;
  }
  if (o->type == TRT_GDI_OBJ_FONT) {
    if (!out) return (int)LF_BYTES;
    if (cap < (int)LF_BYTES) return 0;
    memcpy(out, o->data, LF_BYTES);
    return (int)LF_BYTES;
  }
  if (o->type == TRT_GDI_OBJ_BRUSH) {
    struct win64_logbrush {
      u32 lbStyle;
      u32 lbColor;
      u64 lbHatch;
    };
    if (!out) return (int)sizeof(win64_logbrush);
    if (cap < (int)sizeof(win64_logbrush)) return 0;
    win64_logbrush* b = (win64_logbrush*)out;
    b->lbStyle = o->size ? 2u : 0u;  // BS_HATCHED / BS_SOLID
    b->lbColor = o->color;
    b->lbHatch = o->size ? o->data[0] : 0;
    return (int)sizeof(win64_logbrush);
  }
  return 0;
}

// GetObjectA: ANSI callers ask for LOGFONTA (60 bytes: the same 28-byte fixed
// part, lfFaceName[32] as bytes). Putty queries its font this way and a
// fail-visible 0 makes it fall back to bogus metrics.
int TRT_GUEST_ABI trt_GetObjectA(void* handle, int cap, void* out) {
  const u32 h = (u32)(uintptr_t)handle;
  if ((h >= 0x80000019u && h <= 0x8000001Eu) || h == 0x80000020u || h == 0x80000021u) {
    constexpr int k_logfonta_bytes = 60;
    if (!out) return k_logfonta_bytes;
    if (cap < k_logfonta_bytes) return 0;
    u8* d = (u8*)out;
    memset(d, 0, k_logfonta_bytes);
    *(i32*)(d + 0) = -12;  // lfHeight
    *(i32*)(d + 4) = 0;    // lfWidth
    *(i32*)(d + 16) = 400; // lfWeight
    d[23] = 1;             // lfCharSet
    d[26] = 5;             // lfQuality
    const char* face = "Segoe UI";
    for (int i = 0; face[i] && i < 31; ++i) d[28 + i] = (u8)face[i];
    return k_logfonta_bytes;
  }
  if ((h >= 0x80000010u && h <= 0x80000014u) || h == 0x80000005u || h == 0x80000022u) {
    return trt_GetObjectW(handle, cap, out);
  }
  gdi_obj* o = obj_by_handle(h);
  if (o && o->type == TRT_GDI_OBJ_BITMAP) return trt_GetObjectW(handle, cap, out);
  if (o && o->type == TRT_GDI_OBJ_FONT) {
    constexpr int k_logfonta_bytes = 60;
    if (!out) return k_logfonta_bytes;
    if (cap < k_logfonta_bytes) return 0;
    u8* d = (u8*)out;
    memset(d, 0, k_logfonta_bytes);
    memcpy(d, o->data, 28);
    const u16* face = (const u16*)(o->data + 28);
    for (int i = 0; i < 31 && face[i]; ++i) d[28 + i] = (u8)(face[i] & 0xFF);
    return k_logfonta_bytes;
  }
  log_line("gdi32: GetObjectA -> 0 (object query not implemented: fail-visible)");
  return 0;
}

// Measured from the selected font (see gdi_metrics): a 16 px cell is 8 px per
// character, a 32 px cell is 16, and a font created with lfWidth uses it.
static void gdi_size_text(void* hdc, int c, void* psizl) {
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  i32* sz = (i32*)psizl;
  sz[0] = c * m.ave_w;
  sz[1] = m.height;
}

int TRT_GUEST_ABI trt_GetTextExtentPoint32W(void* hdc, const u16* lpString,
                                            int c, void* psizl) {
  (void)lpString;
  if (!psizl) return 0;
  gdi_size_text(hdc, c, psizl);
  return 1;
}
int TRT_GUEST_ABI trt_GetTextExtentPoint32A(void* hdc, const char* lpString,
                                            int c, void* psizl) {
  (void)lpString;
  if (!psizl) return 0;
  gdi_size_text(hdc, c, psizl);
  return 1;
}
int TRT_GUEST_ABI trt_GetTextExtentPointW(void* hdc, const u16* lpString, int c,
                                          void* psizl) {
  (void)lpString;
  if (!psizl) return 0;
  gdi_size_text(hdc, c, psizl);
  return 1;
}
int TRT_GUEST_ABI trt_GetTextExtentPointA(void* hdc, const char* lpString, int c,
                                          void* psizl) {
  (void)lpString;
  if (!psizl) return 0;
  gdi_size_text(hdc, c, psizl);
  return 1;
}

// GetTextExtentExPoint*: fills the per-character extent array, the count that
// fits inside maxExtent, and the FULL string extent in psizl (real GDI leaves
// psizl unclipped, which is what apps use to size the scroll area).
static int gdi_extent_ex(void* hdc, int c, i32 max_extent, i32* fit,
                         i32* dx, void* psizl) {
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  int n_fit = 0;
  for (int i = 0; i < c; ++i) {
    const i32 upto = (i + 1) * m.ave_w;
    if (dx) dx[i] = upto;
    if (upto <= max_extent) n_fit = i + 1;
  }
  if (fit) *fit = n_fit;
  if (psizl) {
    i32* sz = (i32*)psizl;
    sz[0] = c * m.ave_w;
    sz[1] = m.height;
  }
  return 1;
}

int TRT_GUEST_ABI trt_GetTextExtentExPointW(void* hdc, const u16* lpString, int c,
                                            i32 max_extent, i32* lpnFit,
                                            i32* lpnDx, void* psizl) {
  (void)lpString;
  return gdi_extent_ex(hdc, c, max_extent, lpnFit, lpnDx, psizl);
}
int TRT_GUEST_ABI trt_GetTextExtentExPointA(void* hdc, const char* lpString, int c,
                                            i32 max_extent, i32* lpnFit,
                                            i32* lpnDx, void* psizl) {
  (void)lpString;
  return gdi_extent_ex(hdc, c, max_extent, lpnFit, lpnDx, psizl);
}

// GetCharWidth*: one advance per character in [first, last].
static int gdi_char_widths(void* hdc, u32 first, u32 last, i32* buf) {
  if (!buf) return 0;
  if (last < first) return 0;
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  for (u32 ch = first; ch <= last; ++ch) buf[ch - first] = m.ave_w;
  return 1;
}
int TRT_GUEST_ABI trt_GetCharWidth32W(void* hdc, u32 first, u32 last,
                                      i32* buf) {
  return gdi_char_widths(hdc, first, last, buf);
}
int TRT_GUEST_ABI trt_GetCharWidth32A(void* hdc, u32 first, u32 last,
                                      i32* buf) {
  return gdi_char_widths(hdc, first, last, buf);
}
int TRT_GUEST_ABI trt_GetCharWidthW(void* hdc, u32 first, u32 last, i32* buf) {
  return gdi_char_widths(hdc, first, last, buf);
}
int TRT_GUEST_ABI trt_GetCharWidthA(void* hdc, u32 first, u32 last, i32* buf) {
  return gdi_char_widths(hdc, first, last, buf);
}

// GetCharABCWidthsFloat*: ABCFLOAT is three floats (a, b, c) per character.
// The model font has no side bearings, so a and c are zero and b is the advance.
static int gdi_abc_float(void* hdc, u32 first, u32 last, float* out) {
  if (!out) return 0;
  if (last < first) return 0;
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  for (u32 ch = first; ch <= last; ++ch) {
    out[(ch - first) * 3 + 0] = 0.0f;
    out[(ch - first) * 3 + 1] = (float)m.ave_w;
    out[(ch - first) * 3 + 2] = 0.0f;
  }
  return 1;
}
int TRT_GUEST_ABI trt_GetCharABCWidthsFloatW(void* hdc, u32 first, u32 last,
                                             void* out) {
  return gdi_abc_float(hdc, first, last, (float*)out);
}
int TRT_GUEST_ABI trt_GetCharABCWidthsFloatA(void* hdc, u32 first, u32 last,
                                             void* out) {
  return gdi_abc_float(hdc, first, last, (float*)out);
}

// GetTextMetrics*: TEXTMETRICW is 60 bytes, TEXTMETRICA 56. The leading
// i32 fields are identical; tmCharSet is the last byte.
static void gdi_fill_text_metrics(void* hdc, void* lptm, size_t bytes,
                                  size_t charset_off) {
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  memset(lptm, 0, bytes);
  i32* tm = (i32*)lptm;
  tm[0] = m.height;       // tmHeight
  tm[1] = m.ascent;       // tmAscent
  tm[2] = m.descent;      // tmDescent
  tm[3] = 0;              // tmInternalLeading
  tm[4] = 0;              // tmExternalLeading
  tm[5] = m.ave_w;        // tmAveCharWidth
  tm[6] = m.max_w;        // tmMaxCharWidth
  ((u8*)lptm)[charset_off] = (u8)m.charset;  // tmCharSet
}

int TRT_GUEST_ABI trt_GetTextMetricsW(void* hdc, void* lptm) {
  if (!lptm) return 0;
  gdi_fill_text_metrics(hdc, lptm, 60, 59);
  return 1;
}
int TRT_GUEST_ABI trt_GetTextMetricsA(void* hdc, void* lptm) {
  if (!lptm) return 0;
  gdi_fill_text_metrics(hdc, lptm, 56, 55);
  return 1;
}

// GetCharacterPlacementW: fills GCP_RESULTSW fields the caller provided.
// Layout (x64, 64 bytes): lStructSize(4+4 pad), lpOutString, lpOrder, lpDx,
// lpCaretPos, lpClass, lpGlyphs, nGlyphs(4), nMaxFit(4).
int TRT_GUEST_ABI trt_GetCharacterPlacementW(void* hdc, const u16* lpString,
                                             int nCount, int nMaxExtent,
                                             void* lpResults, u32 flags) {
  (void)lpString; (void)flags;
  if (!lpResults) return 0;
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  u8* r = (u8*)lpResults;
  void* lp_dx = *(void**)(r + 24);
  void* lp_caret = *(void**)(r + 32);
  if (lp_dx) {
    for (int i = 0; i < nCount; ++i) ((i32*)lp_dx)[i] = (i + 1) * m.ave_w;
  }
  if (lp_caret) {
    for (int i = 0; i < nCount; ++i) ((i32*)lp_caret)[i] = i * m.ave_w;
  }
  int fit = 0;
  while (fit < nCount && (fit + 1) * m.ave_w <= nMaxExtent) ++fit;
  *(u32*)(r + 56) = (u32)nCount;  // nGlyphs
  *(i32*)(r + 60) = fit;          // nMaxFit
  return nCount * m.ave_w;
}

// TranslateCharsetInfo: real charset <-> codepage table. Unknown input is a
// named FALSE, never a guessed codepage.
struct charset_cp {
  u32 charset;
  u32 codepage;
};
static const charset_cp k_charset_cp[] = {
    {0, 1252},    // ANSI_CHARSET
    {2, 1252},    // SYMBOL_CHARSET (no distinct ACP; Windows maps to 1252)
    {128, 932},   // SHIFTJIS_CHARSET
    {129, 949},   // HANGUL_CHARSET
    {134, 936},   // GB2312_CHARSET
    {136, 950},   // CHINESEBIG5_CHARSET
    {161, 1253},  // GREEK_CHARSET
    {162, 1254},  // TURKISH_CHARSET
    {163, 1258},  // VIETNAMESE_CHARSET
    {177, 1255},  // HEBREW_CHARSET
    {178, 1256},  // ARABIC_CHARSET
    {186, 1257},  // BALTIC_CHARSET
    {204, 1251},  // RUSSIAN_CHARSET
    {222, 874},   // THAI_CHARSET
    {238, 1250},  // EASTEUROPE_CHARSET
    {255, 437},   // OEM_CHARSET
};

int TRT_GUEST_ABI trt_TranslateCharsetInfo(void* lpSrc, void* lpCs,
                                           u32 dwFlags) {
  if (!lpCs) return 0;
  const u32 src = (u32)(uintptr_t)lpSrc;  // value, not a pointer, for TCI_SRC*
  u32 charset = 0, codepage = 0;
  bool found = false;
  if (dwFlags == 1) {  // TCI_SRCCHARSET
    charset = src & 0xFFu;
    for (const charset_cp& e : k_charset_cp)
      if (e.charset == charset) { codepage = e.codepage; found = true; break; }
  } else if (dwFlags == 2) {  // TCI_SRCCODEPAGE
    for (const charset_cp& e : k_charset_cp)
      if (e.codepage == (src & 0xFFFFu)) {
        charset = e.charset;
        codepage = e.codepage;
        found = true;
        break;
      }
  } else {
    log_line("gdi32: TranslateCharsetInfo -> FALSE (only TCI_SRCCHARSET/"
             "TCI_SRCCODEPAGE are implemented)");
    return 0;
  }
  if (!found) {
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: TranslateCharsetInfo -> FALSE (no codepage for %s 0x%x)",
             dwFlags == 1 ? "charset" : "codepage", src);
    log_line(line);
    return 0;
  }
  // CHARSETINFO (32 bytes on x64): ciCharset, ciACP, FONTSIGNATURE fs.
  memset(lpCs, 0, 32);
  u32* ci = (u32*)lpCs;
  ci[0] = charset;
  ci[1] = codepage;
  return 1;
}

// Clip rectangles: these now govern the DC's raster surface, so drawing
// outside the clip really is discarded.
int TRT_GUEST_ABI trt_IntersectClipRect(void* hdc, i32 l, i32 t, i32 r,
                                        i32 b) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;  // ERROR
  bool empty = (r <= l || b <= t);
  if (!empty) trt_raster::intersect_clip(hdc, l, t, r, b, &empty);
  char line[128];
  snprintf(line, sizeof(line),
           "gdi32: IntersectClipRect (%d,%d)-(%d,%d) -> %s", l, t, r, b,
           empty ? "NULLREGION" : "SIMPLEREGION");
  log_line(line);
  if (empty) return 1;  // NULLREGION
  const int type = trt_raster::clip_region_type(hdc);
  return type > 0 ? type : 2;
}

int TRT_GUEST_ABI trt_ExcludeClipRect(void* hdc, i32 l, i32 t, i32 r, i32 b) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;  // ERROR
  // Real exclusion: the excluded rectangle becomes a hole in the
  // per-pixel clip mask; painting there is discarded.
  const int type = trt_raster::clip_rect_op(
      hdc, l, t, r, b, trt_raster::clip_op::diff);
  char line[160];
  snprintf(line, sizeof(line), "gdi32: ExcludeClipRect (%d,%d)-(%d,%d) -> %s",
           l, t, r, b,
           type == 1 ? "NULLREGION"
                     : type == 3 ? "COMPLEXREGION" : "SIMPLEREGION");
  log_line(line);
  return type < 0 ? 0 : type;
}

int TRT_GUEST_ABI trt_UnrealizeObject(void* hobj) {
  const u32 h = (u32)(uintptr_t)hobj;
  if ((h & 0xFFFF0000u) == 0x80000000u) return 1;  // stock objects: TRUE
  log_line("gdi32: UnrealizeObject(non-stock) -> FALSE (no realized palettes)");
  return 0;
}

int TRT_GUEST_ABI trt_UpdateColors(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  return 1;  // palette entries already resolved at blend time; nothing pending
}
// ---- text: rasterized into the DC surface -------------------------------
// ANSI strings widen 1:1 to UTF-16 code units (CP1252 range) and share the W
// path, so both surfaces paint identical pixels.
static int textout_w(void* hdc, int x, int y, const u16* lpString, int c) {
  if (!trt_user32_dc_is_valid(hdc) || !lpString) {
    log_line("gdi32: TextOutW -> FALSE (not a user32 DC, or NULL string)");
    return 0;
  }
  if (c < 0) {  // -1 means NUL-terminated, per the GDI contract
    c = 0;
    while (lpString[c]) ++c;
  }
  if (c == 0) return 1;  // empty string: TRUE, nothing to draw
  trt_raster::text_style st;
  fill_text_style(hdc, &st);
  const int n = trt_raster::text(hdc, x, y, lpString, c, st);
  if (n < 0) {
    log_line("gdi32: TextOutW -> FALSE (no raster surface for this DC)");
    return 0;
  }
  char line[176];
  snprintf(line, sizeof(line),
           "gdi32: TextOutW c=%d cell=%dx%d bg=%s at (%d,%d) -> "
           "%d px drawn",
           c, st.advance, st.height, st.bk_mode == 2 ? "opaque" : "transparent",
           x, y, n * st.advance * st.height);
  log_line(line);
  return 1;
}

int TRT_GUEST_ABI trt_TextOutW(void* hdc, int x, int y, const u16* lpString, int c) {
  return textout_w(hdc, x, y, lpString, c);
}

int TRT_GUEST_ABI trt_TextOutA(void* hdc, int x, int y, const char* lpString, int c) {
  if (!lpString) {
    log_line("gdi32: TextOutA -> FALSE (NULL string)");
    return 0;
  }
  if (c < 0) {
    c = 0;
    while (lpString[c]) ++c;
  }
  if (c > 4096) c = 4096;
  u16 stack_buf[256];
  u16* wide = c <= 256 ? stack_buf : (u16*)malloc(sizeof(u16) * ((size_t)c + 1));
  if (!wide) return 0;
  for (int i = 0; i < c; ++i) wide[i] = (u16)(u8)lpString[i];
  const int rc = textout_w(hdc, x, y, wide, c);
  if (wide != stack_buf) free(wide);
  return rc;
}

int TRT_GUEST_ABI trt_ExtTextOutW(void* hdc, int x, int y, u32 options,
                                  const void* lprect, const u16* lpString,
                                  u32 c, const int* lpDx) {
  if (!trt_user32_dc_is_valid(hdc) || !lpString) {
    log_line("gdi32: ExtTextOutW -> FALSE (not a user32 DC, or NULL string)");
    return 0;
  }
  if (c == (u32)-1) {
    c = 0;
    while (lpString[c]) ++c;
  }
  if (c > 4096) c = 4096;
  constexpr u32 k_ETO_OPAQUE = 0x0002u;
  constexpr u32 k_ETO_CLIPPED = 0x0004u;
  trt_raster::text_style st;
  fill_text_style(hdc, &st);

  // k_ETO_OPAQUE fills the lprect with the background colour before the text,
  // which is how controls repaint a label cell.
  if ((options & k_ETO_OPAQUE) && lprect) {
    const i32* r = (const i32*)lprect;
    trt_raster::fill(hdc, r[0], r[1], r[2], r[3], st.bg);
  }

  // lpDx carries per-character advances; the raster takes cumulative pen
  // positions, so accumulate a bounded copy.
  std::vector<i32> cum;
  if (lpDx && c) {
    cum.resize(c);
    i32 acc = 0;
    for (u32 i = 0; i < c; ++i) {
      acc += lpDx[i];
      cum[i] = acc;
    }
    st.dx = cum.data();
  }

  // k_ETO_CLIPPED confines drawing to lprect for this call only.
  i32 saved[4] = {0, 0, 0, 0};
  const bool have_clip = trt_raster::clip_box(hdc, &saved[0], &saved[1],
                                             &saved[2], &saved[3]);
  if ((options & k_ETO_CLIPPED) && lprect) {
    const i32* r = (const i32*)lprect;
    bool empty = false;
    if (have_clip) trt_raster::intersect_clip(hdc, r[0], r[1], r[2], r[3], &empty);
  }

  const int n = trt_raster::text(hdc, x, y, lpString, (int)c, st);

  if ((options & k_ETO_CLIPPED) && lprect && have_clip)
    trt_raster::set_clip(hdc, saved[0], saved[1], saved[2], saved[3]);

  if (n < 0) {
    log_line("gdi32: ExtTextOutW -> FALSE (no raster surface for this DC)");
    return 0;
  }
  char line[176];
  snprintf(line, sizeof(line),
           "gdi32: ExtTextOutW c=%u opts=0x%x cell=%dx%d at (%d,%d) -> "
           "%d px drawn",
           c, options, st.advance, st.height, x, y,
           n * st.advance * st.height);
  log_line(line);
  return 1;
}

int TRT_GUEST_ABI trt_ExtTextOutA(void* hdc, int x, int y, u32 options,
                                  const void* lprect, const char* lpString,
                                  u32 c, const int* lpDx) {
  if (!lpString) return 0;
  if (c == (u32)-1) {
    c = 0;
    while (lpString[c]) ++c;
  }
  if (c > 4096) c = 4096;
  u16 stack_buf[256];
  u16* wide = c <= 256 ? stack_buf : (u16*)malloc(sizeof(u16) * ((size_t)c + 1));
  if (!wide) return 0;
  for (u32 i = 0; i < c; ++i) wide[i] = (u16)(u8)lpString[i];
  const int rc = trt_ExtTextOutW(hdc, x, y, options, lprect, wide, c, lpDx);
  if (wide != stack_buf) free(wide);
  return rc;
}

// GetOutlineTextMetricsA: OUTLINETEXTMETRICA is byte-compatible with the W
// struct for every field the model font fills, so this is the W path.
int TRT_GUEST_ABI trt_GetOutlineTextMetricsA(void* hdc, u32 cb_size,
                                             void* otm);

int TRT_GUEST_ABI trt_AddFontResourceExW(const u16* name, u32 fl, void* res) {
  (void)name; (void)fl; (void)res;
  return 1;
}
int TRT_GUEST_ABI trt_RemoveFontResourceExW(const u16* name, u32 fl, void* pdv) {
  (void)name; (void)fl; (void)pdv;
  return 1;
}
// run108 (Geometry Dash os-fallback): non-Ex font resource forms. Same
// contract as the ExW pair above: the model font set is fixed, so report
// one font added/removed; a null name is the only hard failure.
int TRT_GUEST_ABI trt_AddFontResourceW(const u16* name) {
  return name ? 1 : 0;
}
int TRT_GUEST_ABI trt_RemoveFontResourceW(const u16* name) {
  return name ? 1 : 0;
}
int TRT_GUEST_ABI trt_AddFontResourceA(const char* name) {
  return name ? 1 : 0;
}
int TRT_GUEST_ABI trt_RemoveFontResourceA(const char* name) {
  return name ? 1 : 0;
}
int TRT_GUEST_ABI trt_EnumFontFamiliesExW(void* hdc, void* lpLogfont,
                                          void* lpProc, i64 lParam, u32 dwFlags) {
  (void)hdc; (void)lpLogfont; (void)lpProc; (void)lParam; (void)dwFlags;
  return 1;
}

int TRT_GUEST_ABI trt_SelectClipRgn(void* hdc, void* hrgn) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;  // ERROR
  if (!hrgn) {  // NULL region = select the whole surface
    const i32 w = trt_raster::width(hdc), h = trt_raster::height(hdc);
    trt_raster::set_clip(hdc, 0, 0, w, h, false);
    trt_raster::clear_mask(hdc);  // ...and drop any SelectClipPath mask
    return 2;
  }
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) {
    log_line("gdi32: SelectClipRgn(bad region handle) -> ERROR");
    return 0;
  }
  trt_raster::set_clip(hdc, o->rg_l, o->rg_t, o->rg_r, o->rg_b);
  char line[128];
  if (o->rg_kind != 0) {
    // Shaped region: the clip is the shape mask, not its bounding box.
    std::vector<i32> xy;
    rg_outline(o, &xy);
    int count = (int)(xy.size() / 2);
    if (count >= 3 &&
        trt_raster::clip_path(hdc, xy.data(), &count, 1, o->rg_mode, false)) {
      snprintf(line, sizeof(line),
               "gdi32: SelectClipRgn shaped (%d,%d)-(%d,%d)", o->rg_l,
               o->rg_t, o->rg_r, o->rg_b);
      log_line(line);
      return 3;  // COMPLEXREGION
    }
  }
  trt_raster::clear_mask(hdc);  // a region replaces any SelectClipPath mask
  snprintf(line, sizeof(line), "gdi32: SelectClipRgn (%d,%d)-(%d,%d)", o->rg_l,
           o->rg_t, o->rg_r, o->rg_b);
  log_line(line);
  return 2;
}
int TRT_GUEST_ABI trt_GetClipRgn(void* hdc, void* hrgn) {
  auto* obj = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!trt_user32_dc_is_valid(hdc) || !obj || obj->type != TRT_GDI_OBJ_REGION) return -1;
  trt_raster::clip_state state;
  if (!trt_raster::clip_snapshot(hdc,&state)) return 0;
  if (state.has_mask && trt_raster::clip_region_type(hdc)==3) return -1;
  if (!state.explicit_clip && !state.has_mask) return 0;
  rg_set_rect(obj, state.l, state.t, state.r, state.b);
  return 1;
}
int TRT_GUEST_ABI trt_ExtSelectClipRgn(void* hdc, void* hrgn, int mode) {
  // RGN_AND=1 RGN_OR=2 RGN_XOR=3 RGN_DIFF=4 RGN_COPY=5. All modes are
  // real boolean ops on the per-pixel clip mask now (region objects are
  // still rectangle-bounded; see CreatePolygonRgn/CreateEllipticRgn).
  if (!trt_user32_dc_is_valid(hdc)) return 0;  // ERROR
  if (mode < 1 || mode > 5) return 0;
  i32 l = 0, t = 0, r = 0, b = 0;
  if (hrgn) {
    gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
    if (!o || o->type != TRT_GDI_OBJ_REGION) {
      log_line("gdi32: ExtSelectClipRgn(bad region handle) -> ERROR");
      return 0;
    }
    l = o->rg_l; t = o->rg_t; r = o->rg_r; b = o->rg_b;
  } else if (mode != 5) {
    // NULL region with a combine mode: Win32 requires RGN_COPY.
    log_line("gdi32: ExtSelectClipRgn(NULL, non-COPY) -> ERROR");
    return 0;
  } else {
    return trt_SelectClipRgn(hdc, nullptr);
  }
  using trt_raster::clip_op;
  const clip_op op = mode == 1 ? clip_op::intersect
                     : mode == 2 ? clip_op::union_
                     : mode == 3 ? clip_op::xor_
                     : mode == 4 ? clip_op::diff
                                 : clip_op::replace;
  const int type = trt_raster::clip_rect_op(hdc, l, t, r, b, op);
  char line[128];
  snprintf(line, sizeof(line), "gdi32: ExtSelectClipRgn mode=%d -> %d", mode,
           type);
  log_line(line);
  return type < 0 ? 0 : type;
}
int TRT_GUEST_ABI trt_GetClipBox(void* hdc, void* lprect) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;  // ERROR
  i32 l = 0, t = 0, r = 1920, b = 1080;
  if (!trt_raster::clip_box(hdc, &l, &t, &r, &b)) {
    const i32 w = trt_raster::width(hdc), h = trt_raster::height(hdc);
    (void)w;
    (void)h;
  }
  if (lprect) {
    i32* rc = (i32*)lprect;
    rc[0] = l; rc[1] = t; rc[2] = r; rc[3] = b;
  }
  if (r <= l || b <= t) return 1;  // NULLREGION
  const int type = trt_raster::clip_region_type(hdc);
  return type > 0 ? type : 2;
}
int TRT_GUEST_ABI trt_SetMapMode(void* hdc, int iMode) {
  if (!trt_user32_dc_is_valid(hdc) || iMode < 1 || iMode > 8) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  const int prev = s->map_mode ? s->map_mode : 1;  // MM_TEXT
  s->map_mode = iMode;
  if (iMode != 1) {
    // Extents/origins are stored and DPtoLP/LPtoDP honour them; the raster
    // still paints 1:1 (named, not silent).
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: SetMapMode mode=%d (state stored; raster paints 1:1)",
             iMode);
    log_line(line);
  }
  return prev;
}
int TRT_GUEST_ABI trt_GetMapMode(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  return s && s->map_mode ? s->map_mode : 1;
}
// Viewport origin: real GDI adds it to every logical coordinate, which is how
// a scrolling window reuses one set of drawing coordinates.
static void dc_translate(void* hdc, int* x, int* y) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return;
  // Saturate instead of overflowing i32 (UB) for extreme coordinates.
  const long long tx = (long long)*x + s->vp_x;
  const long long ty = (long long)*y + s->vp_y;
  *x = (int)std::max<long long>(-2147483647LL - 1, std::min<long long>(2147483647LL, tx));
  *y = (int)std::max<long long>(-2147483647LL - 1, std::min<long long>(2147483647LL, ty));
}

int TRT_GUEST_ABI trt_SetViewportOrgEx(void* hdc, int x, int y, void* lppt) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: SetViewportOrgEx -> FALSE (not a user32 DC)");
    return 0;
  }
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if (lppt) {  // previous origin, as a POINT
    i32* p = (i32*)lppt;
    p[0] = s->vp_x;
    p[1] = s->vp_y;
  }
  s->vp_x = x;
  s->vp_y = y;
  return 1;
}
int TRT_GUEST_ABI trt_SetWindowOrgEx(void* hdc, int x, int y, void* lppt) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if (lppt) {
    i32* p = (i32*)lppt;
    p[0] = s->win_x;
    p[1] = s->win_y;
  }
  s->win_x = x;
  s->win_y = y;
  return 1;
}

// ---- run113: Portal/Source-tools os-fallback GDI surface ------------------
// 18 Source SDK tool exes on 0.2.51.0 named 24 GDI32 APIs as os-fallback.
// All are real DC/object state over the existing dc_selection + object
// table; nothing here fakes a paint result.
namespace {
struct dc_xform {
  i32 vp_x, vp_y, win_x, win_y, vp_ext_x, vp_ext_y, win_ext_x, win_ext_y;
};
bool dc_xform_of(void* hdc, dc_xform* xf) {
  if (!trt_user32_dc_is_valid(hdc)) return false;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return false;
  xf->vp_x = s->vp_x;
  xf->vp_y = s->vp_y;
  xf->win_x = s->win_x;
  xf->win_y = s->win_y;
  xf->vp_ext_x = s->vp_ext_x ? s->vp_ext_x : 1;
  xf->vp_ext_y = s->vp_ext_y ? s->vp_ext_y : 1;
  xf->win_ext_x = s->win_ext_x ? s->win_ext_x : 1;
  xf->win_ext_y = s->win_ext_y ? s->win_ext_y : 1;
  return true;
}
i32 xform_scale(i64 v, i32 num, i32 den) {
  // MulDiv-style rounding to nearest, sign-aware.
  i64 r = v * (i64)num;
  if (den < 0) { den = -den; r = -r; }
  if (r >= 0) return (i32)((r + den / 2) / den);
  return (i32)(-((-r + den / 2) / den));
}
void xform_lp_to_dp(const dc_xform& xf, i32* x, i32* y) {
  *x = xform_scale((i64)*x - xf.win_x, xf.vp_ext_x, xf.win_ext_x) + xf.vp_x;
  *y = xform_scale((i64)*y - xf.win_y, xf.vp_ext_y, xf.win_ext_y) + xf.vp_y;
}
void xform_dp_to_lp(const dc_xform& xf, i32* x, i32* y) {
  *x = xform_scale((i64)*x - xf.vp_x, xf.win_ext_x, xf.vp_ext_x) + xf.win_x;
  *y = xform_scale((i64)*y - xf.vp_y, xf.win_ext_y, xf.vp_ext_y) + xf.win_y;
}
}  // namespace

u32 TRT_GUEST_ABI trt_GetBkColor(void* hdc) {
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return (u32)-1;  // CLR_INVALID
  return st.bk_color;
}
u32 TRT_GUEST_ABI trt_GetTextColor(void* hdc) {
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return (u32)-1;  // CLR_INVALID
  return st.text_color;
}
int TRT_GUEST_ABI trt_SetROP2(void* hdc, int mode) {
  if (!trt_user32_dc_is_valid(hdc) || mode < 1 || mode > 16) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  const int prev = s->rop2 ? (int)s->rop2 : 13;  // R2_COPYPEN
  s->rop2 = (u32)mode;
  return prev;
}
int TRT_GUEST_ABI trt_GetROP2(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  return s && s->rop2 ? (int)s->rop2 : 13;
}
u32 TRT_GUEST_ABI trt_GetLayout(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return (u32)-1;  // GDI_ERROR
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  return s ? s->layout : (u32)-1;
}
u32 TRT_GUEST_ABI trt_SetLayout(void* hdc, u32 layout) {
  // LAYOUT_RTL | LAYOUT_BTT | LAYOUT_BITMAPORIENTATIONPRESERVED |
  // NOMIRRORBITMAP are the only bits real GDI accepts here.
  if (!trt_user32_dc_is_valid(hdc) ||
      (layout & ~(0x1u | 0x2u | 0x8u | 0x80000000u)) != 0)
    return (u32)-1;  // GDI_ERROR
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return (u32)-1;
  const u32 prev = s->layout;
  s->layout = layout;
  return prev;
}
int TRT_GUEST_ABI trt_GetViewportOrgEx(void* hdc, void* lppt) {
  dc_xform xf;
  if (!lppt || !dc_xform_of(hdc, &xf)) return 0;
  i32* p = (i32*)lppt;
  p[0] = xf.vp_x;
  p[1] = xf.vp_y;
  return 1;
}
int TRT_GUEST_ABI trt_GetWindowOrgEx(void* hdc, void* lppt) {
  dc_xform xf;
  if (!lppt || !dc_xform_of(hdc, &xf)) return 0;
  i32* p = (i32*)lppt;
  p[0] = xf.win_x;
  p[1] = xf.win_y;
  return 1;
}
int TRT_GUEST_ABI trt_OffsetViewportOrgEx(void* hdc, int dx, int dy,
                                          void* lppt) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if (lppt) {
    i32* p = (i32*)lppt;
    p[0] = s->vp_x;
    p[1] = s->vp_y;
  }
  s->vp_x += dx;
  s->vp_y += dy;
  return 1;
}
int TRT_GUEST_ABI trt_OffsetWindowOrgEx(void* hdc, int dx, int dy,
                                        void* lppt) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if (lppt) {
    i32* p = (i32*)lppt;
    p[0] = s->win_x;
    p[1] = s->win_y;
  }
  s->win_x += dx;
  s->win_y += dy;
  return 1;
}
int TRT_GUEST_ABI trt_GetViewportExtEx(void* hdc, void* lpsz) {
  dc_xform xf;
  if (!lpsz || !dc_xform_of(hdc, &xf)) return 0;
  i32* p = (i32*)lpsz;
  p[0] = xf.vp_ext_x;
  p[1] = xf.vp_ext_y;
  return 1;
}
int TRT_GUEST_ABI trt_GetWindowExtEx(void* hdc, void* lpsz) {
  dc_xform xf;
  if (!lpsz || !dc_xform_of(hdc, &xf)) return 0;
  i32* p = (i32*)lpsz;
  p[0] = xf.win_ext_x;
  p[1] = xf.win_ext_y;
  return 1;
}
int TRT_GUEST_ABI trt_SetViewportExtEx(void* hdc, int x, int y, void* lpsz) {
  if (!trt_user32_dc_is_valid(hdc) || x == 0 || y == 0) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if ((s->map_mode ? s->map_mode : 1) == 1) return 0;  // MM_TEXT: ignored
  if (lpsz) {
    i32* p = (i32*)lpsz;
    p[0] = s->vp_ext_x ? s->vp_ext_x : 1;
    p[1] = s->vp_ext_y ? s->vp_ext_y : 1;
  }
  s->vp_ext_x = x;
  s->vp_ext_y = y;
  return 1;
}
int TRT_GUEST_ABI trt_SetWindowExtEx(void* hdc, int x, int y, void* lpsz) {
  if (!trt_user32_dc_is_valid(hdc) || x == 0 || y == 0) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if ((s->map_mode ? s->map_mode : 1) == 1) return 0;  // MM_TEXT: ignored
  if (lpsz) {
    i32* p = (i32*)lpsz;
    p[0] = s->win_ext_x ? s->win_ext_x : 1;
    p[1] = s->win_ext_y ? s->win_ext_y : 1;
  }
  s->win_ext_x = x;
  s->win_ext_y = y;
  return 1;
}
int TRT_GUEST_ABI trt_ScaleViewportExtEx(void* hdc, int xn, int xd, int yn,
                                         int yd, void* lpsz) {
  if (!trt_user32_dc_is_valid(hdc) || xd == 0 || yd == 0) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if ((s->map_mode ? s->map_mode : 1) == 1) return 0;
  const i32 ox = s->vp_ext_x ? s->vp_ext_x : 1;
  const i32 oy = s->vp_ext_y ? s->vp_ext_y : 1;
  const i32 nx = xform_scale(ox, xn, xd);
  const i32 ny = xform_scale(oy, yn, yd);
  if (nx == 0 || ny == 0) return 0;
  if (lpsz) {
    i32* p = (i32*)lpsz;
    p[0] = ox;
    p[1] = oy;
  }
  s->vp_ext_x = nx;
  s->vp_ext_y = ny;
  return 1;
}
int TRT_GUEST_ABI trt_ScaleWindowExtEx(void* hdc, int xn, int xd, int yn,
                                       int yd, void* lpsz) {
  if (!trt_user32_dc_is_valid(hdc) || xd == 0 || yd == 0) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if ((s->map_mode ? s->map_mode : 1) == 1) return 0;
  const i32 ox = s->win_ext_x ? s->win_ext_x : 1;
  const i32 oy = s->win_ext_y ? s->win_ext_y : 1;
  const i32 nx = xform_scale(ox, xn, xd);
  const i32 ny = xform_scale(oy, yn, yd);
  if (nx == 0 || ny == 0) return 0;
  if (lpsz) {
    i32* p = (i32*)lpsz;
    p[0] = ox;
    p[1] = oy;
  }
  s->win_ext_x = nx;
  s->win_ext_y = ny;
  return 1;
}
int TRT_GUEST_ABI trt_DPtoLP(void* hdc, void* lppt, int count) {
  dc_xform xf;
  if (!lppt || count < 0 || !dc_xform_of(hdc, &xf)) return 0;
  i32* p = (i32*)lppt;
  for (int i = 0; i < count; ++i) xform_dp_to_lp(xf, &p[2 * i], &p[2 * i + 1]);
  return 1;
}
int TRT_GUEST_ABI trt_LPtoDP(void* hdc, void* lppt, int count) {
  dc_xform xf;
  if (!lppt || count < 0 || !dc_xform_of(hdc, &xf)) return 0;
  i32* p = (i32*)lppt;
  for (int i = 0; i < count; ++i) xform_lp_to_dp(xf, &p[2 * i], &p[2 * i + 1]);
  return 1;
}
int TRT_GUEST_ABI trt_PtVisible(void* hdc, int x, int y) {
  dc_xform xf;
  if (!dc_xform_of(hdc, &xf)) return 0;
  i32 dx = x, dy = y;
  xform_lp_to_dp(xf, &dx, &dy);
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  return trt_raster::clip_visible(hdc, dx, dy) ? 1 : 0;
}
int TRT_GUEST_ABI trt_RectVisible(void* hdc, const void* lprect) {
  dc_xform xf;
  if (!lprect || !dc_xform_of(hdc, &xf)) return 0;
  const i32* r = (const i32*)lprect;
  i32 x1 = r[0], y1 = r[1], x2 = r[2], y2 = r[3];
  xform_lp_to_dp(xf, &x1, &y1);
  xform_lp_to_dp(xf, &x2, &y2);
  if (x2 < x1) { const i32 t = x1; x1 = x2; x2 = t; }
  if (y2 < y1) { const i32 t = y1; y1 = y2; y2 = t; }
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  return trt_raster::clip_rect_visible(hdc, x1, y1, x2, y2) ? 1 : 0;
}
int TRT_GUEST_ABI trt_SetRectRgn(void* hrgn, int l, int t, int r, int b) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return 0;
  rg_set_rect(o, l, t, r, b);
  return 1;
}
u32 TRT_GUEST_ABI trt_GetObjectType(void* h) {
  const u32 v = (u32)(uintptr_t)h;
  if (!v) return 0;
  if (trt_user32_dc_is_valid(h)) return 3;  // OBJ_DC
  // Stock objects (GetStockObject handle encoding).
  if ((v >= 0x80000010u && v <= 0x80000014u) || v == 0x80000005u ||
      v == 0x80000022u)
    return 2;  // OBJ_BRUSH
  if (v == 0x80000006u || v == 0x80000017u || v == 0x80000018u ||
      v == 0x80000023u)
    return 1;  // OBJ_PEN
  if (v == 0x8000001Fu || v == 0x8000000Fu) return 5;    // OBJ_PAL
  if (v >= 0x80000019u && v <= 0x80000021u) return 6;    // OBJ_FONT
  if (v == 0x80000026u) return 7;                        // OBJ_BITMAP
  gdi_obj* o = obj_by_handle(v);
  if (!o) return 0;
  switch (o->type) {
    case TRT_GDI_OBJ_PEN: return 1;
    case TRT_GDI_OBJ_BRUSH: return 2;
    case TRT_GDI_OBJ_PALETTE: return 5;
    case TRT_GDI_OBJ_FONT: return 6;
    case TRT_GDI_OBJ_BITMAP: return 7;
    case TRT_GDI_OBJ_REGION: return 8;
    default: return 0;
  }
}
void* TRT_GUEST_ABI trt_CreateHatchBrush(int style, u32 color) {
  if (style < 0 || style > 5) return nullptr;  // HS_HORIZONTAL..HS_DIAGCROSS
  const int slot = obj_alloc(TRT_GDI_OBJ_BRUSH);
  if (slot < 0) return nullptr;
  g_objs[slot].color = color;
  g_objs[slot].size = 1;  // marker: hatched (GetObjectW reports BS_HATCHED)
  g_objs[slot].data[0] = (u8)style;
  return make_handle(slot);
}
void* TRT_GUEST_ABI trt_CreateDIBitmap(void* hdc, const void* pbmih, u32 init,
                                       const void* bits, const void* pbmi,
                                       u32 usage) {
  (void)hdc; (void)usage;
  if (!pbmih) return nullptr;
  const u8* b = (const u8*)pbmih;
  const i32 w = *(const i32*)(b + 4);
  i32 h = *(const i32*)(b + 8);
  const u16 bpp = *(const u16*)(b + 14);
  if (w <= 0 || h == 0) return nullptr;
  if (h < 0) h = -h;
  void* hbm = trt_CreateBitmap(w, h, 1, bpp ? bpp : 32, nullptr);
  if (!hbm) return nullptr;
  if ((init & 0x4u) /*CBM_INIT*/ && bits) {
    // DIB rows are bottom-up when biHeight is positive; the bitmap buffer
    // is stored top-down, so flip while copying.
    gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
    const i32 src_h = *(const i32*)(b + 8);
    const u16 use_bpp = bpp ? bpp : 32;
    const size_t stride = (((size_t)w * use_bpp + 31) / 32) * 4;
    if (o && o->bm_bits) {
      for (i32 row = 0; row < h; ++row) {
        const i32 src_row = src_h > 0 ? (h - 1 - row) : row;
        memcpy((u8*)o->bm_bits + stride * (size_t)row,
               (const u8*)bits + stride * (size_t)src_row, stride);
      }
    }
    (void)pbmi;
  }
  return hbm;
}
void* TRT_GUEST_ABI trt_CopyMetaFileA(void* hmf, const char* filename) {
  (void)filename;
  // No metafile objects exist in this bridge (no CreateMetaFile), so any
  // handle a guest presents is not one of ours: NULL is the real answer
  // for an invalid HMETAFILE, named in the log.
  char line[128];
  snprintf(line, sizeof(line),
           "gdi32: CopyMetaFileA(hmf=%p) -> NULL (no metafile objects)", hmf);
  log_line(line);
  return nullptr;
}
void* TRT_GUEST_ABI trt_CopyMetaFileW(void* hmf, const u16* filename) {
  (void)filename;
  return trt_CopyMetaFileA(hmf, nullptr);
}
int TRT_GUEST_ABI trt_Escape(void* hdc, int code, int cb_in, const void* in,
                             int cb_out, void* out) {
  (void)cb_in; (void)in; (void)cb_out; (void)out;
  if (!trt_user32_dc_is_valid(hdc)) return -1;  // SP_ERROR
  // QUERYESCSUPPORT (8) and every device escape: not supported, which is
  // exactly what the return value 0 means for Escape.
  char line[96];
  snprintf(line, sizeof(line), "gdi32: Escape(code=%d) -> 0 (not supported)",
           code);
  log_line(line);
  return 0;
}
namespace {
// The 256-entry system palette model: 10 static + 216 halftone cube +
// 10 static, with the remaining 20 as a grey ramp (documented model; the
// console has no palette hardware to read back).
void system_palette_entry(u32 i, u8 rgb[3]) {
  static const u8 k_first[10][3] = {
      {0, 0, 0},       {128, 0, 0},   {0, 128, 0},   {128, 128, 0},
      {0, 0, 128},     {128, 0, 128}, {0, 128, 128}, {192, 192, 192},
      {192, 220, 192}, {166, 202, 240}};
  static const u8 k_last[10][3] = {
      {255, 251, 240}, {160, 160, 164}, {128, 128, 128}, {255, 0, 0},
      {0, 255, 0},     {255, 255, 0},   {0, 0, 255},     {255, 0, 255},
      {0, 255, 255},   {255, 255, 255}};
  if (i < 10) { memcpy(rgb, k_first[i], 3); return; }
  if (i >= 246) { memcpy(rgb, k_last[i - 246], 3); return; }
  const u32 j = i - 10;
  if (j < 216) {
    static const u8 k_levels[6] = {0, 51, 102, 153, 204, 255};
    rgb[0] = k_levels[j / 36];
    rgb[1] = k_levels[(j / 6) % 6];
    rgb[2] = k_levels[j % 6];
    return;
  }
  const u8 g = (u8)((j - 216) * 255 / 19);
  rgb[0] = rgb[1] = rgb[2] = g;
}
}  // namespace
u32 TRT_GUEST_ABI trt_GetSystemPaletteEntries(void* hdc, u32 start, u32 count,
                                              void* entries) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  if (start >= 256) return 0;
  u32 n = 256 - start;
  if (count < n) n = count;
  if (!entries) return n;
  u8* p = (u8*)entries;  // PALETTEENTRY: peRed, peGreen, peBlue, peFlags
  for (u32 i = 0; i < n; ++i) {
    system_palette_entry(start + i, p + i * 4);
    p[i * 4 + 3] = 0;
  }
  return n;
}
u32 TRT_GUEST_ABI trt_GetNearestPaletteIndex(void* hpal, u32 color) {
  const i32 r = (i32)(color & 0xFFu);
  const i32 g = (i32)((color >> 8) & 0xFFu);
  const i32 b = (i32)((color >> 16) & 0xFFu);
  auto dist = [&](i32 er, i32 eg, i32 eb) {
    const i32 dr = r - er, dg = g - eg, db = b - eb;
    return dr * dr + dg * dg + db * db;
  };
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hpal);
  if (o && o->type == TRT_GDI_OBJ_PALETTE) {
    if (o->pal_count == 0) return (u32)-1;  // CLR_INVALID
    u32 best = 0;
    i32 best_d = 0x7FFFFFFF;
    for (u32 i = 0; i < o->pal_count; ++i) {
      const u32 e = o->pal_entries[i];
      const i32 d = dist((i32)(e & 0xFFu), (i32)((e >> 8) & 0xFFu),
                         (i32)((e >> 16) & 0xFFu));
      if (d < best_d) { best_d = d; best = i; }
    }
    return best;
  }
  const u32 v = (u32)(uintptr_t)hpal;
  if (v == 0x8000001Fu || v == 0x8000000Fu) {  // DEFAULT_PALETTE
    u32 best = 0;
    i32 best_d = 0x7FFFFFFF;
    for (u32 i = 0; i < 256; ++i) {
      u8 rgb[3];
      system_palette_entry(i, rgb);
      const i32 d = dist(rgb[0], rgb[1], rgb[2]);
      if (d < best_d) { best_d = d; best = i; }
    }
    return best;
  }
  return (u32)-1;  // CLR_INVALID
}
// Defined further down (Polyline) and just above it (dc_argb); the path
// replay needs both.
int TRT_GUEST_ABI trt_Polyline(void* hdc, const void* apt, int cpt);
static inline u32 dc_argb(u32 colorref);

// Flatten a recorded path into (x,y) pairs plus per-subpath vertex counts, in
// device units (the viewport origin is applied here, once).
static void path_collect(path_rec* p, void* hdc, std::vector<i32>& xy,
                         std::vector<int>& counts) {
  xy.clear();
  counts.clear();
  if (!p) return;
  int cur = -1;
  for (const path_vertex& v : p->v) {
    if (v.flags & PATH_START) {
      counts.push_back(0);
      cur = (int)counts.size() - 1;
    }
    if (cur < 0) continue;
    i32 x = v.x, y = v.y;
    dc_translate(hdc, &x, &y);
    xy.push_back(x);
    xy.push_back(y);
    counts[(size_t)cur]++;
  }
}

static bool path_has_close(const path_rec* p) {
  for (const path_vertex& v : p->v)
    if (v.flags & PATH_CLOSE) return true;
  return false;
}

// ---- BeginPath: record geometry instead of painting it --------------------
int TRT_GUEST_ABI trt_BeginPath(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: BeginPath -> 0 (not a user32 DC)");
    return 0;
  }
  path_rec* p = path_find(hdc, true);
  if (!p) return 0;
  p->v.clear();
  p->open = true;
  p->closed = false;
  char line[128];
  snprintf(line, sizeof(line), "gdi32: BeginPath on DC %p (recording)", hdc);
  log_line(line);
  return 1;
}

int TRT_GUEST_ABI trt_EndPath(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->open) {
    log_line("gdi32: EndPath -> 0 (no BeginPath on this DC)");
    return 0;
  }
  p->open = false;
  p->closed = !p->v.empty();
  if (!p->closed) {
    log_line("gdi32: EndPath recorded an empty path -> 0");
    return 0;
  }
  size_t subs = 0;
  for (const path_vertex& v : p->v)
    if (v.flags & PATH_START) ++subs;
  char line[160];
  snprintf(line, sizeof(line),
           "gdi32: EndPath recorded %zu vertices in %zu subpath(s)", p->v.size(),
           subs);
  log_line(line);
  return 1;
}

int TRT_GUEST_ABI trt_AbortPath(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (p) {
    p->v.clear();
    p->open = false;
    p->closed = false;
  }
  log_line("gdi32: AbortPath discarded the recorded path");
  return 1;
}

int TRT_GUEST_ABI trt_CloseFigure(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->open || p->v.empty()) {
    log_line("gdi32: CloseFigure -> 0 (no open path)");
    return 0;
  }
  path_close(p);
  return 1;
}

// GetPath returns logical POINTs and the parallel PBYTE type array; the caller
// passes both buffers. GDI returns the vertex count, -1 when no path is
// selected into the DC.
int TRT_GUEST_ABI trt_GetPath(void* hdc, void* ppt, void* ptypes, int n) {
  if (!trt_user32_dc_is_valid(hdc)) return -1;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->closed) {
    log_line("gdi32: GetPath -> -1 (no path selected into the DC)");
    return -1;
  }
  const int count = (int)p->v.size();
  if (!ppt || !ptypes || n < count) {
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: GetPath needs %d vertices, caller offered %d", count, n);
    log_line(line);
    return -1;
  }
  i32* pts = (i32*)ppt;
  u8* types = (u8*)ptypes;
  for (int i = 0; i < count; ++i) {
    pts[i * 2] = p->v[(size_t)i].x;
    pts[i * 2 + 1] = p->v[(size_t)i].y;
    u8 t = (p->v[(size_t)i].flags & PATH_START) ? 6 : 2;  // PT_MOVETO/PT_LINETO
    if (p->v[(size_t)i].flags & PATH_CLOSE) t |= 1;       // PT_CLOSEFIGURE
    types[i] = t;
  }
  return count;
}

int TRT_GUEST_ABI trt_FlattenPath(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->closed) {
    log_line("gdi32: FlattenPath -> 0 (no path selected into the DC)");
    return 0;
  }
  // Curves were recorded as polylines already, so there is nothing to flatten.
  return 1;
}

int TRT_GUEST_ABI trt_WidenPath(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  log_line("gdi32: WidenPath -> 0 (pen-outline conversion not implemented: "
           "fail-visible)");
  return 0;
}

int TRT_GUEST_ABI trt_StrokePath(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->closed) {
    log_line("gdi32: StrokePath -> 0 (no path selected into the DC)");
    return 0;
  }
  if (dc_pen_is_null(hdc)) return 1;  // NULL_PEN: path is consumed, nothing paints
  std::vector<i32> xy;
  std::vector<int> counts;
  path_collect(p, hdc, xy, counts);
  if (counts.empty()) return 0;
  trt_raster::stroke_path(hdc, xy.data(), counts.data(), (int)counts.size(),
                          dc_argb(dc_pen_color(hdc)), 1, path_has_close(p));
  return 1;
}

int TRT_GUEST_ABI trt_FillPath(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->closed) {
    log_line("gdi32: FillPath -> 0 (no path selected into the DC)");
    return 0;
  }
  if (dc_brush_is_null(hdc)) return 1;
  std::vector<i32> xy;
  std::vector<int> counts;
  path_collect(p, hdc, xy, counts);
  if (counts.empty()) return 0;
  trt_raster::fill_path(hdc, xy.data(), counts.data(), (int)counts.size(),
                        dc_argb(dc_brush_color(hdc)), p->fill_mode);
  return 1;
}

int TRT_GUEST_ABI trt_StrokeAndFillPath(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  // GDI strokes first, then fills inside the stroke so the fill never covers
  // the outline.
  if (!trt_StrokePath(hdc)) return 0;
  return trt_FillPath(hdc);
}

// SelectClipPath: RGN_AND (1) intersects, RGN_COPY (5) replaces. OR/XOR/DIFF
// would need region algebra on a per-pixel mask; they are named, not guessed.
int TRT_GUEST_ABI trt_SelectClipPath(void* hdc, int mode) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->closed) {
    log_line("gdi32: SelectClipPath -> 0 (no path selected into the DC)");
    return 0;
  }
  const int kAnd = 1, kCopy = 5;
  if (mode != kAnd && mode != kCopy) {
    char line[144];
    snprintf(line, sizeof(line),
             "gdi32: SelectClipPath mode=%d -> 0 (only RGN_AND/RGN_COPY "
             "implemented on the raster clip)",
             mode);
    log_line(line);
    return 0;
  }
  std::vector<i32> xy;
  std::vector<int> counts;
  path_collect(p, hdc, xy, counts);
  if (counts.empty()) return 0;
  if (!trt_raster::clip_path(hdc, xy.data(), counts.data(), (int)counts.size(),
                             p->fill_mode, mode == kAnd)) {
    log_line("gdi32: SelectClipPath -> 0 (raster surface rejected the mask)");
    return 0;
  }
  return 1;
}

int TRT_GUEST_ABI trt_SetPolyFillMode(void* hdc, int mode) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, true);
  if (!p) return 0;
  const int prev = p->fill_mode;
  p->fill_mode = (mode == 2) ? 2 : 1;  // WINDING vs ALTERNATE
  return prev;
}

int TRT_GUEST_ABI trt_GetPolyFillMode(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  return p ? p->fill_mode : 1;
}

// PathToRegion answers with the path's bounding box: a real but coarse region,
// named here so a caller that relies on the exact outline is visible.
int TRT_GUEST_ABI trt_PathToRegion(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->closed) {
    log_line("gdi32: PathToRegion -> NULL (no path selected into the DC)");
    return 0;
  }
  std::vector<i32> xy;
  std::vector<int> counts;
  path_collect(p, hdc, xy, counts);
  if (xy.empty()) return 0;
  i32 l = xy[0], t = xy[1], r = xy[0], b = xy[1];
  for (size_t i = 0; i + 1 < xy.size(); i += 2) {
    if (xy[i] < l) l = xy[i];
    if (xy[i] > r) r = xy[i];
    if (xy[i + 1] < t) t = xy[i + 1];
    if (xy[i + 1] > b) b = xy[i + 1];
  }
  if (counts.size() == 1 && counts[0] >= 3 && counts[0] <= 128) {
    void* hrgn = trt_CreatePolygonRgn(xy.data(), counts[0], p->fill_mode);
    if (hrgn) return (int)(intptr_t)hrgn;
  }
  char line[160];
  snprintf(line, sizeof(line),
           "gdi32: PathToRegion -> bounding box (%d,%d)-(%d,%d) (multi-"
           "subpath or >128 vertices: complex region not representable)",
           l, t, r, b);
  log_line(line);
  return (int)(intptr_t)trt_CreateRectRgn(l, t, r + 1, b + 1);
}

// PolylineTo continues the current position inside an open path.
int TRT_GUEST_ABI trt_PolylineTo(void* hdc, const void* apt, int cpt) {
  if (!trt_user32_dc_is_valid(hdc) || !apt || cpt < 1) {
    log_line("gdi32: PolylineTo -> FALSE (bad DC, NULL points or <1 point)");
    return 0;
  }
  path_rec* p = path_find(hdc, false);
  if (!p || !p->open) return trt_Polyline(hdc, apt, cpt);
  const i32* pt = (const i32*)apt;
  for (int i = 0; i < cpt; ++i) path_to(p, pt[i * 2], pt[i * 2 + 1]);
  return 1;
}

// Cubic Beziers are recorded flattened (16 segments per curve).
static void path_add_bezier(path_rec* p, const i32* pt, int segs) {
  if (!p || !pt) return;
  float x0 = (float)p->cur_x, y0 = (float)p->cur_y;
  for (int s = 0; s < segs; ++s) {
    const float x1 = (float)pt[s * 6 + 0], y1 = (float)pt[s * 6 + 1];
    const float x2 = (float)pt[s * 6 + 2], y2 = (float)pt[s * 6 + 3];
    const float x3 = (float)pt[s * 6 + 4], y3 = (float)pt[s * 6 + 5];
    const int steps = 16;
    for (int i = 1; i <= steps; ++i) {
      const float t = (float)i / (float)steps, u = 1.0f - t;
      const float bx = u * u * u * x0 + 3.0f * u * u * t * x1 +
                     3.0f * u * t * t * x2 + t * t * t * x3;
      const float by = u * u * u * y0 + 3.0f * u * u * t * y1 +
                     3.0f * u * t * t * y2 + t * t * t * y3;
      path_to(p, (i32)(bx + 0.5f), (i32)(by + 0.5f));
    }
    x0 = x3;
    y0 = y3;
  }
}

int TRT_GUEST_ABI trt_PolyBezier(void* hdc, const void* apt, u32 cpt) {
  if (!trt_user32_dc_is_valid(hdc) || !apt || cpt < 4 || (cpt - 1) % 3 != 0) {
    log_line("gdi32: PolyBezier -> FALSE (needs 1 + 3n points)");
    return 0;
  }
  const i32* pt = (const i32*)apt;
  path_rec* p = path_find(hdc, true);
  const bool rec = p && p->open;
  const int segs = (int)((cpt - 1) / 3);
  if (rec) {
    path_start(p, pt[0], pt[1]);
    path_add_bezier(p, pt + 2, segs);
    return 1;
  }
  // Not recording: draw the flattened curve straight onto the surface.
  if (dc_pen_is_null(hdc)) return 1;
  std::vector<i32> flat;
  flat.push_back(pt[0]);
  flat.push_back(pt[1]);
  for (int s = 0; s < segs; ++s) {
    const float x0 = (float)flat[flat.size() - 2], y0 = (float)flat[flat.size() - 1];
    const float x1 = (float)pt[2 + s * 6 + 0], y1 = (float)pt[2 + s * 6 + 1];
    const float x2 = (float)pt[2 + s * 6 + 2], y2 = (float)pt[2 + s * 6 + 3];
    const float x3 = (float)pt[2 + s * 6 + 4], y3 = (float)pt[2 + s * 6 + 5];
    const int steps = 16;
    for (int i = 1; i <= steps; ++i) {
      const float t = (float)i / (float)steps, u = 1.0f - t;
      flat.push_back((i32)(u * u * u * x0 + 3.0f * u * u * t * x1 +
                           3.0f * u * t * t * x2 + t * t * t * x3));
      flat.push_back((i32)(u * u * u * y0 + 3.0f * u * u * t * y1 +
                           3.0f * u * t * t * y2 + t * t * t * y3));
    }
  }
  const u32 col = dc_pen_color(hdc);
  for (size_t i = 0; i + 3 < flat.size(); i += 2) {
    int ax = flat[i], ay = flat[i + 1], bx = flat[i + 2], by = flat[i + 3];
    dc_translate(hdc, &ax, &ay);
    dc_translate(hdc, &bx, &by);
    trt_raster::line(hdc, ax, ay, bx, by, col, 1);
  }
  return 1;
}

int TRT_GUEST_ABI trt_PolyBezierTo(void* hdc, const void* apt, u32 cpt) {
  if (!trt_user32_dc_is_valid(hdc) || !apt || cpt < 3 || cpt % 3 != 0) {
    log_line("gdi32: PolyBezierTo -> FALSE (needs 3n points)");
    return 0;
  }
  path_rec* p = path_find(hdc, false);
  if (!p || !p->open) {
    log_line("gdi32: PolyBezierTo -> FALSE (no open path)");
    return 0;
  }
  path_add_bezier(p, (const i32*)apt, (int)(cpt / 3));
  return 1;
}

int TRT_GUEST_ABI trt_MoveToEx(void* hdc, int x, int y, void* lppt) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: MoveToEx -> FALSE (not a user32 DC)");
    return 0;
  }
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if (lppt) {
    i32* p = (i32*)lppt;
    p[0] = s->cur_x;
    p[1] = s->cur_y;
  }
  s->cur_x = x;
  s->cur_y = y;
  path_rec* pr = path_find(hdc, false);
  if (pr && pr->open) path_start(pr, x, y);  // BeginPath: subpath start
  return 1;
}
int TRT_GUEST_ABI trt_LineTo(void* hdc, int x, int y) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: LineTo -> FALSE (not a user32 DC)");
    return 0;
  }
  i32 x0 = 0, y0 = 0;
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_selection* s = dc_sel(hdc, true);
    if (!s) return 0;
    x0 = s->cur_x;
    y0 = s->cur_y;
    s->cur_x = x;
    s->cur_y = y;
  }
  if (path_recording(hdc)) {  // BeginPath: line goes into the path
    path_to(path_find(hdc, false), x, y);
    return 1;
  }
  if (dc_pen_is_null(hdc)) return 1;  // NULL_PEN: position moves, nothing paints
  int dx0 = x0, dy0 = y0, dx1 = x, dy1 = y;
  dc_translate(hdc, &dx0, &dy0);
  dc_translate(hdc, &dx1, &dy1);
  trt_raster::line(hdc, dx0, dy0, dx1, dy1, dc_pen_color(hdc), 1);
  return 1;
}
int TRT_GUEST_ABI trt_Rectangle(void* hdc, int l, int t, int r, int b) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: Rectangle -> FALSE (not a user32 DC)");
    return 0;
  }
  if (path_recording(hdc)) {  // BeginPath: the rect becomes a closed subpath
    path_record_rect(path_find(hdc, false), l, t, r, b);
    return 1;
  }
  dc_translate(hdc, &l, &t);
  dc_translate(hdc, &r, &b);
  if (!dc_brush_is_null(hdc)) trt_raster::fill(hdc, l, t, r, b, dc_brush_color(hdc));
  if (!dc_pen_is_null(hdc)) trt_raster::frame(hdc, l, t, r, b, dc_pen_color(hdc), 1);
  return 1;
}
int TRT_GUEST_ABI trt_Ellipse(void* hdc, int l, int t, int r, int b) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: Ellipse -> FALSE (not a user32 DC)");
    return 0;
  }
  if (path_recording(hdc)) {
    path_record_ellipse(path_find(hdc, false), l, t, r, b);
    return 1;
  }
  dc_translate(hdc, &l, &t);
  dc_translate(hdc, &r, &b);
  if (dc_brush_is_null(hdc) && dc_pen_is_null(hdc)) return 1;
  const bool filled = !dc_brush_is_null(hdc);
  trt_raster::ellipse(hdc, l, t, r, b,
                      filled ? dc_brush_color(hdc) : dc_pen_color(hdc),
                      filled && !dc_pen_is_null(hdc) ? 2 : 1, filled);
  if (filled && !dc_pen_is_null(hdc))
    trt_raster::ellipse(hdc, l, t, r, b, dc_pen_color(hdc), 1, false);
  return 1;
}
int TRT_GUEST_ABI trt_Polygon(void* hdc, const void* apt, int cpt) {
  if (!trt_user32_dc_is_valid(hdc) || !apt || cpt < 2) {
    log_line("gdi32: Polygon -> FALSE (bad DC, NULL points or <2 points)");
    return 0;
  }
  const i32* pt = (const i32*)apt;  // POINT { LONG x, y }
  if (path_recording(hdc)) {
    path_rec* pr = path_find(hdc, false);
    path_start(pr, pt[0], pt[1]);
    for (int i = 1; i < cpt; ++i) path_to(pr, pt[i * 2], pt[i * 2 + 1]);
    path_close(pr);
    return 1;
  }
  std::vector<i32> xy((size_t)cpt * 2);
  for (int i = 0; i < cpt; ++i) {
    xy[(size_t)i * 2] = pt[i * 2];
    xy[(size_t)i * 2 + 1] = pt[i * 2 + 1];
    dc_translate(hdc, &xy[(size_t)i * 2], &xy[(size_t)i * 2 + 1]);
  }
  if (!dc_brush_is_null(hdc))
    trt_raster::polygon(hdc, xy.data(), cpt, dc_brush_color(hdc), 1, true);
  if (!dc_pen_is_null(hdc))
    trt_raster::polygon(hdc, xy.data(), cpt, dc_pen_color(hdc), 1, false);
  return 1;
}
int TRT_GUEST_ABI trt_Polyline(void* hdc, const void* apt, int cpt) {
  if (!trt_user32_dc_is_valid(hdc) || !apt || cpt < 2) {
    log_line("gdi32: Polyline -> FALSE (bad DC, NULL points or <2 points)");
    return 0;
  }
  if (path_recording(hdc)) {
    path_rec* pr = path_find(hdc, false);
    const i32* rp = (const i32*)apt;
    for (int i = 0; i < cpt; ++i) path_to(pr, rp[i * 2], rp[i * 2 + 1]);
    return 1;
  }
  if (dc_pen_is_null(hdc)) return 1;
  const i32* pt = (const i32*)apt;
  const u32 col = dc_pen_color(hdc);
  for (int i = 0; i + 1 < cpt; ++i) {
    int x0 = pt[i * 2], y0 = pt[i * 2 + 1];
    int x1 = pt[(i + 1) * 2], y1 = pt[(i + 1) * 2 + 1];
    dc_translate(hdc, &x0, &y0);
    dc_translate(hdc, &x1, &y1);
    trt_raster::line(hdc, x0, y0, x1, y1, col, 1);
  }
  return 1;
}
// COLORREF 0x00BBGGRR -> 0xAARRGGBB for the raster's alpha-aware primitives.
static inline u32 dc_argb(u32 colorref) {
  return 0xFF000000u | ((colorref & 0xFFu) << 16) | (colorref & 0x00FF00u) |
         ((colorref >> 16) & 0xFFu);
}

int TRT_GUEST_ABI trt_RoundRect(void* hdc, int l, int t, int r, int b, int w,
                                int h) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: RoundRect -> FALSE (not a user32 DC)");
    return 0;
  }
  if (path_recording(hdc)) {
    path_record_round_rect(path_find(hdc, false), l, t, r, b, w, h);
    return 1;
  }
  dc_translate(hdc, &l, &t);
  dc_translate(hdc, &r, &b);
  if (dc_brush_is_null(hdc) && dc_pen_is_null(hdc)) return 1;
  // Real elliptical corners: the corner ellipse is w x h, centered on the
  // rectangle corner (GDI semantics).
  const i32 ew = w > 0 ? w : 1;
  const i32 eh = h > 0 ? h : 1;
  const bool filled = !dc_brush_is_null(hdc);
  if (filled)
    trt_raster::round_rect(hdc, l, t, r, b, ew, eh,
                           dc_argb(dc_brush_color(hdc)), 1, true);
  if (!dc_pen_is_null(hdc))
    trt_raster::round_rect(hdc, l, t, r, b, ew, eh, dc_argb(dc_pen_color(hdc)),
                           1, false);
  return 1;
}
// ---- arcs -----------------------------------------------------------------
// GDI Arc/Pie/Chord take two radial points on the bounding ellipse. mode:
// 0 = Arc (outline), 1 = Pie (filled wedge), 2 = Chord (filled segment).
static int arc_common(void* hdc, int l, int t, int r, int b, int sx, int sy,
                      int ex, int ey, int mode) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: Arc/Pie/Chord -> FALSE (not a user32 DC)");
    return 0;
  }
  if (path_recording(hdc)) {
    path_record_arc(path_find(hdc, false), l, t, r, b, sx, sy, ex, ey, mode);
    return 1;
  }
  dc_translate(hdc, &l, &t);
  dc_translate(hdc, &r, &b);
  dc_translate(hdc, &sx, &sy);
  dc_translate(hdc, &ex, &ey);
  if (dc_brush_is_null(hdc) && dc_pen_is_null(hdc)) return 1;
  // Arc is an outline only; Pie/Chord fill with the brush and then outline the
  // curved edge with the pen.
  if (mode == 0 || dc_brush_is_null(hdc)) {
    const u32 pen = dc_pen_is_null(hdc) ? dc_brush_color(hdc) : dc_pen_color(hdc);
    trt_raster::arc(hdc, l, t, r, b, sx, sy, ex, ey, dc_argb(pen), 1,
                    mode == 0 ? 0 : mode);
  } else {
    trt_raster::arc(hdc, l, t, r, b, sx, sy, ex, ey,
                    dc_argb(dc_brush_color(hdc)), 1, mode);
  }
  if (mode != 0 && !dc_pen_is_null(hdc))
    trt_raster::arc(hdc, l, t, r, b, sx, sy, ex, ey, dc_argb(dc_pen_color(hdc)),
                    1, 0);
  return 1;
}
int TRT_GUEST_ABI trt_Arc(void* hdc, int l, int t, int r, int b, int sx, int sy,
                          int ex, int ey) {
  return arc_common(hdc, l, t, r, b, sx, sy, ex, ey, 0);
}
int TRT_GUEST_ABI trt_Pie(void* hdc, int l, int t, int r, int b, int sx, int sy,
                          int ex, int ey) {
  return arc_common(hdc, l, t, r, b, sx, sy, ex, ey, 1);
}
int TRT_GUEST_ABI trt_Chord(void* hdc, int l, int t, int r, int b, int sx,
                            int sy, int ex, int ey) {
  return arc_common(hdc, l, t, r, b, sx, sy, ex, ey, 2);
}
// ---- MaskBlt / PlgBlt / FloodFill / AngleArc / ArcTo / PolyDraw ----------
// R17 gdi32 remainder slice. Each of these is real where the raster
// surface supports it and fails named where it does not; none of them
// returns TRUE for pixels that were never drawn.
namespace {
// Resolve a MaskBlt/PlgBlt mask bitmap to its 1bpp bits. A NULL mask is
// legal (foreground everywhere); a non-bitmap or non-monochrome handle is
// not, and must not be treated as "no mask".
bool mask_bitmap(void* hbm, const char* fn, const u8** bits, i32* w, i32* h,
                 i32* stride) {
  *bits = nullptr; *w = 0; *h = 0; *stride = 0;
  if (!hbm) return true;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP || !o->bm_bits) {
    char line[144];
    snprintf(line, sizeof(line),
             "gdi32: %s -> FALSE (mask handle %p is not a bitmap)", fn, hbm);
    log_line(line);
    return false;
  }
  if (o->bm_bpp != 1) {
    char line[144];
    snprintf(line, sizeof(line),
             "gdi32: %s -> FALSE (mask bitmap is %u bpp, want monochrome)",
             fn, o->bm_bpp);
    log_line(line);
    return false;
  }
  *bits = (const u8*)o->bm_bits;
  *w = o->bm_w;
  *h = o->bm_h;
  *stride = (i32)((((size_t)o->bm_w + 31) / 32) * 4);
  return true;
}

void dc_cur_get(void* hdc, i32* x, i32* y) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  *x = s ? s->cur_x : 0;
  *y = s ? s->cur_y : 0;
}
void dc_cur_set(void* hdc, i32 x, i32 y) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (s) { s->cur_x = x; s->cur_y = y; }
}
// One pen line in logical units (viewport origin applied once).
void draw_pen_line(void* hdc, i32 x0, i32 y0, i32 x1, i32 y1) {
  if (dc_pen_is_null(hdc)) return;
  dc_translate(hdc, &x0, &y0);
  dc_translate(hdc, &x1, &y1);
  trt_raster::line(hdc, x0, y0, x1, y1, dc_pen_color(hdc), 1);
}
}  // namespace

int TRT_GUEST_ABI trt_MaskBlt(void* hdc, int x, int y, int cx, int cy,
                              void* hdcSrc, int sx, int sy, void* hbmMask,
                              int mx, int my, u32 rop4) {
  if (!trt_user32_dc_is_valid(hdc) || !trt_user32_dc_is_valid(hdcSrc)) {
    log_line("gdi32: MaskBlt -> FALSE (destination or source is not a DC)");
    return 0;
  }
  const u8* bits; i32 mw, mh, stride;
  if (!mask_bitmap(hbmMask, "MaskBlt", &bits, &mw, &mh, &stride)) return 0;
  if (!trt_raster::mask_blit(hdc, x, y, cx, cy, hdcSrc, sx, sy, bits, mw, mh,
                             stride, mx, my, rop4, dc_brush_color(hdc))) {
    char line[160];
    snprintf(line, sizeof(line),
             "gdi32: MaskBlt -> FALSE (ROP4 0x%x half not implemented by "
             "the raster surface)", rop4);
    log_line(line);
    return 0;
  }
  char done[144];
  snprintf(done, sizeof(done), "gdi32: MaskBlt %dx%d @(%d,%d) rop4=0x%x (drawn)",
           cx, cy, x, y, rop4);
  log_line(done);
  return 1;
}

int TRT_GUEST_ABI trt_PlgBlt(void* hdc, const void* lpPoint, void* hdcSrc,
                             int sx, int sy, int cx, int cy, void* hbmMask,
                             int mx, int my) {
  if (!trt_user32_dc_is_valid(hdc) || !trt_user32_dc_is_valid(hdcSrc) ||
      !lpPoint) {
    log_line("gdi32: PlgBlt -> FALSE (bad DC or NULL parallelogram points)");
    return 0;
  }
  const u8* bits; i32 mw, mh, stride;
  if (!mask_bitmap(hbmMask, "PlgBlt", &bits, &mw, &mh, &stride)) return 0;
  if (!trt_raster::plg_blit(hdc, (const i32*)lpPoint, hdcSrc, sx, sy, cx, cy,
                            bits, mw, mh, stride, mx, my)) {
    log_line("gdi32: PlgBlt -> FALSE (degenerate parallelogram or empty "
             "source rectangle)");
    return 0;
  }
  char done[144];
  snprintf(done, sizeof(done), "gdi32: PlgBlt %dx%d source (drawn)", cx, cy);
  log_line(done);
  return 1;
}

int TRT_GUEST_ABI trt_ExtFloodFill(void* hdc, int x, int y, u32 color,
                                   u32 type) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: ExtFloodFill -> FALSE (not a user32 DC)");
    return 0;
  }
  if (type != 0 && type != 1) {  // FLOODFILLBORDER / FLOODFILLSURFACE
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: ExtFloodFill type=%u -> FALSE (want 0 border / 1 "
             "surface)", type);
    log_line(line);
    return 0;
  }
  if (dc_brush_is_null(hdc)) return 1;  // NULL_BRUSH paints nothing, legally
  int dx = x, dy = y;
  dc_translate(hdc, &dx, &dy);
  if (!trt_raster::flood_fill(hdc, dx, dy, color, dc_brush_color(hdc),
                              (int)type)) {
    char line[160];
    snprintf(line, sizeof(line),
             "gdi32: ExtFloodFill(%d,%d) -> FALSE (seed outside the "
             "surface/clip or on the boundary colour)", x, y);
    log_line(line);
    return 0;
  }
  return 1;
}

int TRT_GUEST_ABI trt_FloodFill(void* hdc, int x, int y, u32 color) {
  // FloodFill is the border form: fill until the boundary colour.
  return trt_ExtFloodFill(hdc, x, y, color, 0);
}

int TRT_GUEST_ABI trt_AngleArc(void* hdc, int x, int y, u32 radius,
                               float start_angle, float sweep_angle) {
  if (!trt_user32_dc_is_valid(hdc) || radius == 0) {
    log_line("gdi32: AngleArc -> FALSE (bad DC or zero radius)");
    return 0;
  }
  const double kDeg = 3.141592653589793 / 180.0;
  const double a0 = (double)start_angle * kDeg;
  const double a1 = ((double)start_angle + (double)sweep_angle) * kDeg;
  // Angles are degrees counter-clockwise from the +x axis (y up in the
  // angle convention, so the start point is above the centre at 90 deg).
  const i32 sx = x + (i32)lround((double)radius * cos(a0));
  const i32 sy = y - (i32)lround((double)radius * sin(a0));
  const i32 ex = x + (i32)lround((double)radius * cos(a1));
  const i32 ey = y - (i32)lround((double)radius * sin(a1));
  i32 cur_x, cur_y;
  dc_cur_get(hdc, &cur_x, &cur_y);
  const int steps = (int)(radius > 720 ? 720 : radius < 16 ? 16 : radius);
  if (path_recording(hdc)) {
    path_rec* p = path_find(hdc, false);
    path_to(p, sx, sy);  // line from the current position to the arc start
    for (int i = 1; i <= steps; ++i) {
      const double a = a0 + (a1 - a0) * (double)i / (double)steps;
      path_to(p, x + (i32)lround((double)radius * cos(a)),
              y - (i32)lround((double)radius * sin(a)));
    }
  } else {
    draw_pen_line(hdc, cur_x, cur_y, sx, sy);
    i32 px = sx, py = sy;
    for (int i = 1; i <= steps; ++i) {
      const double a = a0 + (a1 - a0) * (double)i / (double)steps;
      const i32 nx = x + (i32)lround((double)radius * cos(a));
      const i32 ny = y - (i32)lround((double)radius * sin(a));
      draw_pen_line(hdc, px, py, nx, ny);
      px = nx; py = ny;
    }
  }
  dc_cur_set(hdc, ex, ey);
  return 1;
}

int TRT_GUEST_ABI trt_ArcTo(void* hdc, int l, int t, int r, int b, int sx,
                            int sy, int ex, int ey) {
  if (!trt_user32_dc_is_valid(hdc) || r <= l || b <= t) {
    log_line("gdi32: ArcTo -> FALSE (bad DC or empty bounding rectangle)");
    return 0;
  }
  // The arc starts where the radial line centre->(sx,sy) meets the ellipse
  // and ends where centre->(ex,ey) meets it; a line joins the current
  // position to the start, and the current position ends at the arc end.
  const double cx = ((double)l + (double)r) / 2.0;
  const double cy = ((double)t + (double)b) / 2.0;
  const double rx = ((double)r - (double)l) / 2.0;
  const double ry = ((double)b - (double)t) / 2.0;
  auto on_ellipse = [&](int px, int py, i32* ox, i32* oy) {
    const double dx = ((double)px - cx) / rx;
    const double dy = ((double)py - cy) / ry;
    const double len = sqrt(dx * dx + dy * dy);
    if (len == 0.0) { *ox = (i32)(cx + rx); *oy = (i32)cy; return; }
    *ox = (i32)lround(cx + rx * dx / len);
    *oy = (i32)lround(cy + ry * dy / len);
  };
  i32 start_x, start_y, end_x, end_y;
  on_ellipse(sx, sy, &start_x, &start_y);
  on_ellipse(ex, ey, &end_x, &end_y);
  i32 cur_x, cur_y;
  dc_cur_get(hdc, &cur_x, &cur_y);
  if (!path_recording(hdc)) draw_pen_line(hdc, cur_x, cur_y, start_x, start_y);
  const int rc = arc_common(hdc, l, t, r, b, sx, sy, ex, ey, 0);
  if (rc) dc_cur_set(hdc, end_x, end_y);
  return rc;
}

int TRT_GUEST_ABI trt_PolyDraw(void* hdc, const void* apt, const u8* abTypes,
                               int cpt) {
  if (!trt_user32_dc_is_valid(hdc) || !apt || !abTypes || cpt < 1) {
    log_line("gdi32: PolyDraw -> FALSE (bad DC, NULL points/types or <1)");
    return 0;
  }
  // Validate the whole stream first: a bad type mid-array must not leave
  // a half-drawn figure behind a FALSE return.
  // PT_CLOSEFIGURE=1 (flag), PT_LINETO=2, PT_BEZIERTO=4, PT_MOVETO=6.
  for (int i = 0; i < cpt;) {
    const u8 ty = abTypes[i] & 0xFEu;
    if (ty == 6 || ty == 2) { ++i; continue; }
    if (ty == 4) {
      if (i + 2 >= cpt || (abTypes[i + 1] & 0xFEu) != 4 ||
          (abTypes[i + 2] & 0xFEu) != 4) {
        log_line("gdi32: PolyDraw -> FALSE (PT_BEZIERTO needs 3 points)");
        return 0;
      }
      i += 3;
      continue;
    }
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: PolyDraw -> FALSE (unknown point type 0x%x at %d)",
             abTypes[i], i);
    log_line(line);
    return 0;
  }
  const i32* pt = (const i32*)apt;
  const bool rec = path_recording(hdc);
  path_rec* p = rec ? path_find(hdc, false) : nullptr;
  i32 cur_x, cur_y, sub_x, sub_y;
  dc_cur_get(hdc, &cur_x, &cur_y);
  sub_x = cur_x; sub_y = cur_y;
  for (int i = 0; i < cpt;) {
    const u8 raw = abTypes[i];
    const u8 ty = raw & 0xFEu;
    const i32 x = pt[i * 2], y = pt[i * 2 + 1];
    if (ty == 6) {  // PT_MOVETO
      if (rec) path_start(p, x, y);
      cur_x = sub_x = x; cur_y = sub_y = y;
      ++i;
    } else if (ty == 2) {  // PT_LINETO
      if (rec) path_to(p, x, y);
      else draw_pen_line(hdc, cur_x, cur_y, x, y);
      cur_x = x; cur_y = y;
      ++i;
    } else {  // PT_BEZIERTO: three points, curve from the current position
      if (rec) {
        path_add_bezier(p, pt + i * 2, 1);
      } else if (!dc_pen_is_null(hdc)) {
        i32 px = cur_x, py = cur_y;
        const int steps = 16;
        for (int s = 1; s <= steps; ++s) {
          const float t = (float)s / (float)steps, u = 1.0f - t;
          const i32 nx = (i32)(u * u * u * (float)cur_x +
              3.0f * u * u * t * (float)pt[i * 2] +
              3.0f * u * t * t * (float)pt[i * 2 + 2] +
              t * t * t * (float)pt[i * 2 + 4]);
          const i32 ny = (i32)(u * u * u * (float)cur_y +
              3.0f * u * u * t * (float)pt[i * 2 + 1] +
              3.0f * u * t * t * (float)pt[i * 2 + 3] +
              t * t * t * (float)pt[i * 2 + 5]);
          draw_pen_line(hdc, px, py, nx, ny);
          px = nx; py = ny;
        }
      }
      cur_x = pt[i * 2 + 4]; cur_y = pt[i * 2 + 5];
      if (abTypes[i + 2] & 1u) {  // PT_CLOSEFIGURE on the curve end
        if (rec) path_close(p);
        else draw_pen_line(hdc, cur_x, cur_y, sub_x, sub_y);
        cur_x = sub_x; cur_y = sub_y;
      }
      i += 3;
      continue;
    }
    if (raw & 1u) {  // PT_CLOSEFIGURE on the last point of the figure
      if (rec) path_close(p);
      else draw_pen_line(hdc, cur_x, cur_y, sub_x, sub_y);
      cur_x = sub_x; cur_y = sub_y;
    }
  }
  dc_cur_set(hdc, cur_x, cur_y);
  return 1;
}

// ---- tabbed / poly text ---------------------------------------------------
// The embedded face is monospace, so tab stops are exact in character
// cells: a tab advances to the next stop (explicit pixel stops when the
// caller supplies them, else every 8 cells).
namespace {
i32 tabbed_width(void* hdc, const u16* s, int c, int n_tabs,
                 const int* tabs, i32* cell_h) {
  trt_raster::text_style st;
  fill_text_style(hdc, &st);
  if (cell_h) *cell_h = st.height;
  const i32 adv = st.advance > 0 ? st.advance : 8;
  i32 x = 0;
  for (int i = 0; i < c; ++i) {
    if (s[i] != '\t') { x += adv; continue; }
    if (n_tabs == 1 && tabs && tabs[0] > 0) {
      x = (x / tabs[0] + 1) * tabs[0];
    } else if (n_tabs > 1 && tabs) {
      i32 next = -1;
      for (int t = 0; t < n_tabs; ++t)
        if (tabs[t] > x) { next = tabs[t]; break; }
      x = next >= 0 ? next : x + 8 * adv;
    } else {
      x = (x / (8 * adv) + 1) * (8 * adv);
    }
  }
  return x;
}
int tabbed_out_w(void* hdc, int x, int y, const u16* s, int c, int n_tabs,
                 const int* tabs, int tab_origin) {
  if (!trt_user32_dc_is_valid(hdc) || !s) {
    log_line("gdi32: TabbedTextOut -> 0 (bad DC or NULL string)");
    return 0;
  }
  if (c < 0) { c = 0; while (s[c]) ++c; }
  i32 cell_h = 0;
  const i32 width = tabbed_width(hdc, s, c, n_tabs, tabs, &cell_h);
  trt_raster::text_style st;
  fill_text_style(hdc, &st);
  const i32 adv = st.advance > 0 ? st.advance : 8;
  i32 pen = 0;
  int run = 0;
  for (int i = 0; i <= c; ++i) {
    if (i < c && s[i] != '\t') continue;
    if (i > run) {
      if (!textout_w(hdc, x + pen, y, s + run, i - run)) return 0;
      pen += (i - run) * adv;
    }
    if (i < c) {  // the tab: advance pen to the next stop
      const i32 rel = pen - (tab_origin - x);
      i32 next;
      if (n_tabs == 1 && tabs && tabs[0] > 0)
        next = (rel / tabs[0] + 1) * tabs[0];
      else if (n_tabs > 1 && tabs) {
        next = rel + 8 * adv;
        for (int t = 0; t < n_tabs; ++t)
          if (tabs[t] > rel) { next = tabs[t]; break; }
      } else
        next = (rel / (8 * adv) + 1) * (8 * adv);
      pen = next + (tab_origin - x);
      run = i + 1;
    }
  }
  return (int)(((u32)cell_h << 16) | ((u32)width & 0xFFFFu));
}
}  // namespace

int TRT_GUEST_ABI trt_gdi_TabbedTextOutW(void* hdc, int x, int y, const u16* s,
                                     int c, int n_tabs, const int* tabs,
                                     int tab_origin) {
  return tabbed_out_w(hdc, x, y, s, c, n_tabs, tabs, tab_origin);
}
int TRT_GUEST_ABI trt_gdi_TabbedTextOutA(void* hdc, int x, int y, const char* s,
                                     int c, int n_tabs, const int* tabs,
                                     int tab_origin) {
  if (!s) return 0;
  if (c < 0) { c = 0; while (s[c]) ++c; }
  if (c > 4096) c = 4096;
  u16 buf[512];
  u16* wide = c <= 512 ? buf : (u16*)malloc(sizeof(u16) * (size_t)c);
  if (!wide) return 0;
  for (int i = 0; i < c; ++i) wide[i] = (u16)(u8)s[i];
  const int rc = tabbed_out_w(hdc, x, y, wide, c, n_tabs, tabs, tab_origin);
  if (wide != buf) free(wide);
  return rc;
}
u32 TRT_GUEST_ABI trt_gdi_GetTabbedTextExtentW(void* hdc, const u16* s, int c,
                                           int n_tabs, const int* tabs) {
  if (!trt_user32_dc_is_valid(hdc) || !s) return 0;
  if (c < 0) { c = 0; while (s[c]) ++c; }
  i32 cell_h = 0;
  const i32 width = tabbed_width(hdc, s, c, n_tabs, tabs, &cell_h);
  return ((u32)cell_h << 16) | ((u32)width & 0xFFFFu);
}
u32 TRT_GUEST_ABI trt_gdi_GetTabbedTextExtentA(void* hdc, const char* s, int c,
                                           int n_tabs, const int* tabs) {
  if (!s) return 0;
  if (c < 0) { c = 0; while (s[c]) ++c; }
  if (c > 4096) c = 4096;
  u16 buf[512];
  u16* wide = c <= 512 ? buf : (u16*)malloc(sizeof(u16) * (size_t)c);
  if (!wide) return 0;
  for (int i = 0; i < c; ++i) wide[i] = (u16)(u8)s[i];
  const u32 rc = trt_gdi_GetTabbedTextExtentW(hdc, wide, c, n_tabs, tabs);
  if (wide != buf) free(wide);
  return rc;
}

int TRT_GUEST_ABI trt_PolyTextOutW(void* hdc, const void* ppt, int n) {
  if (!trt_user32_dc_is_valid(hdc) || !ppt || n < 1) {
    log_line("gdi32: PolyTextOutW -> FALSE (bad DC, NULL array or <1)");
    return 0;
  }
  // POLYTEXTW (PE64 layout): x,y,n,pad,lpstr,uiFlags,rcl[4],pad,pdx.
  const u8* p = (const u8*)ppt;
  for (int i = 0; i < n; ++i) {
    const u8* e = p + (size_t)i * 56;
    const i32 x = *(const i32*)(e + 0), y = *(const i32*)(e + 4);
    const u32 count = *(const u32*)(e + 8);
    const u16* str = *(u16* const*)(e + 16);
    const u32 flags = *(const u32*)(e + 24);
    const void* rcl = e + 28;
    const int* pdx = *(int* const*)(e + 48);
    if (!str) {
      log_line("gdi32: PolyTextOutW -> FALSE (NULL string in array)");
      return 0;
    }
    if (!trt_ExtTextOutW(hdc, x, y, flags, rcl, str, count, pdx)) return 0;
  }
  return 1;
}
int TRT_GUEST_ABI trt_PolyTextOutA(void* hdc, const void* ppt, int n) {
  if (!trt_user32_dc_is_valid(hdc) || !ppt || n < 1) {
    log_line("gdi32: PolyTextOutA -> FALSE (bad DC, NULL array or <1)");
    return 0;
  }
  const u8* p = (const u8*)ppt;
  for (int i = 0; i < n; ++i) {
    const u8* e = p + (size_t)i * 56;
    const i32 x = *(const i32*)(e + 0), y = *(const i32*)(e + 4);
    const u32 count = *(const u32*)(e + 8);
    const char* str = *(char* const*)(e + 16);
    const u32 flags = *(const u32*)(e + 24);
    const void* rcl = e + 28;
    const int* pdx = *(int* const*)(e + 48);
    if (!str) {
      log_line("gdi32: PolyTextOutA -> FALSE (NULL string in array)");
      return 0;
    }
    if (!trt_ExtTextOutA(hdc, x, y, flags, rcl, str, count, pdx)) return 0;
  }
  return 1;
}

// ---- metafile / printer / ICM: honest named failures ----------------------
// The console has no metafile recorder/player, no printer and no ICM
// colour management. These used to be absent (load-time import failure)
// or, for CreateDC(WINSPOOL), fake-succeed into the display raster. Now
// they resolve and fail by name, so a guest takes its documented
// no-printer / no-metafile / no-profile path.
namespace {
int gdi_named_fail(const char* fn, const char* what, int rc) {
  char line[192];
  snprintf(line, sizeof(line), "gdi32: %s -> %s (%s)", fn,
           rc == -1 ? "SP_ERROR" : rc == 0 ? "FALSE/NULL" : "0", what);
  log_line(line);
  return rc;
}
}  // namespace
#define GDI_NAMED_NULL(fn, what) \
  return (void*)(uintptr_t)gdi_named_fail(fn, what, 0)
#define GDI_NAMED_ZERO(fn, what) return gdi_named_fail(fn, what, 0)
#define GDI_NAMED_SP(fn, what) return gdi_named_fail(fn, what, -1)

void* TRT_GUEST_ABI trt_CreateMetaFileA(const char* f) {
  (void)f; GDI_NAMED_NULL("CreateMetaFileA", "no metafile recording on console");
}
void* TRT_GUEST_ABI trt_CreateMetaFileW(const u16* f) {
  (void)f; GDI_NAMED_NULL("CreateMetaFileW", "no metafile recording on console");
}
void* TRT_GUEST_ABI trt_CloseMetaFile(void* hdc) {
  (void)hdc; GDI_NAMED_NULL("CloseMetaFile", "no metafile DC exists");
}
int TRT_GUEST_ABI trt_DeleteMetaFile(void* hmf) {
  (void)hmf; GDI_NAMED_ZERO("DeleteMetaFile", "no metafile objects exist");
}
void* TRT_GUEST_ABI trt_GetMetaFileA(const char* f) {
  (void)f; GDI_NAMED_NULL("GetMetaFileA", "no metafile playback on console");
}
void* TRT_GUEST_ABI trt_GetMetaFileW(const u16* f) {
  (void)f; GDI_NAMED_NULL("GetMetaFileW", "no metafile playback on console");
}
int TRT_GUEST_ABI trt_PlayMetaFile(void* hdc, void* hmf) {
  (void)hdc; (void)hmf;
  GDI_NAMED_ZERO("PlayMetaFile", "no metafile playback on console");
}
int TRT_GUEST_ABI trt_EnumMetaFile(void* hdc, void* hmf, void* fn, void* lp) {
  (void)hdc; (void)hmf; (void)fn; (void)lp;
  GDI_NAMED_ZERO("EnumMetaFile", "no metafile objects exist");
}
u32 TRT_GUEST_ABI trt_GetMetaFileBitsEx(void* hmf, u32 n, void* bits) {
  (void)hmf; (void)n; (void)bits;
  return (u32)gdi_named_fail("GetMetaFileBitsEx", "no metafile objects exist", 0);
}
void* TRT_GUEST_ABI trt_SetMetaFileBitsEx(u32 n, const u8* bits) {
  (void)n; (void)bits;
  GDI_NAMED_NULL("SetMetaFileBitsEx", "no metafile playback on console");
}
void* TRT_GUEST_ABI trt_CreateEnhMetaFileA(void* hdc, const char* f,
                                           const void* r, const char* d) {
  (void)hdc; (void)f; (void)r; (void)d;
  GDI_NAMED_NULL("CreateEnhMetaFileA", "no metafile recording on console");
}
void* TRT_GUEST_ABI trt_CreateEnhMetaFileW(void* hdc, const u16* f,
                                           const void* r, const u16* d) {
  (void)hdc; (void)f; (void)r; (void)d;
  GDI_NAMED_NULL("CreateEnhMetaFileW", "no metafile recording on console");
}
void* TRT_GUEST_ABI trt_CloseEnhMetaFile(void* hdc) {
  (void)hdc; GDI_NAMED_NULL("CloseEnhMetaFile", "no metafile DC exists");
}
int TRT_GUEST_ABI trt_DeleteEnhMetaFile(void* hemf) {
  (void)hemf; GDI_NAMED_ZERO("DeleteEnhMetaFile", "no metafile objects exist");
}
void* TRT_GUEST_ABI trt_GetEnhMetaFileA(const char* f) {
  (void)f; GDI_NAMED_NULL("GetEnhMetaFileA", "no metafile playback on console");
}
void* TRT_GUEST_ABI trt_GetEnhMetaFileW(const u16* f) {
  (void)f; GDI_NAMED_NULL("GetEnhMetaFileW", "no metafile playback on console");
}
void* TRT_GUEST_ABI trt_CopyEnhMetaFileA(void* hemf, const char* f) {
  (void)hemf; (void)f;
  GDI_NAMED_NULL("CopyEnhMetaFileA", "no metafile objects exist");
}
void* TRT_GUEST_ABI trt_CopyEnhMetaFileW(void* hemf, const u16* f) {
  (void)hemf; (void)f;
  GDI_NAMED_NULL("CopyEnhMetaFileW", "no metafile objects exist");
}
int TRT_GUEST_ABI trt_PlayEnhMetaFile(void* hdc, void* hemf, const void* r) {
  (void)hdc; (void)hemf; (void)r;
  GDI_NAMED_ZERO("PlayEnhMetaFile", "no metafile playback on console");
}
int TRT_GUEST_ABI trt_EnumEnhMetaFile(void* hdc, void* hemf, void* fn,
                                      void* lp, const void* r) {
  (void)hdc; (void)hemf; (void)fn; (void)lp; (void)r;
  GDI_NAMED_ZERO("EnumEnhMetaFile", "no metafile objects exist");
}
u32 TRT_GUEST_ABI trt_GetEnhMetaFileBits(void* hemf, u32 n, u8* bits) {
  (void)hemf; (void)n; (void)bits;
  return (u32)gdi_named_fail("GetEnhMetaFileBits", "no metafile objects exist", 0);
}
void* TRT_GUEST_ABI trt_SetEnhMetaFileBits(u32 n, const u8* bits) {
  (void)n; (void)bits;
  GDI_NAMED_NULL("SetEnhMetaFileBits", "no metafile playback on console");
}
u32 TRT_GUEST_ABI trt_GetEnhMetaFileHeader(void* hemf, u32 n, void* hdr) {
  (void)hemf; (void)n; (void)hdr;
  return (u32)gdi_named_fail("GetEnhMetaFileHeader", "no metafile objects exist", 0);
}
u32 TRT_GUEST_ABI trt_GetEnhMetaFileDescriptionA(void* hemf, u32 n, char* s) {
  (void)hemf; (void)n; (void)s;
  return (u32)gdi_named_fail("GetEnhMetaFileDescriptionA",
                             "no metafile objects exist", 0);
}
u32 TRT_GUEST_ABI trt_GetEnhMetaFileDescriptionW(void* hemf, u32 n, u16* s) {
  (void)hemf; (void)n; (void)s;
  return (u32)gdi_named_fail("GetEnhMetaFileDescriptionW",
                             "no metafile objects exist", 0);
}
u32 TRT_GUEST_ABI trt_GetEnhMetaFilePaletteEntries(void* hemf, u32 n, void* e) {
  (void)hemf; (void)n; (void)e;
  return (u32)gdi_named_fail("GetEnhMetaFilePaletteEntries",
                             "no metafile objects exist", 0);
}
u32 TRT_GUEST_ABI trt_GetWinMetaFileBits(void* hemf, u32 n, u8* bits, int mode,
                                         void* hdc) {
  (void)hemf; (void)n; (void)bits; (void)mode; (void)hdc;
  return (u32)gdi_named_fail("GetWinMetaFileBits", "no metafile objects exist", 0);
}
void* TRT_GUEST_ABI trt_SetWinMetaFileBits(u32 n, const u8* bits, void* hdc,
                                           const void* pict) {
  (void)n; (void)bits; (void)hdc; (void)pict;
  GDI_NAMED_NULL("SetWinMetaFileBits", "no metafile playback on console");
}
int TRT_GUEST_ABI trt_StartDocA(void* hdc, const void* di) {
  (void)hdc; (void)di; GDI_NAMED_SP("StartDocA", "no printer on console");
}
int TRT_GUEST_ABI trt_StartDocW(void* hdc, const void* di) {
  (void)hdc; (void)di; GDI_NAMED_SP("StartDocW", "no printer on console");
}
int TRT_GUEST_ABI trt_StartPage(void* hdc) {
  (void)hdc; GDI_NAMED_SP("StartPage", "no printer on console");
}
int TRT_GUEST_ABI trt_EndPage(void* hdc) {
  (void)hdc; GDI_NAMED_SP("EndPage", "no printer on console");
}
int TRT_GUEST_ABI trt_EndDoc(void* hdc) {
  (void)hdc; GDI_NAMED_SP("EndDoc", "no printer on console");
}
int TRT_GUEST_ABI trt_AbortDoc(void* hdc) {
  (void)hdc; GDI_NAMED_SP("AbortDoc", "no printer on console");
}
int TRT_GUEST_ABI trt_SetAbortProc(void* hdc, void* fn) {
  (void)hdc; (void)fn; GDI_NAMED_ZERO("SetAbortProc", "no printer on console");
}
void* TRT_GUEST_ABI trt_ResetDCA(void* hdc, const void* dm) {
  (void)hdc; (void)dm;
  GDI_NAMED_NULL("ResetDCA", "no printer/device DC to reset on console");
}
void* TRT_GUEST_ABI trt_ResetDCW(void* hdc, const void* dm) {
  (void)hdc; (void)dm;
  GDI_NAMED_NULL("ResetDCW", "no printer/device DC to reset on console");
}
void* TRT_GUEST_ABI trt_CreateColorSpaceA(const void* lcs) {
  (void)lcs; GDI_NAMED_NULL("CreateColorSpaceA", "no ICM on console");
}
void* TRT_GUEST_ABI trt_CreateColorSpaceW(const void* lcs) {
  (void)lcs; GDI_NAMED_NULL("CreateColorSpaceW", "no ICM on console");
}
int TRT_GUEST_ABI trt_DeleteColorSpace(void* hcs) {
  (void)hcs; GDI_NAMED_ZERO("DeleteColorSpace", "no ICM color spaces exist");
}
void* TRT_GUEST_ABI trt_SetColorSpace(void* hdc, void* hcs) {
  (void)hdc; (void)hcs; GDI_NAMED_NULL("SetColorSpace", "no ICM on console");
}
void* TRT_GUEST_ABI trt_GetColorSpace(void* hdc) {
  (void)hdc; GDI_NAMED_NULL("GetColorSpace", "no ICM on console");
}
int TRT_GUEST_ABI trt_GetLogColorSpaceA(void* hcs, void* lcs, u32 n) {
  (void)hcs; (void)lcs; (void)n;
  GDI_NAMED_ZERO("GetLogColorSpaceA", "no ICM color spaces exist");
}
int TRT_GUEST_ABI trt_GetLogColorSpaceW(void* hcs, void* lcs, u32 n) {
  (void)hcs; (void)lcs; (void)n;
  GDI_NAMED_ZERO("GetLogColorSpaceW", "no ICM color spaces exist");
}
int TRT_GUEST_ABI trt_CheckColorsInGamut(void* hdc, void* rgb, void* res,
                                         u32 n) {
  (void)hdc; (void)rgb; (void)res; (void)n;
  GDI_NAMED_ZERO("CheckColorsInGamut", "no ICM gamut checking on console");
}
int TRT_GUEST_ABI trt_EnumICMProfilesA(void* hdc, void* fn, void* lp) {
  (void)hdc; (void)fn; (void)lp;
  return gdi_named_fail("EnumICMProfilesA", "no ICM profiles on console", -1);
}
int TRT_GUEST_ABI trt_EnumICMProfilesW(void* hdc, void* fn, void* lp) {
  (void)hdc; (void)fn; (void)lp;
  return gdi_named_fail("EnumICMProfilesW", "no ICM profiles on console", -1);
}
int TRT_GUEST_ABI trt_UpdateICMRegKeyA(u32 r, char* a, char* b, u32 cmd) {
  (void)r; (void)a; (void)b; (void)cmd;
  GDI_NAMED_ZERO("UpdateICMRegKeyA", "no ICM profile registry on console");
}
int TRT_GUEST_ABI trt_UpdateICMRegKeyW(u32 r, u16* a, u16* b, u32 cmd) {
  (void)r; (void)a; (void)b; (void)cmd;
  GDI_NAMED_ZERO("UpdateICMRegKeyW", "no ICM profile registry on console");
}
int TRT_GUEST_ABI trt_SetICMProfileA(void* hdc, char* f) {
  (void)hdc; (void)f; GDI_NAMED_ZERO("SetICMProfileA", "no ICM on console");
}
int TRT_GUEST_ABI trt_SetICMProfileW(void* hdc, u16* f) {
  (void)hdc; (void)f; GDI_NAMED_ZERO("SetICMProfileW", "no ICM on console");
}
int TRT_GUEST_ABI trt_ColorMatchToTarget(void* hdc, void* htarget, u32 act) {
  (void)hdc; (void)htarget; (void)act;
  GDI_NAMED_ZERO("ColorMatchToTarget", "no ICM colour matching on console");
}
int TRT_GUEST_ABI trt_TranslateBitmapBits(void* hdc, void* src, u32 sfmt,
                                          void* dst, u32 dfmt, void* cs,
                                          u32 intent, u32 flags, void* res,
                                          u32 n) {
  (void)hdc; (void)src; (void)sfmt; (void)dst; (void)dfmt; (void)cs;
  (void)intent; (void)flags; (void)res; (void)n;
  GDI_NAMED_ZERO("TranslateBitmapBits", "no ICM bitmap translation on console");
}
#undef GDI_NAMED_NULL
#undef GDI_NAMED_ZERO
#undef GDI_NAMED_SP

int TRT_GUEST_ABI trt_GdiFlush(void) { return 1; }

// ---- pixel-format & gamma surface ----
struct px_fmt {
  u16 size; u16 version; u32 flags;
  u8 pixel_type; u8 color_bits;
  u8 red_bits, red_shift, green_bits, green_shift, blue_bits, blue_shift;
  u8 alpha_bits, alpha_shift, accum_bits, accum_r, accum_g, accum_b, accum_a;
  u8 depth_bits, stencil_bits, aux_buffers, layer_type, reserved;
  u32 layer_mask, visible_mask, damage_mask;
};
int TRT_GUEST_ABI trt_ChoosePixelFormat(void* hdc, const void* want) {
  (void)hdc; (void)want;
  log_line("gdi32: ChoosePixelFormat -> 1 (fixed format)");
  return 1;
}
int TRT_GUEST_ABI trt_DescribePixelFormat(void* hdc, int iPixelFormat,
                                          u32 nBytes, void* ppfd) {
  (void)hdc; (void)iPixelFormat;
  if (ppfd && nBytes >= 40) {
    memset(ppfd, 0, 40);
    px_fmt* p = (px_fmt*)ppfd;
    p->size = 40;
    p->version = 1;
    p->flags = 0x00000025u;  // PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER
    p->color_bits = 32;
    p->red_bits = 8; p->green_bits = 8; p->blue_bits = 8; p->alpha_bits = 8;
    p->depth_bits = 24;
    p->stencil_bits = 8;
  }
  return 1;
}
u32 TRT_GUEST_ABI trt_SetDCBrushColor(void* hdc, u32 color) {
  if (!trt_user32_dc_is_valid(hdc)) return 0xFFFFFFFFu;  // CLR_INVALID
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0xFFFFFFFFu;
  const u32 prev = s->brush_color;
  s->brush_color = color & 0x00FFFFFFu;
  return prev;
}

u32 TRT_GUEST_ABI trt_SetDCPenColor(void* hdc, u32 color) {
  if (!trt_user32_dc_is_valid(hdc)) return 0xFFFFFFFFu;  // CLR_INVALID
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0xFFFFFFFFu;
  const u32 prev = s->pen_color;
  s->pen_color = color & 0x00FFFFFFu;
  return prev;
}
int TRT_GUEST_ABI trt_GetPixelFormat(void* hdc) {
  (void)hdc;
  // The bridge models one fixed pixel format (index 1) per DC — the same
  // model ChoosePixelFormat/DescribePixelFormat/SetPixelFormat implement.
  // Returning it (not 0) is what keeps SDL3's GL-attribute path consistent.
  return 1;
}
int TRT_GUEST_ABI trt_SetPixelFormat(void* hdc, int fmt, const void* descr) {
  (void)hdc; (void)descr;
  char line[96];
  snprintf(line, sizeof(line), "gdi32: SetPixelFormat fmt=%d -> 1", fmt);
  log_line(line);
  return 1;
}
int TRT_GUEST_ABI trt_SwapBuffers(void* hdc) {
  return trt_wgl_swap_buffers(hdc);
}
int TRT_GUEST_ABI trt_SetDeviceGammaRamp(void* hdc, void* lpRamp) {
  (void)hdc; (void)lpRamp;
  // No gamma control reaches the console display from here; the identity
  // ramp GetDeviceGammaRamp reports is the truth, so a set fails named
  // rather than claiming a ramp that was never applied.
  log_line("gdi32: SetDeviceGammaRamp -> FALSE (no display gamma control)");
  return 0;
}
int TRT_GUEST_ABI trt_GetDeviceGammaRamp(void* hdc, void* lpRamp) {
  (void)hdc;
  if (!lpRamp) return 0;
  u16* r = (u16*)lpRamp;
  for (int c = 0; c < 3; ++c)
    for (int i = 0; i < 256; ++i)
      r[c * 256 + i] = (u16)(i * 257);
  return 1;
}
int TRT_GUEST_ABI trt_GetDeviceCaps(void* hdc, int index) {
  (void)hdc;
  int v = 0;
  switch (index) {
    case 8:   v = 1920; break;  // HORZRES
    case 10:  v = 1080; break;  // VERTRES
    case 12:  v = 32; break;    // BITSPIXEL
    case 14:  v = 1; break;     // PLANES
    case 88:  v = 96; break;    // LOGPIXELSX
    case 90:  v = 96; break;    // LOGPIXELSY
    case 104: v = 256; break;   // SIZEPALETTE
    case 116: v = 60; break;    // VREFRESH
    case 117: v = 1920; break;  // DESKTOPHORZRES
    case 118: v = 1080; break;  // DESKTOPVERTRES
    default:  v = 0; break;
  }
  char line[96];
  snprintf(line, sizeof(line), "gdi32: GetDeviceCaps(%d) -> %d (fixed)", index, v);
  log_line(line);
  return v;
}

// ---- shared with bridge_user32.cpp ----------------------------------------
// Games import GetDC/ReleaseDC from gdi32 as well as user32; the same
// user32 DC-record handlers serve both tables (extern decls, no duplication).
extern "C" void* TRT_STDCALL trt_GetDC(void* hwnd);
extern "C" int TRT_STDCALL trt_ReleaseDC(void* hwnd, void* hdc);

// ---- D3DKMT (engine adapter queries; gdi32 exports) ------------------------
// Honest stub: an adapter DOES exist on Xbox (the APU), so open/close/
// enumerate answer with a synthetic handle; per-type adapter info queries
// fail visibly with STATUS_NOT_IMPLEMENTED so engines take their fallback.
// Struct layouts are the documented WDK d3dkmthk.h ABI (x64).
namespace d3dkmt {
constexpr u32 k_status_not_impl = 0xC0000002u;  // STATUS_NOT_IMPLEMENTED
constexpr u32 k_adapter_handle = 0x44584B31u;   // 'DXK1' synthetic
}  // namespace d3dkmt

int TRT_GUEST_ABI gdi_D3DKMTOpenAdapterFromLuid(void* args) {
  // D3DKMT_OPENADAPTERFROMLUID { LUID AdapterLuid(8); ULONG hAdapter; }
  if (args) {
    u32* h = (u32*)((u8*)args + 8);
    *h = d3dkmt::k_adapter_handle;
    u32 lo, hi;
    __builtin_memcpy(&lo, args, 4);
    __builtin_memcpy(&hi, (u8*)args + 4, 4);
    char b[96];
    snprintf(b, sizeof(b),
             "gdi: D3DKMTOpenAdapterFromLuid(%08x-%08x) -> hAdapter=0x%x "
             "(synthetic Xbox APU adapter)",
             lo, hi, *h);
    log_line(b);
  }
  return 0;  // STATUS_SUCCESS
}
int TRT_GUEST_ABI gdi_D3DKMTCloseAdapter(void* args) {
  // D3DKMT_CLOSEADAPTER { ULONG hAdapter; }
  if (args) {
    char b[64];
    snprintf(b, sizeof(b), "gdi: D3DKMTCloseAdapter(hAdapter=0x%x)", *(u32*)args);
    log_line(b);
  }
  return 0;  // STATUS_SUCCESS
}
int TRT_GUEST_ABI gdi_D3DKMTQueryAdapterInfo(void* args) {
  // D3DKMT_QUERYADAPTERINFO { ULONG hAdapter(0); ULONG Type(4);
  //                           VOID* PrivateDriverData(8); UINT Size(16); }
  u32 type = args ? *(u32*)((u8*)args + 4) : 0;
  char b[96];
  snprintf(b, sizeof(b),
           "gdi: D3DKMTQueryAdapterInfo(type=%u) -> STATUS_NOT_IMPLEMENTED",
           type);
  log_line(b);
  return (int)d3dkmt::k_status_not_impl;
}
int TRT_GUEST_ABI gdi_D3DKMTEnumAdapters(void* args) {
  // D3DKMT_ENUMADAPTERS { UINT NumAdapters(0); D3DKMT_ADAPTERINFO Adapters[16](8); }
  // D3DKMT_ADAPTERINFO { ULONG hAdapter(0); LUID AdapterLuid(8); ULONG Flags(16); }
  if (args) {
    *(u32*)args = 1;
    u8* a = (u8*)args + 8;
    *(u32*)(a + 0) = d3dkmt::k_adapter_handle;
    *(u32*)(a + 8) = 0x1337u;  // LUID low (matches the D3D12 bridge LUID)
    *(i32*)(a + 12) = 0;       // LUID high
    *(u32*)(a + 16) = 0;       // Flags
  }
  log_line("gdi: D3DKMTEnumAdapters -> 1 adapter (Xbox APU, synthetic)");
  return 0;  // STATUS_SUCCESS
}

// GetICMProfileW: the console has no ICM color-management profiles. FALSE
// means "no profile associated with this DC" (real Win32 semantics); SDL3
// then skips color-space setup and uses the default framebuffer path.
int TRT_GUEST_ABI gdi_GetICMProfileW(void* hdc, u32* name_len, u16* name) {
  (void)hdc;
  (void)name_len;
  (void)name;
  log_line("gdi32: GetICMProfileW -> FALSE (no ICM profile on console)");
  return 0;
}

// ExtEscape: printer/driver escapes are not available on the console.
// Sekiro's amd_ags path probes it; return 0 (escape not supported).
int TRT_GUEST_ABI trt_ExtEscape(void* hdc, int nEscape, int cbInput,
                                const void* lpInData, int cbOutput, void* lpOutData) {
  (void)hdc; (void)nEscape; (void)cbInput; (void)lpInData;
  (void)cbOutput; (void)lpOutData;
  return 0;
}

// GetGlyphOutlineW: font outline extraction not supported on console.
u32 TRT_GUEST_ABI trt_GetGlyphOutlineW(void* hdc, u32 uChar, u32 fuFormat,
                                       void* lpgm, u32 cbBuffer, void* lpvBuffer,
                                       const void* lpmat2) {
  (void)hdc; (void)uChar; (void)fuFormat; (void)lpgm;
  (void)cbBuffer; (void)lpvBuffer; (void)lpmat2;
  return (u32)-1;  // GDI_ERROR
}

// Run 102 (Undertale os-fallback): GetCharacterPlacement over the model
// font — identity order (no complex-script reordering), per-character
// advances from the selected font metrics, caret positions cumulative.
// GCP_RESULTS pointer fields sit at x64 offsets when lStructSize says so,
// x86 (32-bit guest pointers) otherwise.
static u32 gdi_character_placement(void* hdc, const void* str, int count,
                                   int max_extent, void* results, u32 flags,
                                   bool wide) {
  (void)max_extent; (void)flags;
  if (!str || count < 0) return 0;
  int n = count;
  if (n == 0) {  // count 0: null-terminated string
    if (wide) { const u16* s = (const u16*)str; while (s[n]) ++n; }
    else { const char* s = (const char*)str; while (s[n]) ++n; }
  }
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  if (results) {
    u8* r = (u8*)results;
    u32 struct_size = 0;
    memcpy(&struct_size, r, 4);
    const bool x64 = struct_size >= 64;
    auto field = [&](int idx) -> void* {
      if (x64) { void* p = nullptr; memcpy(&p, r + 8 + idx * 8, 8); return p; }
      u32 p = 0; memcpy(&p, r + 4 + idx * 4, 4);
      return (void*)(uintptr_t)p;
    };
    // lpOutString, lpOrder, lpDx, lpCaretPos, lpClass, lpGlyphs
    if (void* out = field(0)) {
      if (wide) memcpy(out, str, (size_t)n * 2);
      else memcpy(out, str, (size_t)n);
    }
    if (u32* order = (u32*)field(1))
      for (int i = 0; i < n; ++i) order[i] = (u32)i;
    if (i32* dx = (i32*)field(2))
      for (int i = 0; i < n; ++i) dx[i] = m.ave_w;
    if (i32* caret = (i32*)field(3))
      for (int i = 0; i < n; ++i) caret[i] = i * m.ave_w;
    if (char* cls = (char*)field(4))
      for (int i = 0; i < n; ++i) cls[i] = 0;
    if (u16* glyphs = (u16*)field(5))
      for (int i = 0; i < n; ++i)
        glyphs[i] = wide ? ((const u16*)str)[i] : (u8)((const char*)str)[i];
    const u32 n_off = x64 ? 56 : 28;  // nGlyphs, then nMaxFit
    u32 ng = (u32)n;
    memcpy(r + n_off, &ng, 4);
    memcpy(r + n_off + 4, &ng, 4);
  }
  const u32 width = (u32)(n * m.ave_w);
  return (width & 0xFFFFu) | ((u32)(m.height & 0xFFFF) << 16);
}
u32 TRT_GUEST_ABI trt_GetCharacterPlacementA(void* hdc, const char* str,
                                             int count, int max_extent,
                                             void* results, u32 flags) {
  return gdi_character_placement(hdc, str, count, max_extent, results, flags,
                                 false);
}
// The model font is a Latin font: no reordering/glyphing flags apply.
u32 TRT_GUEST_ABI trt_GetFontLanguageInfo(void* /*hdc*/) { return 0; }

// GetKerningPairsW: kerning pairs not available.
u32 TRT_GUEST_ABI trt_GetKerningPairsW(void* hdc, u32 nPairs, void* lpkrnpair) {
  (void)hdc; (void)nPairs; (void)lpkrnpair;
  return 0;
}

// ---- real logical palettes & DIB color tables ----------------------------
struct dc_pal_rec {
  void* hdc;
  void* hpal;
};
constexpr int GDI_MAX_DC_PALS = 64;
dc_pal_rec g_dc_pals[GDI_MAX_DC_PALS];
std::mutex g_pal_mu;

void* TRT_GUEST_ABI trt_CreatePalette(const void* logpal) {
  if (!logpal) return nullptr;
  const u8* p = (const u8*)logpal;
  u16 num_entries = 0;
  memcpy(&num_entries, p + 2, 2);
  if (num_entries > 256) num_entries = 256;
  const int slot = obj_alloc(TRT_GDI_OBJ_PALETTE);
  if (slot < 0) return nullptr;
  g_objs[slot].pal_count = num_entries;
  if (num_entries > 0) {
    memcpy(g_objs[slot].pal_entries, p + 4, (size_t)num_entries * 4);
  }
  return make_handle(slot);
}

void* TRT_GUEST_ABI trt_CreateHalftonePalette(void* dc) {
  // Reserve the system colors at either end and fill a 6x6x6 cube plus gray ramp.
  struct { u16 version, count; u8 rgb[256][4]; } p{0x300,256,{}};
  if (trt_GetSystemPaletteEntries(dc,0,256,p.rgb)!=256) return nullptr;
  for (int i=0; i<216; ++i) {
    auto* entry = p.rgb[10+i];
    entry[0] = (i%6)*51; entry[1] = (i/6%6)*51; entry[2] = (i/36)*51;
  }
  for (int i=0; i<20; ++i)
    memset(p.rgb[226+i],(i+1)*255/21,3);
  return trt_CreatePalette(&p);
}

void* TRT_GUEST_ABI trt_SelectPalette(void* hdc, void* hpal, int force_bkgnd) {
  (void)force_bkgnd;
  if (!trt_user32_dc_is_valid(hdc)) return nullptr;
  const u32 h = (u32)(uintptr_t)hpal;
  const bool is_default = (h == 0x8000000Fu);
  if (!is_default) {
    gdi_obj* o = obj_by_handle(h);
    if (!o || o->type != TRT_GDI_OBJ_PALETTE) return nullptr;
  }
  std::lock_guard<std::mutex> lk(g_pal_mu);
  void* prev = (void*)(uintptr_t)0x8000000Fu;  // DEFAULT_PALETTE
  for (int i = 0; i < GDI_MAX_DC_PALS; ++i) {
    if (g_dc_pals[i].hdc == hdc) {
      prev = g_dc_pals[i].hpal ? g_dc_pals[i].hpal : prev;
      g_dc_pals[i].hpal = hpal;
      return prev;
    }
  }
  for (int i = 0; i < GDI_MAX_DC_PALS; ++i) {
    if (!g_dc_pals[i].hdc) {
      g_dc_pals[i].hdc = hdc;
      g_dc_pals[i].hpal = hpal;
      return prev;
    }
  }
  return prev;
}

u32 TRT_GUEST_ABI trt_RealizePalette(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0xFFFFFFFFu;  // GDI_ERROR
  void* cur_pal = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_pal_mu);
    for (int i = 0; i < GDI_MAX_DC_PALS; ++i) {
      if (g_dc_pals[i].hdc == hdc) {
        cur_pal = g_dc_pals[i].hpal;
        break;
      }
    }
  }
  if (!cur_pal || (uintptr_t)cur_pal == 0x8000000Full) return 0;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)cur_pal);
  return (o && o->type == TRT_GDI_OBJ_PALETTE) ? (u32)o->pal_count : 0;
}

u32 TRT_GUEST_ABI trt_GetPaletteEntries(void* hpal, u32 start, u32 count,
                                        void* entries) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hpal);
  if (!o || o->type != TRT_GDI_OBJ_PALETTE) return 0;
  if (!entries) return o->pal_count;
  if (start >= o->pal_count || count == 0) return 0;
  u32 n = o->pal_count - start;
  if (count < n) n = count;
  memcpy(entries, o->pal_entries + start, (size_t)n * 4);
  return n;
}

u32 TRT_GUEST_ABI trt_SetPaletteEntries(void* hpal, u32 start, u32 count,
                                        const void* entries) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hpal);
  if (!o || o->type != TRT_GDI_OBJ_PALETTE || !entries) return 0;
  if (start >= o->pal_count || count == 0) return 0;
  u32 n = o->pal_count - start;
  if (count < n) n = count;
  memcpy(o->pal_entries + start, entries, (size_t)n * 4);
  return n;
}

u32 TRT_GUEST_ABI trt_SetDIBColorTable(void* hdc, u32 start, u32 count,
                                       const void* colors) {
  if (!trt_user32_dc_is_valid(hdc) || !colors || count == 0 || start >= 256)
    return 0;
  void* sel = trt_user32_dc_selected(hdc);
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)sel);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP) return 0;
  u32 avail = 256u - start;
  u32 n = count < avail ? count : avail;
  memcpy(o->dib_colors + start, colors, (size_t)n * 4);
  if (start + n > o->dib_color_count)
    o->dib_color_count = (u16)(start + n);
  return n;
}

u32 TRT_GUEST_ABI trt_GetDIBColorTable(void* hdc, u32 start, u32 count,
                                       void* colors) {
  if (!trt_user32_dc_is_valid(hdc) || !colors || count == 0 || start >= 256)
    return 0;
  void* sel = trt_user32_dc_selected(hdc);
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)sel);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP || start >= o->dib_color_count)
    return 0;
  u32 avail = (u32)o->dib_color_count - start;
  u32 n = count < avail ? count : avail;
  memcpy(colors, o->dib_colors + start, (size_t)n * 4);
  return n;
}

// Glyph indices: the host renders text through its own stack, which indexes by
// UTF-16 code unit. Returning the input characters is a usable documented
// identity mapping instead of an invented glyph table.
u32 TRT_GUEST_ABI trt_GetGlyphIndicesW(void* hdc, const u16* text, int count,
                                       u16* indices, u32 flags) {
  (void)hdc; (void)flags;
  if (!text || !indices || count < 0) return 0xFFFFFFFFu;  // GDI_ERROR
  for (int i = 0; i < count; ++i) indices[i] = text[i];
  return (u32)count;
}

// OUTLINETEXTMETRICW: there is no outline font engine behind the DC, so the
// structure is zeroed and otmSize is filled as the API requires. A caller that
// only probes the size (otm == nullptr or cb_size == 0) gets the required size
// (216 bytes for OUTLINETEXTMETRICW on Win64); one that provides a buffer gets
// otmSize filled.
u32 TRT_GUEST_ABI trt_GetOutlineTextMetricsW(void* hdc, u32 cb_size, void* otm) {
  (void)hdc;
  constexpr u32 k_otm_size = 216;  // sizeof(OUTLINETEXTMETRICW) on x64
  if (!otm || cb_size == 0) return k_otm_size;
  if (cb_size < 4) return 0;
  const u32 to_write = (cb_size < k_otm_size) ? cb_size : k_otm_size;
  memset(otm, 0, to_write);
  *(u32*)otm = to_write;  // otmSize
  return to_write;
}

int TRT_GUEST_ABI trt_GetOutlineTextMetricsA(void* hdc, u32 cb_size,
                                             void* otm) {
  return trt_GetOutlineTextMetricsW(hdc, cb_size, otm);
}


// ---- GDI extras & Wine MSIX export completion ----
struct gdi_xform_state {
  int graphics_mode = 1;  // GM_COMPATIBLE
  int char_extra = 0;
  float xform[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
  i32 brush_org_x = 0;
  i32 brush_org_y = 0;
  int arc_direction = 1;  // AD_COUNTERCLOCKWISE
  float miter_limit = 10.0f;
  u32 sys_pal_use = 1;    // SYSPAL_STATIC
  int icm_mode = 2;       // ICM_OFF (1 = ICM_ON, 2 = ICM_OFF)
  bool bounds_enabled = false;
  bool bounds_empty = true;
  i32 bounds_rect[4] = {0, 0, 0, 0};
};
static std::mutex g_gdi_xform_mu;
static std::unordered_map<uintptr_t, gdi_xform_state> g_gdi_xform;
static std::unordered_map<uintptr_t, std::pair<i32, i32>> g_gdi_bm_dim;
static std::unordered_map<u32, u32> g_gdi_mem_fonts;
static u32 g_gdi_mem_font_next = 0x664D0001u;
static u32 g_gdi_batch_limit = 1u;

static void gdi_xform_mul(const float* a, const float* b, float* out) {
  float r[6];
  r[0] = a[0] * b[0] + a[1] * b[2];
  r[1] = a[0] * b[1] + a[1] * b[3];
  r[2] = a[2] * b[0] + a[3] * b[2];
  r[3] = a[2] * b[1] + a[3] * b[3];
  r[4] = a[4] * b[0] + a[5] * b[2] + b[4];
  r[5] = a[4] * b[1] + a[5] * b[3] + b[5];
  memcpy(out, r, sizeof(r));
}

static u32 TRT_GUEST_ABI trt_GetFontData(void* /*hdc*/, u32 /*table*/, u32 /*offset*/,
                                         void* /*buf*/, u32 /*cb*/) {
  return 0xFFFFFFFFu;  // GDI_ERROR (honest: no raw TTF table available)
}
static int TRT_GUEST_ABI trt_GetGraphicsMode(void* hdc) {
  if (!hdc) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  return it != g_gdi_xform.end() ? it->second.graphics_mode : 1;
}
static int TRT_GUEST_ABI trt_SetGraphicsMode(void* hdc, int mode) {
  if (!hdc || (mode != 1 && mode != 2)) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  int prev = st.graphics_mode;
  st.graphics_mode = mode;
  return prev;
}
static int TRT_GUEST_ABI trt_SetWorldTransform(void* hdc, const float* xf) {
  if (!hdc || !xf) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  if (st.graphics_mode != 2) return 0;  // requires GM_ADVANCED
  memcpy(st.xform, xf, sizeof(st.xform));
  return 1;
}
static int TRT_GUEST_ABI trt_GetWorldTransform(void* hdc, float* xf) {
  if (!hdc || !xf) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  if (it != g_gdi_xform.end()) {
    memcpy(xf, it->second.xform, sizeof(it->second.xform));
  } else {
    const float id[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    memcpy(xf, id, sizeof(id));
  }
  return 1;
}
static int TRT_GUEST_ABI trt_ModifyWorldTransform(void* hdc, const float* xf, u32 mode) {
  if (!hdc) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  if (st.graphics_mode != 2) return 0;  // GM_ADVANCED required
  if (mode == 1u) {  // MWT_IDENTITY
    const float id[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    memcpy(st.xform, id, sizeof(id));
    return 1;
  }
  if (!xf) return 0;
  if (mode == 2u) {  // MWT_LEFTMULTIPLY: xf * cur
    gdi_xform_mul(xf, st.xform, st.xform);
    return 1;
  }
  if (mode == 3u) {  // MWT_RIGHTMULTIPLY: cur * xf
    gdi_xform_mul(st.xform, xf, st.xform);
    return 1;
  }
  return 0;
}
static int TRT_GUEST_ABI trt_CombineTransform(float* out, const float* xf1, const float* xf2) {
  if (!out || !xf1 || !xf2) return 0;
  gdi_xform_mul(xf1, xf2, out);
  return 1;
}
static int TRT_GUEST_ABI trt_GetDCOrgEx(void* hdc, void* lppt) {
  if (!trt_user32_dc_is_valid(hdc) || !lppt) return 0;
  i32* pt = (i32*)lppt;
  pt[0] = 0;
  pt[1] = 0;
  return 1;
}
static int TRT_GUEST_ABI trt_GetCurrentPositionEx(void* hdc, void* lppt) {
  if (!trt_user32_dc_is_valid(hdc) || !lppt) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, false);
  i32* pt = (i32*)lppt;
  pt[0] = s ? s->cur_x : 0;
  pt[1] = s ? s->cur_y : 0;
  return 1;
}
static u32 TRT_GUEST_ABI trt_GetDCBrushColor(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0xFFFFFFFFu;  // CLR_INVALID
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, false);
  return s ? s->brush_color : 0x00FFFFFFu;
}
static u32 TRT_GUEST_ABI trt_GetDCPenColor(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0xFFFFFFFFu;  // CLR_INVALID
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, false);
  return s ? s->pen_color : 0x00000000u;
}
static int TRT_GUEST_ABI trt_SetPixelV(void* hdc, int x, int y, u32 color) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  return trt_raster::set_pixel(hdc, x, y, color) ? 1 : 0;
}
static u32 TRT_GUEST_ABI trt_GetNearestColor(void* hdc, u32 color) {
  if (!trt_user32_dc_is_valid(hdc)) return 0xFFFFFFFFu;
  return color & 0x00FFFFFFu;
}
static void* TRT_GUEST_ABI trt_CreateICA(const char* drv, const char* dev,
                                         const char* port, const void* dm) {
  return trt_CreateDCA(drv, dev, port, dm);
}
static void* TRT_GUEST_ABI trt_CreateICW(const u16* drv, const u16* dev,
                                         const u16* port, const void* dm) {
  return trt_CreateDCW(drv, dev, port, dm);
}
static int TRT_GUEST_ABI trt_SetBrushOrgEx(void* hdc, int x, int y, void* lppt) {
  if (!hdc) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  if (lppt) {
    ((i32*)lppt)[0] = st.brush_org_x;
    ((i32*)lppt)[1] = st.brush_org_y;
  }
  st.brush_org_x = x;
  st.brush_org_y = y;
  return 1;
}
static int TRT_GUEST_ABI trt_GetBrushOrgEx(void* hdc, void* lppt) {
  if (!hdc || !lppt) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  ((i32*)lppt)[0] = it != g_gdi_xform.end() ? it->second.brush_org_x : 0;
  ((i32*)lppt)[1] = it != g_gdi_xform.end() ? it->second.brush_org_y : 0;
  return 1;
}
static int TRT_GUEST_ABI trt_SetArcDirection(void* hdc, int dir) {
  if (!hdc || (dir != 1 && dir != 2)) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  int prev = st.arc_direction;
  st.arc_direction = dir;
  return prev;
}
static int TRT_GUEST_ABI trt_GetArcDirection(void* hdc) {
  if (!hdc) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  return it != g_gdi_xform.end() ? it->second.arc_direction : 1;
}
static int TRT_GUEST_ABI trt_SetMiterLimit(void* hdc, float limit, float* old_limit) {
  if (!hdc || limit < 1.0f) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  if (old_limit) *old_limit = st.miter_limit;
  st.miter_limit = limit;
  return 1;
}
static int TRT_GUEST_ABI trt_GetMiterLimit(void* hdc, float* limit) {
  if (!hdc || !limit) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  *limit = it != g_gdi_xform.end() ? it->second.miter_limit : 10.0f;
  return 1;
}
static u32 TRT_GUEST_ABI trt_GdiGetBatchLimit(void) {
  return g_gdi_batch_limit;
}
static u32 TRT_GUEST_ABI trt_GdiSetBatchLimit(u32 limit) {
  u32 prev = g_gdi_batch_limit;
  g_gdi_batch_limit = limit ? limit : 1u;
  return prev;
}
static u32 TRT_GUEST_ABI trt_SetBoundsRect(void* hdc, const void* lprc, u32 flags) {
  if (!hdc) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  u32 prev = (st.bounds_enabled ? 0x0004u : 0x0008u) | (st.bounds_empty ? 0x0001u : 0x0002u);
  if (flags & 0x0001u) {  // DCB_RESET
    st.bounds_empty = true;
    memset(st.bounds_rect, 0, sizeof(st.bounds_rect));
  }
  if (flags & 0x0004u) st.bounds_enabled = true;   // DCB_ENABLE
  if (flags & 0x0008u) st.bounds_enabled = false;  // DCB_DISABLE
  if ((flags & 0x0002u) && lprc) {  // DCB_ACCUMULATE
    const i32* r = (const i32*)lprc;
    if (st.bounds_empty) {
      memcpy(st.bounds_rect, r, 16);
      st.bounds_empty = (r[2] <= r[0] || r[3] <= r[1]);
    } else {
      if (r[0] < st.bounds_rect[0]) st.bounds_rect[0] = r[0];
      if (r[1] < st.bounds_rect[1]) st.bounds_rect[1] = r[1];
      if (r[2] > st.bounds_rect[2]) st.bounds_rect[2] = r[2];
      if (r[3] > st.bounds_rect[3]) st.bounds_rect[3] = r[3];
    }
  }
  return prev;
}
static u32 TRT_GUEST_ABI trt_GetBoundsRect(void* hdc, void* lprc, u32 flags) {
  if (!hdc || !lprc) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  memcpy(lprc, st.bounds_rect, 16);
  u32 ret = (st.bounds_enabled ? 0x0004u : 0x0008u) | (st.bounds_empty ? 0x0001u : 0x0002u);
  if (flags & 0x0001u) {  // DCB_RESET
    st.bounds_empty = true;
    memset(st.bounds_rect, 0, sizeof(st.bounds_rect));
  }
  return ret;
}

// ---- Clipping & Regions ----
static void* TRT_GUEST_ABI trt_CreateRoundRectRgn(int x1, int y1, int x2, int y2,
                                                  int w, int h) {
  // Flatten the rounded outline into a polygon region (corner ellipses
  // are w x h, centred on the rectangle corners, as in RoundRect).
  if (x2 < x1) { const int tmp = x1; x1 = x2; x2 = tmp; }
  if (y2 < y1) { const int tmp = y1; y1 = y2; y2 = tmp; }
  const double rx = (w > 0 ? w : 1) / 2.0, ry = (h > 0 ? h : 1) / 2.0;
  if (rx * 2 > x2 - x1 || ry * 2 > y2 - y1)
    return trt_CreateEllipticRgn(x1, y1, x2, y2);
  i32 pts[64];
  int n = 0;
  const double corners[4][3] = {
      {x2 - rx, y1 + ry, -1.5707963267948966},
      {x2 - rx, y2 - ry, 0.0},
      {x1 + rx, y2 - ry, 1.5707963267948966},
      {x1 + rx, y1 + ry, 3.141592653589793}};
  for (auto& c : corners) {
    for (int i = 0; i <= 7 && n < 32; ++i) {
      const double a = c[2] + 1.5707963267948966 * i / 7.0;
      pts[n * 2] = (i32)lround(c[0] + rx * cos(a));
      pts[n * 2 + 1] = (i32)lround(c[1] + ry * sin(a));
      ++n;
    }
  }
  return trt_CreatePolygonRgn(pts, n, 1);
}
static void* TRT_GUEST_ABI trt_CreatePolyPolygonRgn(const void* pptl, const int* pc,
                                                    int cPoly, int iMode) {
  if (!pptl || !pc || cPoly <= 0) {
    log_line("gdi32: CreatePolyPolygonRgn -> NULL (bad points)");
    return nullptr;
  }
  if (cPoly == 1) return trt_CreatePolygonRgn(pptl, pc[0], iMode);
  // Multiple disjoint polygons cannot be one shaped region in this model;
  // the bounding box below is named in the log, never silent.
  log_line("gdi32: CreatePolyPolygonRgn(multi) -> bounding-box region "
           "(complex region not representable)");
  const i32* pts = (const i32*)pptl;
  int total = 0;
  for (int i = 0; i < cPoly; ++i) {
    if (pc[i] > 0) total += pc[i];
  }
  if (total <= 0) return trt_CreateRectRgn(0, 0, 0, 0);
  i32 min_x = pts[0], max_x = pts[0], min_y = pts[1], max_y = pts[1];
  for (int i = 1; i < total; ++i) {
    i32 x = pts[i * 2], y = pts[i * 2 + 1];
    if (x < min_x) min_x = x;
    if (x > max_x) max_x = x;
    if (y < min_y) min_y = y;
    if (y > max_y) max_y = y;
  }
  return trt_CreateRectRgn(min_x, min_y, max_x, max_y);
}
static int TRT_GUEST_ABI trt_EqualRgn(void* hrgn1, void* hrgn2) {
  gdi_obj* o1 = obj_by_handle((u32)(uintptr_t)hrgn1);
  gdi_obj* o2 = obj_by_handle((u32)(uintptr_t)hrgn2);
  if (!o1 || o1->type != TRT_GDI_OBJ_REGION || !o2 || o2->type != TRT_GDI_OBJ_REGION) return 0;
  bool e1 = (o1->rg_r <= o1->rg_l || o1->rg_b <= o1->rg_t);
  bool e2 = (o2->rg_r <= o2->rg_l || o2->rg_b <= o2->rg_t);
  if (e1 && e2) return 1;
  if (e1 != e2) return 0;
  if (o1->rg_kind != o2->rg_kind || o1->rg_n != o2->rg_n) return 0;
  for (i32 i = 0; i < o1->rg_n * 2; ++i)
    if (o1->rg_pts[i] != o2->rg_pts[i]) return 0;
  return (o1->rg_l == o2->rg_l && o1->rg_t == o2->rg_t &&
          o1->rg_r == o2->rg_r && o1->rg_b == o2->rg_b) ? 1 : 0;
}
static int TRT_GUEST_ABI trt_OffsetClipRgn(void* hdc, int x, int y) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;  // ERROR
  i32 l = 0, t = 0, r = 0, b = 0;
  if (!trt_raster::clip_box(hdc, &l, &t, &r, &b)) return 1;  // NULLREGION
  trt_raster::set_clip(hdc, l + x, t + y, r + x, b + y);
  return (r <= l || b <= t) ? 1 : 2;
}
static u32 TRT_GUEST_ABI trt_GetRegionData(void* hrgn, u32 nCount, void* lpRgnData) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return 0;
  bool empty = (o->rg_r <= o->rg_l || o->rg_b <= o->rg_t);
  u32 nRects = empty ? 0u : 1u;
  u32 needed = 32u + nRects * 16u;
  if (!lpRgnData) return needed;
  if (nCount < needed) return 0;
  u8* p = (u8*)lpRgnData;
  memset(p, 0, needed);
  *(u32*)(p + 0) = 32u;          // dwSize = sizeof(RGNDATAHEADER)
  *(u32*)(p + 4) = 1u;           // iType = RDH_RECTANGLES
  *(u32*)(p + 8) = nRects;       // nCount
  *(u32*)(p + 12) = nRects * 16u;// nRgnSize
  if (!empty) {
    *(i32*)(p + 16) = o->rg_l;
    *(i32*)(p + 20) = o->rg_t;
    *(i32*)(p + 24) = o->rg_r;
    *(i32*)(p + 28) = o->rg_b;
    *(i32*)(p + 32) = o->rg_l;
    *(i32*)(p + 36) = o->rg_t;
    *(i32*)(p + 40) = o->rg_r;
    *(i32*)(p + 44) = o->rg_b;
  }
  return needed;
}
static void* TRT_GUEST_ABI trt_ExtCreateRegion(const float* lpx, u32 nCount, const void* lpData) {
  if (!lpData || nCount < 32u) return nullptr;
  const u8* p = (const u8*)lpData;
  u32 hdr_sz = *(const u32*)(p + 0);
  u32 rcnt = *(const u32*)(p + 8);
  if (hdr_sz < 32u || nCount < hdr_sz + rcnt * 16u) return nullptr;
  if (rcnt == 0) return trt_CreateRectRgn(0, 0, 0, 0);
  const i32* rects = (const i32*)(p + hdr_sz);
  i32 l = rects[0], t = rects[1], r = rects[2], b = rects[3];
  for (u32 i = 1; i < rcnt; ++i) {
    const i32* rc = rects + i * 4;
    if (rc[0] < l) l = rc[0];
    if (rc[1] < t) t = rc[1];
    if (rc[2] > r) r = rc[2];
    if (rc[3] > b) b = rc[3];
  }
  if (lpx) {
    auto tx = [&](i32 x, i32 y) -> i32 { return (i32)lroundf(x * lpx[0] + y * lpx[2] + lpx[4]); };
    auto ty = [&](i32 x, i32 y) -> i32 { return (i32)lroundf(x * lpx[1] + y * lpx[3] + lpx[5]); };
    i32 xs[4] = {tx(l, t), tx(r, t), tx(l, b), tx(r, b)};
    i32 ys[4] = {ty(l, t), ty(r, t), ty(l, b), ty(r, b)};
    l = r = xs[0]; t = b = ys[0];
    for (int i = 1; i < 4; ++i) {
      if (xs[i] < l) l = xs[i];
      if (xs[i] > r) r = xs[i];
      if (ys[i] < t) t = ys[i];
      if (ys[i] > b) b = ys[i];
    }
  }
  return trt_CreateRectRgn(l, t, r, b);
}
static int TRT_GUEST_ABI trt_GetRandomRgn(void* hdc, void* hrgn, int iNum) {
  if (!trt_user32_dc_is_valid(hdc)) return -1;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return -1;
  if (iNum == 1) return trt_GetClipRgn(hdc, hrgn);  // CLIPRGN
  if (iNum == 4) {  // SYSRGN
    o->rg_l = 0;
    o->rg_t = 0;
    o->rg_r = trt_raster::width(hdc);
    o->rg_b = trt_raster::height(hdc);
    if (o->rg_r <= 0) o->rg_r = 1920;
    if (o->rg_b <= 0) o->rg_b = 1080;
    return 1;
  }
  return 0;
}
static int TRT_GUEST_ABI trt_FillRgn(void* hdc, void* hrgn, void* hbr) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return 0;
  if (o->rg_r > o->rg_l && o->rg_b > o->rg_t) {
    const u32 color = trt_gdi_brush_color(hbr);
    if (o->rg_kind == 1) {
      trt_raster::ellipse(hdc, o->rg_l, o->rg_t, o->rg_r, o->rg_b, color, 1,
                          true);
    } else if (o->rg_kind == 2 && o->rg_n >= 3) {
      trt_raster::polygon(hdc, o->rg_pts, o->rg_n, color, 1, true);
    } else {
      trt_raster::fill(hdc, o->rg_l, o->rg_t, o->rg_r, o->rg_b, color);
    }
  }
  return 1;
}
static int TRT_GUEST_ABI trt_FrameRgn(void* hdc, void* hrgn, void* hbr, int w, int h) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return 0;
  if (o->rg_r > o->rg_l && o->rg_b > o->rg_t) {
    int pw = w > h ? w : h;
    if (pw < 1) pw = 1;
    const u32 color = trt_gdi_brush_color(hbr);
    if (o->rg_kind == 1) {
      trt_raster::ellipse(hdc, o->rg_l, o->rg_t, o->rg_r, o->rg_b, color, pw,
                          false);
    } else if (o->rg_kind == 2 && o->rg_n >= 3) {
      trt_raster::polygon(hdc, o->rg_pts, o->rg_n, color, pw, false);
    } else {
      trt_raster::frame(hdc, o->rg_l, o->rg_t, o->rg_r, o->rg_b, color, pw);
    }
  }
  return 1;
}
static int TRT_GUEST_ABI trt_PaintRgn(void* hdc, void* hrgn) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  void* hbr = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_selection* s = dc_sel(hdc, false);
    hbr = s ? s->brush : (void*)(uintptr_t)STOCK_BRUSH_WHITE;
  }
  return trt_FillRgn(hdc, hrgn, hbr);
}
static int TRT_GUEST_ABI trt_InvertRgn(void* hdc, void* hrgn) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return 0;
  if (o->rg_r > o->rg_l && o->rg_b > o->rg_t && o->rg_kind == 0) {
    trt_raster::blit(hdc, o->rg_l, o->rg_t, o->rg_r - o->rg_l, o->rg_b - o->rg_t,
                     hdc, o->rg_l, o->rg_t, 0x00550009u /* DSTINVERT */, 0);
  } else if (o->rg_r > o->rg_l && o->rg_b > o->rg_t) {
    // Shaped: invert only the pixels the shape actually contains.
    if ((i64)(o->rg_r - o->rg_l) * (i64)(o->rg_b - o->rg_t) > 4194304) {
      log_line("gdi32: InvertRgn -> FALSE (shaped region too large)");
      return 0;
    }
    for (i32 y = o->rg_t; y < o->rg_b; ++y)
      for (i32 x = o->rg_l; x < o->rg_r; ++x) {
        if (!rg_contains(o, x, y)) continue;
        bool ok = false;
        const u32 c = trt_raster::get_pixel(hdc, x, y, &ok);
        if (ok) trt_raster::set_pixel(hdc, x, y, (~c) & 0x00FFFFFFu);
      }
  }
  return 1;
}

// ---- DIB / Bitmap / Blit ----
static int TRT_GUEST_ABI trt_GdiAlphaBlend(void* dst, int dx, int dy, int dw, int dh,
                                           void* src, int sx, int sy, int sw, int sh,
                                           u32 blend_fn) {
  u8 blend_op = (u8)(blend_fn & 0xFFu);
  u8 const_alpha = (u8)((blend_fn >> 16) & 0xFFu);
  if (blend_op != 0) return 0;  // only AC_SRC_OVER (0) is defined
  if (trt_raster::alpha_blend(dst, dx, dy, dw, dh, src, sx, sy, sw, sh, const_alpha)) {
    return 1;
  }
  return trt_StretchBlt(dst, dx, dy, dw, dh, src, sx, sy, sw, sh, 0x00CC0020u);
}
static int TRT_GUEST_ABI trt_GdiTransparentBlt(void* dst, int dx, int dy, int dw, int dh,
                                               void* src, int sx, int sy, int sw, int sh,
                                               u32 cr_transparent) {
  u32 r = cr_transparent & 0xFFu;
  u32 g = (cr_transparent >> 8) & 0xFFu;
  u32 b = (cr_transparent >> 16) & 0xFFu;
  u32 key_argb = 0xFF000000u | (r << 16) | (g << 8) | b;
  if (trt_raster::key_blit(dst, dx, dy, dw, dh, src, sx, sy, sw, sh, key_argb)) {
    return 1;
  }
  return 0;
}
static int TRT_GUEST_ABI trt_GdiGradientFill(void* hdc, const void* pVertex, u32 nVertex,
                                             const void* pMesh, u32 nMesh, u32 ulMode) {
  if (!trt_user32_dc_is_valid(hdc) || !pVertex || !pMesh || nVertex == 0 || nMesh == 0) return 0;
  if (ulMode != 0u && ulMode != 1u) return 0;  // GRADIENT_FILL_RECT_H=0, V=1
  const u8* verts = (const u8*)pVertex;
  const u32* rects = (const u32*)pMesh;
  for (u32 i = 0; i < nMesh; ++i) {
    u32 i0 = rects[i * 2 + 0];
    u32 i1 = rects[i * 2 + 1];
    if (i0 >= nVertex || i1 >= nVertex) return 0;
    const u8* v0 = verts + i0 * 16;
    const u8* v1 = verts + i1 * 16;
    i32 x0 = *(const i32*)(v0 + 0), y0 = *(const i32*)(v0 + 4);
    i32 x1 = *(const i32*)(v1 + 0), y1 = *(const i32*)(v1 + 4);
    u32 c0 = ((u32)(*(const u16*)(v0 + 14) >> 8) << 24) |
             ((u32)(*(const u16*)(v0 + 8) >> 8) << 16) |
             ((u32)(*(const u16*)(v0 + 10) >> 8) << 8) |
             ((u32)(*(const u16*)(v0 + 12) >> 8));
    u32 c1 = ((u32)(*(const u16*)(v1 + 14) >> 8) << 24) |
             ((u32)(*(const u16*)(v1 + 8) >> 8) << 16) |
             ((u32)(*(const u16*)(v1 + 10) >> 8) << 8) |
             ((u32)(*(const u16*)(v1 + 12) >> 8));
    if ((c0 >> 24) == 0) c0 |= 0xFF000000u;
    if ((c1 >> 24) == 0) c1 |= 0xFF000000u;
    trt_raster::gradient(hdc, x0, y0, x1, y1, c0, c1, ulMode == 1u);
  }
  return 1;
}
static void* TRT_GUEST_ABI trt_CreateBitmapIndirect(const void* pbm) {
  if (!pbm) return nullptr;
  const u8* b = (const u8*)pbm;
  i32 w = *(const i32*)(b + 4);
  i32 h = *(const i32*)(b + 8);
  u16 planes = *(const u16*)(b + 16);
  u16 bpp = *(const u16*)(b + 18);
  const void* bits = *(const void* const*)(b + 24);
  return trt_CreateBitmap(w, h, planes ? planes : 1u, bpp ? bpp : 1u, bits);
}
static i32 TRT_GUEST_ABI trt_GetBitmapBits(void* hbm, i32 cb, void* lpvBits) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP) return 0;
  size_t stride = (((size_t)o->bm_w * o->bm_bpp + 15) / 16) * 2;
  size_t total = stride * (size_t)o->bm_h;
  if (!lpvBits) return (i32)total;
  if (cb <= 0 || !o->bm_bits) return 0;
  size_t to_copy = (size_t)cb < total ? (size_t)cb : total;
  memcpy(lpvBits, o->bm_bits, to_copy);
  return (i32)to_copy;
}
static i32 TRT_GUEST_ABI trt_SetBitmapBits(void* hbm, u32 cb, const void* pvBits) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP || !pvBits || !o->bm_bits) return 0;
  size_t stride = (((size_t)o->bm_w * o->bm_bpp + 15) / 16) * 2;
  size_t total = stride * (size_t)o->bm_h;
  size_t to_copy = (size_t)cb < total ? (size_t)cb : total;
  memcpy(o->bm_bits, pvBits, to_copy);
  return (i32)to_copy;
}
static int TRT_GUEST_ABI trt_SetBitmapDimensionEx(void* hbm, int w, int h, void* lpsz) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& d = g_gdi_bm_dim[(uintptr_t)hbm];
  if (lpsz) {
    ((i32*)lpsz)[0] = d.first;
    ((i32*)lpsz)[1] = d.second;
  }
  d.first = w;
  d.second = h;
  return 1;
}
static int TRT_GUEST_ABI trt_GetBitmapDimensionEx(void* hbm, void* lpsz) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP || !lpsz) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_bm_dim.find((uintptr_t)hbm);
  ((i32*)lpsz)[0] = it != g_gdi_bm_dim.end() ? it->second.first : 0;
  ((i32*)lpsz)[1] = it != g_gdi_bm_dim.end() ? it->second.second : 0;
  return 1;
}

// ---- Fonts & Metrics ----
static void* TRT_GUEST_ABI trt_AddFontMemResourceEx(void* pFileView, u32 cjSize,
                                                    void* /*pvResrved*/, u32* pNumFonts) {
  if (!pFileView || cjSize == 0) return nullptr;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  u32 h = g_gdi_mem_font_next++;
  g_gdi_mem_fonts[h] = cjSize;
  if (pNumFonts) *pNumFonts = 1u;
  return (void*)(uintptr_t)h;
}
static int TRT_GUEST_ABI trt_RemoveFontMemResourceEx(void* h) {
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  return g_gdi_mem_fonts.erase((u32)(uintptr_t)h) > 0 ? 1 : 0;
}
static int TRT_GUEST_ABI trt_AddFontResourceExA(const char* name, u32 /*fl*/, void* /*res*/) {
  return (name && name[0]) ? 1 : 0;
}
static int TRT_GUEST_ABI trt_RemoveFontResourceExA(const char* name, u32 /*fl*/, void* /*res*/) {
  return (name && name[0]) ? 1 : 0;
}
static int TRT_GUEST_ABI trt_EnumFontFamiliesA(void* /*hdc*/, const char* /*fam*/,
                                               void* /*proc*/, i64 /*lparam*/) {
  return 1;
}
static int TRT_GUEST_ABI trt_EnumFontFamiliesW(void* /*hdc*/, const u16* /*fam*/,
                                               void* /*proc*/, i64 /*lparam*/) {
  return 1;
}
static int TRT_GUEST_ABI trt_EnumFontFamiliesExA(void* /*hdc*/, void* /*lf*/,
                                                 void* /*proc*/, i64 /*lparam*/, u32 /*fl*/) {
  return 1;
}
static int TRT_GUEST_ABI trt_EnumFontsA(void* /*hdc*/, const char* /*face*/,
                                        void* /*proc*/, i64 /*lparam*/) {
  return 1;
}
static int TRT_GUEST_ABI trt_EnumFontsW(void* /*hdc*/, const u16* /*face*/,
                                        void* /*proc*/, i64 /*lparam*/) {
  return 1;
}
static u32 TRT_GUEST_ABI trt_GetFontUnicodeRanges(void* hdc, void* lpgs) {
  if (!hdc) return 0;
  // GLYPHSET: cbThis(4), flAccel(4), cGlyphsSupported(4), cRanges(4), WCRANGE[1](4) = 20 bytes
  if (!lpgs) return 20u;
  u8* p = (u8*)lpgs;
  *(u32*)(p + 0) = 20u;   // cbThis
  *(u32*)(p + 4) = 0u;    // flAccel
  *(u32*)(p + 8) = 95u;   // cGlyphsSupported (printable ASCII 0x20..0x7E)
  *(u32*)(p + 12) = 1u;   // cRanges
  *(u16*)(p + 16) = 0x20u;// wcLow
  *(u16*)(p + 18) = 95u;  // cGlyphs
  return 20u;
}
static u32 TRT_GUEST_ABI trt_GetGlyphIndicesA(void* hdc, const char* lpstr, int c,
                                              u16* pgi, u32 fl) {
  if (!hdc || !lpstr || c <= 0 || !pgi) return 0xFFFFFFFFu;
  std::vector<u16> wide((size_t)c);
  for (int i = 0; i < c; ++i) wide[i] = (u16)(u8)lpstr[i];
  return trt_GetGlyphIndicesW(hdc, wide.data(), c, pgi, fl);
}
static int TRT_GUEST_ABI trt_GetTextFaceW(void* hdc, int c, u16* lpName) {
  if (!hdc) return 0;
  u16 face[32] = {'S','y','s','t','e','m',0};
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_selection* s = dc_sel(hdc, false);
    if (s && s->font) {
      gdi_obj* fo = obj_by_handle((u32)(uintptr_t)s->font);
      if (fo && fo->type == TRT_GDI_OBJ_FONT) {
        const u16* lf_face = (const u16*)(fo->data + 28);
        if (lf_face[0] != 0) {
          memcpy(face, lf_face, 32 * sizeof(u16));
          face[31] = 0;
        }
      }
    }
  }
  int len = 0;
  while (len < 31 && face[len]) ++len;
  int needed = len + 1;
  if (!lpName || c <= 0) return needed;
  int copy = c < needed ? c : needed;
  for (int i = 0; i < copy - 1; ++i) lpName[i] = face[i];
  lpName[copy - 1] = 0;
  return copy;
}
static int TRT_GUEST_ABI trt_GetTextFaceA(void* hdc, int c, char* lpName) {
  u16 wbuf[32] = {};
  int wlen = trt_GetTextFaceW(hdc, 32, wbuf);
  if (wlen <= 0) return 0;
  if (!lpName || c <= 0) return wlen;
  int copy = c < wlen ? c : wlen;
  for (int i = 0; i < copy - 1; ++i) lpName[i] = (char)(wbuf[i] & 0x7Fu);
  lpName[copy - 1] = 0;
  return copy;
}
static int TRT_GUEST_ABI trt_GetCharABCWidthsW(void* hdc, u32 wFirst, u32 wLast, void* lpABC) {
  if (!hdc || !lpABC || wLast < wFirst) return 0;
  i32 adv = 8;
  i32 w0 = 0;
  if (trt_GetCharWidth32W(hdc, wFirst, wFirst, &w0) && w0 > 0) adv = w0;
  i32* out = (i32*)lpABC;
  u32 count = wLast - wFirst + 1u;
  for (u32 i = 0; i < count; ++i) {
    out[i * 3 + 0] = 0;    // abcA
    out[i * 3 + 1] = adv;  // abcB
    out[i * 3 + 2] = 0;    // abcC
  }
  return 1;
}
static int TRT_GUEST_ABI trt_GetCharABCWidthsA(void* hdc, u32 wFirst, u32 wLast, void* lpABC) {
  return trt_GetCharABCWidthsW(hdc, wFirst, wLast, lpABC);
}
static int TRT_GUEST_ABI trt_GetCharWidthFloatW(void* hdc, u32 iFirst, u32 iLast, float* lpBuf) {
  if (!hdc || !lpBuf || iLast < iFirst) return 0;
  i32 adv = 8;
  i32 w0 = 0;
  if (trt_GetCharWidth32W(hdc, iFirst, iFirst, &w0) && w0 > 0) adv = w0;
  u32 count = iLast - iFirst + 1u;
  for (u32 i = 0; i < count; ++i) lpBuf[i] = (float)adv;
  return 1;
}
static int TRT_GUEST_ABI trt_GetCharWidthFloatA(void* hdc, u32 iFirst, u32 iLast, float* lpBuf) {
  return trt_GetCharWidthFloatW(hdc, iFirst, iLast, lpBuf);
}
static u32 TRT_GUEST_ABI trt_GetKerningPairsA(void* /*hdc*/, u32 /*nPairs*/, void* /*lpKern*/) {
  return 0u;
}
static int TRT_GUEST_ABI trt_GetTextCharset(void* hdc) {
  if (!hdc) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, false);
  if (s && s->font) {
    gdi_obj* fo = obj_by_handle((u32)(uintptr_t)s->font);
    if (fo && fo->type == TRT_GDI_OBJ_FONT) return (int)fo->data[23];  // lfCharSet
  }
  return 0;  // ANSI_CHARSET
}
static int TRT_GUEST_ABI trt_GetTextCharsetInfo(void* hdc, void* lpSig, u32 /*dwFlags*/) {
  if (!hdc) return -1;
  if (lpSig) {
    u32* sig = (u32*)lpSig;
    sig[0] = 1u; sig[1] = 0u; sig[2] = 0u; sig[3] = 0u;  // fsUsb[4] (Basic Latin)
    sig[4] = 1u; sig[5] = 0u;                            // fsCsb[2] (CP1252)
  }
  return trt_GetTextCharset(hdc);
}

// ---- Palette & Color Management ----
static int TRT_GUEST_ABI trt_ResizePalette(void* hpal, u32 n) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hpal);
  if (!o || o->type != TRT_GDI_OBJ_PALETTE || n == 0) return 0;
  o->pal_count = (u16)(n > 256u ? 256u : n);
  return 1;
}
static int TRT_GUEST_ABI trt_AnimatePalette(void* hpal, u32 start, u32 count, const void* ppe) {
  return trt_SetPaletteEntries(hpal, start, count, ppe) > 0 ? 1 : 0;
}
static u32 TRT_GUEST_ABI trt_GetSystemPaletteUse(void* hdc) {
  if (!hdc) return 0u;  // SYSPAL_ERROR
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  return it != g_gdi_xform.end() ? it->second.sys_pal_use : 1u;  // SYSPAL_STATIC
}
static u32 TRT_GUEST_ABI trt_SetSystemPaletteUse(void* hdc, u32 use) {
  if (!hdc || (use != 1u && use != 2u && use != 3u)) return 0u;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  u32 prev = st.sys_pal_use;
  st.sys_pal_use = use;
  return prev;
}
static int TRT_GUEST_ABI trt_GetICMProfileA(void* hdc, u32* pBufSize, char* pszFilename) {
  if (!hdc || !pBufSize) return 0;
  u16 wbuf[260] = {};
  u32 wlen = 260;
  int ok = gdi_GetICMProfileW(hdc, &wlen, wbuf);
  if (!ok) {
    *pBufSize = wlen;
    return 0;
  }
  if (!pszFilename || *pBufSize < wlen) {
    *pBufSize = wlen;
    return 0;
  }
  for (u32 i = 0; i < wlen; ++i) pszFilename[i] = (char)(wbuf[i] & 0x7Fu);
  *pBufSize = wlen;
  return 1;
}
static int TRT_GUEST_ABI trt_SetICMMode(void* hdc, int mode) {
  if (!hdc || (mode != 1 && mode != 2 && mode != 3 && mode != 4)) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  int prev = st.icm_mode;
  if (mode == 1 || mode == 4) {  // ICM_ON / ICM_DONE_OUTSIDEDC
    // There is no ICM profile or colour transform on the console, so
    // enabling colour management cannot succeed; ICM_OFF/ICM_QUERY can.
    log_line("gdi32: SetICMMode(ICM_ON) -> 0 (no ICM on console)");
    return 0;
  }
  if (mode != 3) st.icm_mode = mode;  // ICM_QUERY=3 does not change mode
  return prev;
}

// ---- Poly drawing ----
static int TRT_GUEST_ABI trt_PolyPolygon(void* hdc, const void* apt, const int* asz, int csz) {
  if (!trt_user32_dc_is_valid(hdc) || !apt || !asz || csz <= 0) return 0;
  const i32* pts = (const i32*)apt;
  int off = 0;
  for (int i = 0; i < csz; ++i) {
    if (asz[i] >= 2) trt_Polygon(hdc, pts + off * 2, asz[i]);
    if (asz[i] > 0) off += asz[i];
  }
  return 1;
}
static int TRT_GUEST_ABI trt_PolyPolyline(void* hdc, const void* apt, const u32* asz, u32 csz) {
  if (!trt_user32_dc_is_valid(hdc) || !apt || !asz || csz == 0) return 0;
  const i32* pts = (const i32*)apt;
  u32 off = 0;
  for (u32 i = 0; i < csz; ++i) {
    if (asz[i] >= 2) trt_Polyline(hdc, pts + off * 2, (int)asz[i]);
    off += asz[i];
  }
  return 1;
}

static int TRT_GUEST_ABI trt_GetTextCharacterExtra(void* hdc) {
  if (!hdc) return (int)0x80000000u;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  return it != g_gdi_xform.end() ? it->second.char_extra : 0;
}
static int TRT_GUEST_ABI trt_SetTextCharacterExtra(void* hdc, int extra) {
  if (!hdc) return (int)0x80000000u;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  int prev = st.char_extra;
  st.char_extra = extra;
  return prev;
}

int trt_bridge_register_gdi(void) {
  static const trt_named_fn k_gdi32_fns[] = {
      {"GetICMProfileW", (void*)&gdi_GetICMProfileW},
      {"D3DKMTOpenAdapterFromLuid", (void*)&gdi_D3DKMTOpenAdapterFromLuid},
      {"D3DKMTCloseAdapter", (void*)&gdi_D3DKMTCloseAdapter},
      {"D3DKMTQueryAdapterInfo", (void*)&gdi_D3DKMTQueryAdapterInfo},
      {"D3DKMTEnumAdapters", (void*)&gdi_D3DKMTEnumAdapters},
      {"CreateFontIndirectW", (void*)&trt_CreateFontIndirectW},
      {"CreateFontIndirectA", (void*)&trt_CreateFontIndirectA},
      {"CreateFontW", (void*)&trt_CreateFontW},
      {"CreateFontA", (void*)&trt_CreateFontA},
      {"CreateSolidBrush", (void*)&trt_CreateSolidBrush},
      {"CreateBrushIndirect", (void*)&trt_CreateBrushIndirect},
      {"CreatePatternBrush", (void*)&trt_CreatePatternBrush},
      {"CreateDIBPatternBrushPt", (void*)&trt_CreateDIBPatternBrushPt},
      {"CreatePen", (void*)&trt_CreatePen},
      {"CreatePenIndirect", (void*)&trt_CreatePenIndirect},
      {"ExtCreatePen", (void*)&trt_ExtCreatePen},
      {"CreateRectRgn", (void*)&trt_CreateRectRgn},
      {"CreateRectRgnIndirect", (void*)&trt_CreateRectRgnIndirect},
      {"CreatePolygonRgn", (void*)&trt_CreatePolygonRgn},
      {"CreateEllipticRgn", (void*)&trt_CreateEllipticRgn},
      {"CombineRgn", (void*)&trt_CombineRgn},
      {"OffsetRgn", (void*)&trt_OffsetRgn},
      {"PtInRegion", (void*)&trt_PtInRegion},
      {"RectInRegion", (void*)&trt_RectInRegion},
      {"GetRgnBox", (void*)&trt_GetRgnBox},
      {"GetStockObject", (void*)&trt_GetStockObject},
      {"CreateCompatibleDC", (void*)&trt_CreateCompatibleDC},
      {"CreateDCW", (void*)&trt_CreateDCW},
      {"CreateDCA", (void*)&trt_CreateDCA},
      {"DeleteDC", (void*)&trt_DeleteDC},
      {"GetDC", (void*)&trt_GetDC},
      {"ReleaseDC", (void*)&trt_ReleaseDC},
      {"SaveDC", (void*)&trt_SaveDC},
      {"RestoreDC", (void*)&trt_RestoreDC},
      {"CreateBitmap", (void*)&trt_CreateBitmap},
      {"CreateCompatibleBitmap", (void*)&trt_CreateCompatibleBitmap},
      {"CreateDIBSection", (void*)&trt_CreateDIBSection},
      {"GetDIBits", (void*)&trt_GetDIBits},
      {"SetDIBits", (void*)&trt_SetDIBits},
      {"SetDIBitsToDevice", (void*)&trt_SetDIBitsToDevice},
      {"StretchDIBits", (void*)&trt_StretchDIBits},
      {"BitBlt", (void*)&trt_BitBlt},
      {"StretchBlt", (void*)&trt_StretchBlt},
      {"SetStretchBltMode", (void*)&trt_SetStretchBltMode},
      {"GetStretchBltMode", (void*)&trt_GetStretchBltMode},
      {"PatBlt", (void*)&trt_PatBlt},
      {"GetPixel", (void*)&trt_GetPixel},
      {"SetPixel", (void*)&trt_SetPixel},
      {"SelectObject", (void*)&trt_SelectObject},
      {"DeleteObject", (void*)&trt_DeleteObject},
      {"SetBkMode", (void*)&trt_SetBkMode},
      {"GetBkMode", (void*)&trt_GetBkMode},
      {"SetTextColor", (void*)&trt_SetTextColor},
      {"SetBkColor", (void*)&trt_SetBkColor},
      {"SetTextAlign", (void*)&trt_SetTextAlign},
      {"GetTextAlign", (void*)&trt_GetTextAlign},
      {"GetCurrentObject", (void*)&trt_GetCurrentObject},
      {"GetTextExtentPointA", (void*)&trt_GetTextExtentPointA},
      {"GetTextExtentPointW", (void*)&trt_GetTextExtentPointW},
      {"GetTextExtentExPointA", (void*)&trt_GetTextExtentExPointA},
      {"GetTextExtentExPointW", (void*)&trt_GetTextExtentExPointW},
      {"GetCharWidth32A", (void*)&trt_GetCharWidth32A},
      {"GetCharWidth32W", (void*)&trt_GetCharWidth32W},
      {"GetCharWidthA", (void*)&trt_GetCharWidthA},
      {"GetCharWidthW", (void*)&trt_GetCharWidthW},
      {"GetCharABCWidthsFloatA", (void*)&trt_GetCharABCWidthsFloatA},
      {"GetCharABCWidthsFloatW", (void*)&trt_GetCharABCWidthsFloatW},
      {"GetCharacterPlacementW", (void*)&trt_GetCharacterPlacementW},
      {"TranslateCharsetInfo", (void*)&trt_TranslateCharsetInfo},
      {"IntersectClipRect", (void*)&trt_IntersectClipRect},
      {"ExcludeClipRect", (void*)&trt_ExcludeClipRect},
      {"UnrealizeObject", (void*)&trt_UnrealizeObject},
      {"UpdateColors", (void*)&trt_UpdateColors},
      {"GetOutlineTextMetricsA", (void*)&trt_GetOutlineTextMetricsA},
      {"BeginPath", (void*)&trt_BeginPath},
      {"EndPath", (void*)&trt_EndPath},
      {"AbortPath", (void*)&trt_AbortPath},
      {"CloseFigure", (void*)&trt_CloseFigure},
      {"GetPath", (void*)&trt_GetPath},
      {"FlattenPath", (void*)&trt_FlattenPath},
      {"WidenPath", (void*)&trt_WidenPath},
      {"StrokePath", (void*)&trt_StrokePath},
      {"FillPath", (void*)&trt_FillPath},
      {"StrokeAndFillPath", (void*)&trt_StrokeAndFillPath},
      {"SelectClipPath", (void*)&trt_SelectClipPath},
      {"SetPolyFillMode", (void*)&trt_SetPolyFillMode},
      {"GetPolyFillMode", (void*)&trt_GetPolyFillMode},
      {"PathToRegion", (void*)&trt_PathToRegion},
      {"PolylineTo", (void*)&trt_PolylineTo},
      {"PolyBezier", (void*)&trt_PolyBezier},
      {"PolyBezierTo", (void*)&trt_PolyBezierTo},
      {"GetObjectW", (void*)&trt_GetObjectW},
      {"GetObjectA", (void*)&trt_GetObjectA},
      {"GetTextExtentPoint32W", (void*)&trt_GetTextExtentPoint32W},
      {"GetTextExtentPoint32A", (void*)&trt_GetTextExtentPoint32A},
      {"GetTextMetricsW", (void*)&trt_GetTextMetricsW},
      {"GetTextMetricsA", (void*)&trt_GetTextMetricsA},
      {"TextOutW", (void*)&trt_TextOutW},
      {"TextOutA", (void*)&trt_TextOutA},
      {"ExtTextOutW", (void*)&trt_ExtTextOutW},
      {"ExtTextOutA", (void*)&trt_ExtTextOutA},
      {"ExtEscape", (void*)&trt_ExtEscape},
      {"GetGlyphOutlineW", (void*)&trt_GetGlyphOutlineW},
      {"GetGlyphOutlineA", (void*)&trt_GetGlyphOutlineW},
      {"GetCharacterPlacementA", (void*)&trt_GetCharacterPlacementA},
      {"GetFontLanguageInfo", (void*)&trt_GetFontLanguageInfo},
      {"GetKerningPairsW", (void*)&trt_GetKerningPairsW},
      // Palette and font-metric surface: real palette objects & DIB color table storage.
      {"CreateHalftonePalette", (void*)&trt_CreateHalftonePalette},
      {"GetClipRgn", (void*)&trt_GetClipRgn},
      {"CreatePalette", (void*)&trt_CreatePalette},
      {"SelectPalette", (void*)&trt_SelectPalette},
      {"RealizePalette", (void*)&trt_RealizePalette},
      {"GetPaletteEntries", (void*)&trt_GetPaletteEntries},
      {"SetPaletteEntries", (void*)&trt_SetPaletteEntries},
      {"SetDIBColorTable", (void*)&trt_SetDIBColorTable},
      {"GetDIBColorTable", (void*)&trt_GetDIBColorTable},
      {"GetGlyphIndicesW", (void*)&trt_GetGlyphIndicesW},
      {"GetOutlineTextMetricsW", (void*)&trt_GetOutlineTextMetricsW},
      {"AddFontResourceExW", (void*)&trt_AddFontResourceExW},
      {"RemoveFontResourceExW", (void*)&trt_RemoveFontResourceExW},
      {"AddFontResourceW", (void*)&trt_AddFontResourceW},
      {"RemoveFontResourceW", (void*)&trt_RemoveFontResourceW},
      {"AddFontResourceA", (void*)&trt_AddFontResourceA},
      {"RemoveFontResourceA", (void*)&trt_RemoveFontResourceA},
      {"EnumFontFamiliesExW", (void*)&trt_EnumFontFamiliesExW},
      {"SelectClipRgn", (void*)&trt_SelectClipRgn},
      {"ExtSelectClipRgn", (void*)&trt_ExtSelectClipRgn},
      {"GetClipBox", (void*)&trt_GetClipBox},
      {"SetMapMode", (void*)&trt_SetMapMode},
      {"GetMapMode", (void*)&trt_GetMapMode},
      {"SetViewportOrgEx", (void*)&trt_SetViewportOrgEx},
      {"SetWindowOrgEx", (void*)&trt_SetWindowOrgEx},
      {"MoveToEx", (void*)&trt_MoveToEx},
      {"LineTo", (void*)&trt_LineTo},
      {"Rectangle", (void*)&trt_Rectangle},
      {"Ellipse", (void*)&trt_Ellipse},
      {"Polygon", (void*)&trt_Polygon},
      {"Polyline", (void*)&trt_Polyline},
      {"RoundRect", (void*)&trt_RoundRect},
      {"Arc", (void*)&trt_Arc},
      {"Pie", (void*)&trt_Pie},
      {"Chord", (void*)&trt_Chord},
      {"GdiFlush", (void*)&trt_GdiFlush},
      {"ChoosePixelFormat", (void*)&trt_ChoosePixelFormat},
      {"DescribePixelFormat", (void*)&trt_DescribePixelFormat},
      {"SetPixelFormat", (void*)&trt_SetPixelFormat},
      {"GetPixelFormat", (void*)&trt_GetPixelFormat},
      {"SetDCBrushColor", (void*)&trt_SetDCBrushColor},
      {"SetDCPenColor", (void*)&trt_SetDCPenColor},
      {"SwapBuffers", (void*)&trt_SwapBuffers},
      {"SetDeviceGammaRamp", (void*)&trt_SetDeviceGammaRamp},
      {"GetDeviceGammaRamp", (void*)&trt_GetDeviceGammaRamp},
      {"GetDeviceCaps", (void*)&trt_GetDeviceCaps},
      // run113 Portal/Source-tools os-fallback surface
      {"GetBkColor", (void*)&trt_GetBkColor},
      {"GetTextColor", (void*)&trt_GetTextColor},
      {"SetROP2", (void*)&trt_SetROP2},
      {"GetROP2", (void*)&trt_GetROP2},
      {"GetLayout", (void*)&trt_GetLayout},
      {"SetLayout", (void*)&trt_SetLayout},
      {"GetViewportOrgEx", (void*)&trt_GetViewportOrgEx},
      {"GetWindowOrgEx", (void*)&trt_GetWindowOrgEx},
      {"OffsetViewportOrgEx", (void*)&trt_OffsetViewportOrgEx},
      {"OffsetWindowOrgEx", (void*)&trt_OffsetWindowOrgEx},
      {"GetViewportExtEx", (void*)&trt_GetViewportExtEx},
      {"GetWindowExtEx", (void*)&trt_GetWindowExtEx},
      {"SetViewportExtEx", (void*)&trt_SetViewportExtEx},
      {"SetWindowExtEx", (void*)&trt_SetWindowExtEx},
      {"ScaleViewportExtEx", (void*)&trt_ScaleViewportExtEx},
      {"ScaleWindowExtEx", (void*)&trt_ScaleWindowExtEx},
      {"DPtoLP", (void*)&trt_DPtoLP},
      {"LPtoDP", (void*)&trt_LPtoDP},
      {"PtVisible", (void*)&trt_PtVisible},
      {"RectVisible", (void*)&trt_RectVisible},
      {"SetRectRgn", (void*)&trt_SetRectRgn},
      {"GetObjectType", (void*)&trt_GetObjectType},
      {"CreateHatchBrush", (void*)&trt_CreateHatchBrush},
      {"CreateDIBitmap", (void*)&trt_CreateDIBitmap},
      {"CopyMetaFileA", (void*)&trt_CopyMetaFileA},
      {"CopyMetaFileW", (void*)&trt_CopyMetaFileW},
      {"Escape", (void*)&trt_Escape},
      {"GetSystemPaletteEntries", (void*)&trt_GetSystemPaletteEntries},
      {"GetNearestPaletteIndex", (void*)&trt_GetNearestPaletteIndex},
      {"GetFontData", (void*)&trt_GetFontData},
      {"SetGraphicsMode", (void*)&trt_SetGraphicsMode},
      {"SetWorldTransform", (void*)&trt_SetWorldTransform},
      {"GetWorldTransform", (void*)&trt_GetWorldTransform},
      {"GdiAlphaBlend", (void*)&trt_GdiAlphaBlend},
      {"GetTextCharacterExtra", (void*)&trt_GetTextCharacterExtra},
      {"SetTextCharacterExtra", (void*)&trt_SetTextCharacterExtra},
      {"GetGraphicsMode", (void*)&trt_GetGraphicsMode},
      {"ModifyWorldTransform", (void*)&trt_ModifyWorldTransform},
      {"CombineTransform", (void*)&trt_CombineTransform},
      {"GetDCOrgEx", (void*)&trt_GetDCOrgEx},
      {"GetCurrentPositionEx", (void*)&trt_GetCurrentPositionEx},
      {"GetDCBrushColor", (void*)&trt_GetDCBrushColor},
      {"GetDCPenColor", (void*)&trt_GetDCPenColor},
      {"SetPixelV", (void*)&trt_SetPixelV},
      {"GetNearestColor", (void*)&trt_GetNearestColor},
      {"CreateICA", (void*)&trt_CreateICA},
      {"CreateICW", (void*)&trt_CreateICW},
      {"SetBrushOrgEx", (void*)&trt_SetBrushOrgEx},
      {"GetBrushOrgEx", (void*)&trt_GetBrushOrgEx},
      {"SetArcDirection", (void*)&trt_SetArcDirection},
      {"GetArcDirection", (void*)&trt_GetArcDirection},
      {"SetMiterLimit", (void*)&trt_SetMiterLimit},
      {"GetMiterLimit", (void*)&trt_GetMiterLimit},
      {"GdiGetBatchLimit", (void*)&trt_GdiGetBatchLimit},
      {"GdiSetBatchLimit", (void*)&trt_GdiSetBatchLimit},
      {"SetBoundsRect", (void*)&trt_SetBoundsRect},
      {"GetBoundsRect", (void*)&trt_GetBoundsRect},
      {"CreateRoundRectRgn", (void*)&trt_CreateRoundRectRgn},
      {"CreatePolyPolygonRgn", (void*)&trt_CreatePolyPolygonRgn},
      {"EqualRgn", (void*)&trt_EqualRgn},
      {"OffsetClipRgn", (void*)&trt_OffsetClipRgn},
      {"GetRegionData", (void*)&trt_GetRegionData},
      {"ExtCreateRegion", (void*)&trt_ExtCreateRegion},
      {"GetRandomRgn", (void*)&trt_GetRandomRgn},
      {"FillRgn", (void*)&trt_FillRgn},
      {"FrameRgn", (void*)&trt_FrameRgn},
      {"PaintRgn", (void*)&trt_PaintRgn},
      {"InvertRgn", (void*)&trt_InvertRgn},
      {"GdiTransparentBlt", (void*)&trt_GdiTransparentBlt},
      {"GdiGradientFill", (void*)&trt_GdiGradientFill},
      {"CreateBitmapIndirect", (void*)&trt_CreateBitmapIndirect},
      {"GetBitmapBits", (void*)&trt_GetBitmapBits},
      {"SetBitmapBits", (void*)&trt_SetBitmapBits},
      {"SetBitmapDimensionEx", (void*)&trt_SetBitmapDimensionEx},
      {"GetBitmapDimensionEx", (void*)&trt_GetBitmapDimensionEx},
      {"AddFontMemResourceEx", (void*)&trt_AddFontMemResourceEx},
      {"RemoveFontMemResourceEx", (void*)&trt_RemoveFontMemResourceEx},
      {"AddFontResourceExA", (void*)&trt_AddFontResourceExA},
      {"RemoveFontResourceExA", (void*)&trt_RemoveFontResourceExA},
      {"EnumFontFamiliesA", (void*)&trt_EnumFontFamiliesA},
      {"EnumFontFamiliesW", (void*)&trt_EnumFontFamiliesW},
      {"EnumFontFamiliesExA", (void*)&trt_EnumFontFamiliesExA},
      {"EnumFontsA", (void*)&trt_EnumFontsA},
      {"EnumFontsW", (void*)&trt_EnumFontsW},
      {"GetFontUnicodeRanges", (void*)&trt_GetFontUnicodeRanges},
      {"GetGlyphIndicesA", (void*)&trt_GetGlyphIndicesA},
      {"GetTextFaceW", (void*)&trt_GetTextFaceW},
      {"GetTextFaceA", (void*)&trt_GetTextFaceA},
      {"GetCharABCWidthsW", (void*)&trt_GetCharABCWidthsW},
      {"GetCharABCWidthsA", (void*)&trt_GetCharABCWidthsA},
      {"GetCharWidthFloatW", (void*)&trt_GetCharWidthFloatW},
      {"GetCharWidthFloatA", (void*)&trt_GetCharWidthFloatA},
      {"GetKerningPairsA", (void*)&trt_GetKerningPairsA},
      {"GetTextCharset", (void*)&trt_GetTextCharset},
      {"GetTextCharsetInfo", (void*)&trt_GetTextCharsetInfo},
      {"ResizePalette", (void*)&trt_ResizePalette},
      {"AnimatePalette", (void*)&trt_AnimatePalette},
      {"GetSystemPaletteUse", (void*)&trt_GetSystemPaletteUse},
      {"SetSystemPaletteUse", (void*)&trt_SetSystemPaletteUse},
      {"GetICMProfileA", (void*)&trt_GetICMProfileA},
      {"SetICMMode", (void*)&trt_SetICMMode},
      {"PolyPolygon", (void*)&trt_PolyPolygon},
      {"PolyPolyline", (void*)&trt_PolyPolyline},
      // R17 gdi honesty slice: real blit/draw/text + named metafile/printer/ICM
      {"MaskBlt", (void*)&trt_MaskBlt},
      {"PlgBlt", (void*)&trt_PlgBlt},
      {"FloodFill", (void*)&trt_FloodFill},
      {"ExtFloodFill", (void*)&trt_ExtFloodFill},
      {"AngleArc", (void*)&trt_AngleArc},
      {"ArcTo", (void*)&trt_ArcTo},
      {"PolyDraw", (void*)&trt_PolyDraw},
      {"CreateEllipticRgnIndirect", (void*)&trt_CreateEllipticRgnIndirect},
      {"TabbedTextOutA", (void*)&trt_gdi_TabbedTextOutA},
      {"TabbedTextOutW", (void*)&trt_gdi_TabbedTextOutW},
      {"GetTabbedTextExtentA", (void*)&trt_gdi_GetTabbedTextExtentA},
      {"GetTabbedTextExtentW", (void*)&trt_gdi_GetTabbedTextExtentW},
      {"PolyTextOutA", (void*)&trt_PolyTextOutA},
      {"PolyTextOutW", (void*)&trt_PolyTextOutW},
      {"CreateMetaFileA", (void*)&trt_CreateMetaFileA},
      {"CreateMetaFileW", (void*)&trt_CreateMetaFileW},
      {"CloseMetaFile", (void*)&trt_CloseMetaFile},
      {"DeleteMetaFile", (void*)&trt_DeleteMetaFile},
      {"GetMetaFileA", (void*)&trt_GetMetaFileA},
      {"GetMetaFileW", (void*)&trt_GetMetaFileW},
      {"PlayMetaFile", (void*)&trt_PlayMetaFile},
      {"EnumMetaFile", (void*)&trt_EnumMetaFile},
      {"GetMetaFileBitsEx", (void*)&trt_GetMetaFileBitsEx},
      {"SetMetaFileBitsEx", (void*)&trt_SetMetaFileBitsEx},
      {"CreateEnhMetaFileA", (void*)&trt_CreateEnhMetaFileA},
      {"CreateEnhMetaFileW", (void*)&trt_CreateEnhMetaFileW},
      {"CloseEnhMetaFile", (void*)&trt_CloseEnhMetaFile},
      {"DeleteEnhMetaFile", (void*)&trt_DeleteEnhMetaFile},
      {"GetEnhMetaFileA", (void*)&trt_GetEnhMetaFileA},
      {"GetEnhMetaFileW", (void*)&trt_GetEnhMetaFileW},
      {"CopyEnhMetaFileA", (void*)&trt_CopyEnhMetaFileA},
      {"CopyEnhMetaFileW", (void*)&trt_CopyEnhMetaFileW},
      {"PlayEnhMetaFile", (void*)&trt_PlayEnhMetaFile},
      {"EnumEnhMetaFile", (void*)&trt_EnumEnhMetaFile},
      {"GetEnhMetaFileBits", (void*)&trt_GetEnhMetaFileBits},
      {"SetEnhMetaFileBits", (void*)&trt_SetEnhMetaFileBits},
      {"GetEnhMetaFileHeader", (void*)&trt_GetEnhMetaFileHeader},
      {"GetEnhMetaFileDescriptionA", (void*)&trt_GetEnhMetaFileDescriptionA},
      {"GetEnhMetaFileDescriptionW", (void*)&trt_GetEnhMetaFileDescriptionW},
      {"GetEnhMetaFilePaletteEntries", (void*)&trt_GetEnhMetaFilePaletteEntries},
      {"GetWinMetaFileBits", (void*)&trt_GetWinMetaFileBits},
      {"SetWinMetaFileBits", (void*)&trt_SetWinMetaFileBits},
      {"StartDocA", (void*)&trt_StartDocA},
      {"StartDocW", (void*)&trt_StartDocW},
      {"StartPage", (void*)&trt_StartPage},
      {"EndPage", (void*)&trt_EndPage},
      {"EndDoc", (void*)&trt_EndDoc},
      {"AbortDoc", (void*)&trt_AbortDoc},
      {"SetAbortProc", (void*)&trt_SetAbortProc},
      {"ResetDCA", (void*)&trt_ResetDCA},
      {"ResetDCW", (void*)&trt_ResetDCW},
      {"CreateColorSpaceA", (void*)&trt_CreateColorSpaceA},
      {"CreateColorSpaceW", (void*)&trt_CreateColorSpaceW},
      {"DeleteColorSpace", (void*)&trt_DeleteColorSpace},
      {"SetColorSpace", (void*)&trt_SetColorSpace},
      {"GetColorSpace", (void*)&trt_GetColorSpace},
      {"GetLogColorSpaceA", (void*)&trt_GetLogColorSpaceA},
      {"GetLogColorSpaceW", (void*)&trt_GetLogColorSpaceW},
      {"CheckColorsInGamut", (void*)&trt_CheckColorsInGamut},
      {"EnumICMProfilesA", (void*)&trt_EnumICMProfilesA},
      {"EnumICMProfilesW", (void*)&trt_EnumICMProfilesW},
      {"UpdateICMRegKeyA", (void*)&trt_UpdateICMRegKeyA},
      {"UpdateICMRegKeyW", (void*)&trt_UpdateICMRegKeyW},
      {"SetICMProfileA", (void*)&trt_SetICMProfileA},
      {"SetICMProfileW", (void*)&trt_SetICMProfileW},
      {"ColorMatchToTarget", (void*)&trt_ColorMatchToTarget},
      {"TranslateBitmapBits", (void*)&trt_TranslateBitmapBits},
  };
  trt_module_register("gdi32.dll", TRT_ROUTE_BUILTIN, k_gdi32_fns,
                      (int)(sizeof(k_gdi32_fns) / sizeof(k_gdi32_fns[0])));
  return 0;
}

} // extern "C"

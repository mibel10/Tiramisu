// tiramisu/src/trt/bridge_directshow.cpp
// DirectShow slice 1 (R5): registered honest surface + FilterGraph shell.
// See bridge_directshow.h for the honesty contract. In short: the COM
// objects are real and state-truthful, rendering always fails named
// (VFW_E_CANNOT_RENDER + EC_ERRORABORT), and nothing ever reports a
// cutscene as played. Slices 2+ (audio graph, AVI, host-MF decode) are
// density-gated on this slice's telemetry; see the R5 brief.
//
// GUIDs/IIDs below were verified 2026-12-22 against Wine's control.idl /
// devenum.idl / qedit.idl / amstream classes and the Wine-derived
// strmiids table -- never from memory. (The paused honest-surfaces
// draft had three wrong GUID tails: CaptureGraphBuilder2,
// FilterGraphNoThread and VideoMixingRenderer9; the verified values
// here differ from that draft on purpose.)
#include "bridge_directshow.h"
#include "bridge_ole.h"
#include "thunk.h"
#include "trt.h"

#include <atomic>
#include <mutex>
#include <set>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

namespace {

// ---- HRESULTs (vfwmsgs.h values verified against Wine/MS docs) ----
constexpr i32 k_s_ok = 0;
constexpr i32 k_s_false = 1;
constexpr i32 k_e_notimpl = (i32)0x80004001u;
constexpr i32 k_e_nointerface = (i32)0x80004002u;
constexpr i32 k_e_pointer = (i32)0x80004003u;
constexpr i32 k_e_abort = (i32)0x80004004u;
constexpr i32 k_e_invalidarg = (i32)0x80070057u;
constexpr i32 k_regdb_e_classnotreg = (i32)0x80040154u;
constexpr i32 k_class_e_classnotavailable = (i32)0x80040111u;
constexpr i32 k_vfw_e_not_connected = (i32)0x80040209u;
constexpr i32 k_vfw_e_not_found = (i32)0x80040216u;
constexpr i32 k_vfw_e_cannot_connect = (i32)0x80040217u;
constexpr i32 k_vfw_e_cannot_render = (i32)0x80040218u;

// Event codes (evcode.h): EC_COMPLETE is never queued by this bridge.
constexpr i32 k_ec_errorabort = 0x03;

// OAFilterState / OAFALSE-OATRUE (control.idl).
constexpr i32 k_state_stopped = 0;
constexpr i32 k_oafalse = 0;
constexpr i32 k_oatrue = -1;

#define GUID_BYTES(a, b, c, d, e, f, g, h, i, j, k)                          \
  {                                                                           \
    (u8)((a) & 0xFF), (u8)(((a) >> 8) & 0xFF), (u8)(((a) >> 16) & 0xFF),      \
        (u8)(((a) >> 24) & 0xFF), (u8)((b) & 0xFF), (u8)(((b) >> 8) & 0xFF), \
        (u8)((c) & 0xFF), (u8)(((c) >> 8) & 0xFF), (u8)(d), (u8)(e),         \
        (u8)(f), (u8)(g), (u8)(h), (u8)(i), (u8)(j), (u8)(k)                  \
  }

// CLSIDs
const u8 k_clsid_filter_graph[16] = GUID_BYTES(
    0xe436ebb3, 0x524f, 0x11ce, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_clsid_filter_graph_no_thread[16] = GUID_BYTES(
    0xe436ebb8, 0x524f, 0x11ce, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_clsid_capture_graph_builder2[16] = GUID_BYTES(
    0xbf87b6e1, 0x8c27, 0x11d0, 0xb3, 0xf0, 0x00, 0xaa, 0x00, 0x37, 0x61, 0xc5);
const u8 k_clsid_system_device_enum[16] = GUID_BYTES(
    0x62be5d10, 0x60eb, 0x11d0, 0xbd, 0x3b, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86);
const u8 k_clsid_am_multimedia_stream[16] = GUID_BYTES(
    0x49c47ce5, 0x9ba4, 0x11d0, 0x82, 0x12, 0x00, 0xc0, 0x4f, 0xc3, 0x2c, 0x45);
const u8 k_clsid_sample_grabber[16] = GUID_BYTES(
    0xc1f400a0, 0x3f08, 0x11d3, 0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37);
const u8 k_clsid_null_renderer[16] = GUID_BYTES(
    0xc1f400a4, 0x3f08, 0x11d3, 0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37);
const u8 k_clsid_vmr9[16] = GUID_BYTES(
    0x51b4abf3, 0x748f, 0x4e3b, 0xa2, 0x76, 0xc8, 0x28, 0x33, 0x0e, 0x92, 0x6a);

// IIDs
const u8 k_iid_unknown[16] = GUID_BYTES(
    0x00000000, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
const u8 k_iid_class_factory[16] = GUID_BYTES(
    0x00000001, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
const u8 k_iid_dispatch[16] = GUID_BYTES(
    0x00020400, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
const u8 k_iid_filter_graph[16] = GUID_BYTES(
    0x56a8689f, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_graph_builder[16] = GUID_BYTES(
    0x56a868a9, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_media_control[16] = GUID_BYTES(
    0x56a868b1, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_media_position[16] = GUID_BYTES(
    0x56a868b2, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_basic_audio[16] = GUID_BYTES(
    0x56a868b3, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_video_window[16] = GUID_BYTES(
    0x56a868b4, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_basic_video[16] = GUID_BYTES(
    0x56a868b5, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_media_event[16] = GUID_BYTES(
    0x56a868b6, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_media_event_ex[16] = GUID_BYTES(
    0x56a868c0, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_media_seeking[16] = GUID_BYTES(
    0x36b73880, 0xc2c8, 0x11cf, 0x8b, 0x46, 0x00, 0x80, 0x5f, 0x6c, 0xef, 0x60);
const u8 k_iid_capture_graph_builder2[16] = GUID_BYTES(
    0x93e5a4e0, 0x2d50, 0x11d2, 0xab, 0xfa, 0x00, 0xa0, 0xc9, 0xc6, 0xe3, 0x8d);
const u8 k_iid_create_dev_enum[16] = GUID_BYTES(
    0x29840822, 0x5b84, 0x11d0, 0xbd, 0x3b, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86);
const u8 k_time_format_media_time[16] = GUID_BYTES(
    0x7b785574, 0x8c82, 0x11cf, 0xbc, 0x0c, 0x00, 0xaa, 0x00, 0xac, 0x74, 0xf6);

bool guid_eq(const void* a, const u8* b) {
  return a && memcmp(a, b, 16) == 0;
}

// ---- named logging, once per key (extension / method) ----
std::mutex g_log_mu;
std::set<std::string> g_logged;

void log_once(const std::string& key, const std::string& line) {
  {
    std::lock_guard<std::mutex> lk(g_log_mu);
    if (!g_logged.insert(key).second) return;
  }
  trt_core_log(line.c_str());
}

i32 named_fail(const char* what, i32 hr, const char* verdict) {
  log_once(std::string("ds:") + what,
           std::string("quartz: ") + what + " -> " + verdict);
  return hr;
}

// Lowercase ASCII extension (".wmv") of a guest UTF-16 path, or "".
std::string path_extension(const u16* path) {
  if (!path) return std::string();
  std::string ext;
  for (const u16* p = path; *p; ++p) {
    if (*p == '/' || *p == '\\') {
      ext.clear();
    } else if (*p == '.') {
      ext = ".";
    } else if (!ext.empty() && ext.size() < 16) {
      char c = (*p < 128) ? (char)*p : '?';
      if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
      ext += c;
    }
  }
  return ext.size() > 1 ? ext : std::string();
}

// ---- COM object plumbing ----
// Every object is one allocation whose first member is obj_base; each
// interface is a sub-object {vtbl, base} so QueryInterface can hand out
// distinct pointers that share one refcount, as COM requires.
struct obj_base {
  std::atomic<u32> ref{1};
  void (*destroy)(void* self) = nullptr;
};
struct iface {
  const void** vtbl = nullptr;
  obj_base* base = nullptr;
};

u32 base_addref(obj_base* b) {
  return b->ref.fetch_add(1, std::memory_order_relaxed) + 1u;
}
u32 base_release(obj_base* b) {
  const u32 r = b->ref.fetch_sub(1, std::memory_order_acq_rel) - 1u;
  if (r == 0 && b->destroy) b->destroy(b);
  return r;
}
u32 TRT_GUEST_ABI iface_addref(void* self) {
  return base_addref(((iface*)self)->base);
}
u32 TRT_GUEST_ABI iface_release(void* self) {
  return base_release(((iface*)self)->base);
}

// IDispatch slots shared by the control interfaces: no type library is
// provided, so these fail named instead of pretending to dispatch.
i32 TRT_GUEST_ABI dispatch_get_type_info_count(void* self, u32* out) {
  (void)self;
  if (out) *out = 0;
  return named_fail("IDispatch::GetTypeInfoCount", k_e_notimpl,
                    "E_NOTIMPL (no DirectShow type library here)");
}
i32 TRT_GUEST_ABI dispatch_get_type_info(void* self, u32 index, u32 lcid,
                                         void** out) {
  (void)self;
  (void)index;
  (void)lcid;
  if (out) *out = nullptr;
  return named_fail("IDispatch::GetTypeInfo", k_e_notimpl,
                    "E_NOTIMPL (no DirectShow type library here)");
}
i32 TRT_GUEST_ABI dispatch_get_ids_of_names(void* self, const void* riid,
                                            void* names, u32 count, u32 lcid,
                                            void* dispids) {
  (void)self;
  (void)riid;
  (void)names;
  (void)count;
  (void)lcid;
  (void)dispids;
  return named_fail("IDispatch::GetIDsOfNames", k_e_notimpl,
                    "E_NOTIMPL (no DirectShow type library here)");
}
i32 TRT_GUEST_ABI dispatch_invoke(void* self, i32 dispid, const void* riid,
                                  u32 lcid, u16 flags, void* params,
                                  void* result, void* excep, u32* arg_err) {
  (void)self;
  (void)dispid;
  (void)riid;
  (void)lcid;
  (void)flags;
  (void)params;
  (void)result;
  (void)excep;
  (void)arg_err;
  return named_fail("IDispatch::Invoke", k_e_notimpl,
                    "E_NOTIMPL (no DirectShow type library here)");
}
#define DS_DISPATCH_SLOTS                                                     \
  (const void*)&dispatch_get_type_info_count,                                 \
      (const void*)&dispatch_get_type_info,                                   \
      (const void*)&dispatch_get_ids_of_names, (const void*)&dispatch_invoke

void unk_addref(void* unk) {
  if (!unk) return;
  using fn = u32(TRT_GUEST_ABI*)(void*);
  const void** vt = *(const void***)unk;
  if (vt && vt[1]) ((fn)vt[1])(unk);
}
void unk_release(void* unk) {
  if (!unk) return;
  using fn = u32(TRT_GUEST_ABI*)(void*);
  const void** vt = *(const void***)unk;
  if (vt && vt[2]) ((fn)vt[2])(unk);
}

// ---- FilterGraph object ----
struct ds_event {
  i32 code;
  intptr_t param1;
  intptr_t param2;
};

struct graph_obj {
  obj_base base;
  iface graph_builder;
  iface media_control;
  iface media_event;
  iface media_seeking;
  iface media_position;
  iface basic_video;
  iface basic_audio;
  iface video_window;
  std::mutex mu;
  std::vector<ds_event> events;
  bool aborted = false;
  intptr_t log_file = 0;
  // IMediaEventEx notify state (stored; RenderFile already failed
  // synchronously, so no window message is ever posted for it).
  intptr_t notify_hwnd = 0;
  i32 notify_msg = 0;
  intptr_t notify_instance = 0;
  i32 notify_flags = 0;
  // IBasicAudio (stored, applies when a renderer exists -- slice 2+).
  i32 volume = 0;
  i32 balance = 0;
  // IBasicVideo destination/source rects (stored; no video exists).
  i32 dst_left = 0, dst_top = 0, dst_width = 0, dst_height = 0;
  i32 src_left = 0, src_top = 0, src_width = 0, src_height = 0;
  // IVideoWindow properties (stored; no window exists).
  std::vector<u16> caption;
  i32 win_style = 0, win_style_ex = 0, auto_show = 0, win_state = 0;
  i32 bg_palette = 0, visible_put = 0;
  i32 win_left = 0, win_top = 0, win_width = 0, win_height = 0;
  intptr_t owner = 0, drain = 0;
  i32 border_color = 0, cursor_hidden = 0;
};

graph_obj* graph_from(void* self) {
  return (graph_obj*)((iface*)self)->base;
}

void graph_queue_errorabort(graph_obj* g, i32 hr) {
  std::lock_guard<std::mutex> lk(g->mu);
  g->events.push_back({k_ec_errorabort, (intptr_t)hr, 0});
}

// The one rendering verdict slice 1 can give. Logs once per extension,
// queues EC_ERRORABORT so WaitForCompletion/GetEvent waiters wake with
// the failure instead of hanging, and returns VFW_E_CANNOT_RENDER.
i32 graph_cannot_render(graph_obj* g, const char* method,
                        const u16* filename) {
  const std::string ext = path_extension(filename);
  log_once("ds:render:" + ext,
           std::string("quartz: ") + method + " " +
               (ext.empty() ? std::string("(no extension)") : ext) +
               " unsupported (no DirectShow decoder) -- cutscene skipped, "
               "VFW_E_CANNOT_RENDER + EC_ERRORABORT");
  graph_queue_errorabort(g, k_vfw_e_cannot_render);
  return k_vfw_e_cannot_render;
}

i32 TRT_GUEST_ABI graph_qi(void* self, const void* riid, void** out) {
  if (!out) return k_e_pointer;
  *out = nullptr;
  if (!riid) return k_e_pointer;
  graph_obj* g = graph_from(self);
  iface* found = nullptr;
  if (guid_eq(riid, k_iid_unknown) || guid_eq(riid, k_iid_filter_graph) ||
      guid_eq(riid, k_iid_graph_builder))
    found = &g->graph_builder;
  else if (guid_eq(riid, k_iid_media_control) ||
           guid_eq(riid, k_iid_dispatch))
    found = &g->media_control;
  else if (guid_eq(riid, k_iid_media_event) ||
           guid_eq(riid, k_iid_media_event_ex))
    found = &g->media_event;
  else if (guid_eq(riid, k_iid_media_seeking))
    found = &g->media_seeking;
  else if (guid_eq(riid, k_iid_media_position))
    found = &g->media_position;
  else if (guid_eq(riid, k_iid_basic_video))
    found = &g->basic_video;
  else if (guid_eq(riid, k_iid_basic_audio))
    found = &g->basic_audio;
  else if (guid_eq(riid, k_iid_video_window))
    found = &g->video_window;
  if (!found) return k_e_nointerface;
  base_addref(&g->base);
  *out = found;
  return k_s_ok;
}
#define DS_GRAPH_IUNKNOWN                                                     \
  (const void*)&graph_qi, (const void*)&iface_addref,                         \
      (const void*)&iface_release

// ---- IEnumFilters: truthful-empty (the graph holds no filters) ----
struct enum_filters_obj {
  obj_base base;
  iface self;
};
i32 TRT_GUEST_ABI enum_filters_qi(void* self, const void* riid, void** out) {
  if (!out) return k_e_pointer;
  *out = nullptr;
  if (!guid_eq(riid, k_iid_unknown)) return k_e_nointerface;
  enum_filters_obj* e = (enum_filters_obj*)((iface*)self)->base;
  base_addref(&e->base);
  *out = &e->self;
  return k_s_ok;
}
i32 TRT_GUEST_ABI enum_filters_next(void* self, u32 count, void** filters,
                                    u32* fetched) {
  (void)self;
  (void)count;
  if (filters) *filters = nullptr;
  if (fetched) *fetched = 0;
  return k_s_false;
}
i32 TRT_GUEST_ABI enum_filters_skip(void* self, u32 count) {
  (void)self;
  (void)count;
  return k_s_false;
}
i32 TRT_GUEST_ABI enum_filters_reset(void* self) {
  (void)self;
  return k_s_ok;
}
void enum_filters_destroy(void* p) { delete (enum_filters_obj*)p; }
i32 TRT_GUEST_ABI enum_filters_clone(void* self, void** out);
const void* k_enum_filters_vtbl[] = {
    (const void*)&enum_filters_qi, (const void*)&iface_addref,
    (const void*)&iface_release,   (const void*)&enum_filters_next,
    (const void*)&enum_filters_skip, (const void*)&enum_filters_reset,
    (const void*)&enum_filters_clone,
};
enum_filters_obj* make_enum_filters() {
  auto* e = new enum_filters_obj();
  e->base.destroy = &enum_filters_destroy;
  e->self = {k_enum_filters_vtbl, &e->base};
  return e;
}
i32 TRT_GUEST_ABI enum_filters_clone(void* self, void** out) {
  (void)self;
  if (!out) return k_e_pointer;
  *out = &make_enum_filters()->self;
  return k_s_ok;
}

// ---- IGraphBuilder / IFilterGraph ----
i32 TRT_GUEST_ABI gb_add_filter(void* self, void* filter, const u16* name) {
  (void)self;
  (void)filter;
  (void)name;
  return named_fail("IGraphBuilder::AddFilter", k_e_notimpl,
                    "E_NOTIMPL (no DirectShow filter graph here; guest "
                    "filters cannot be hosted)");
}
i32 TRT_GUEST_ABI gb_remove_filter(void* self, void* filter) {
  (void)self;
  if (!filter) return k_e_pointer;
  return named_fail("IGraphBuilder::RemoveFilter", k_vfw_e_not_found,
                    "VFW_E_NOT_FOUND (the graph holds no filters)");
}
i32 TRT_GUEST_ABI gb_enum_filters(void* self, void** out) {
  (void)self;
  if (!out) return k_e_pointer;
  *out = &make_enum_filters()->self;
  return k_s_ok;
}
i32 TRT_GUEST_ABI gb_find_filter_by_name(void* self, const u16* name,
                                         void** out) {
  (void)self;
  (void)name;
  if (out) *out = nullptr;
  return named_fail("IGraphBuilder::FindFilterByName", k_vfw_e_not_found,
                    "VFW_E_NOT_FOUND (the graph holds no filters)");
}
i32 TRT_GUEST_ABI gb_connect_direct(void* self, void* pin_out, void* pin_in,
                                    const void* media_type) {
  (void)pin_out;
  (void)pin_in;
  (void)media_type;
  return graph_cannot_render(graph_from(self), "ConnectDirect", nullptr);
}
i32 TRT_GUEST_ABI gb_reconnect(void* self, void* pin) {
  (void)pin;
  return graph_cannot_render(graph_from(self), "Reconnect", nullptr);
}
i32 TRT_GUEST_ABI gb_disconnect(void* self, void* pin) {
  (void)self;
  (void)pin;
  return named_fail("IGraphBuilder::Disconnect", k_vfw_e_not_connected,
                    "VFW_E_NOT_CONNECTED (nothing is connected)");
}
i32 TRT_GUEST_ABI gb_set_default_sync_source(void* self) {
  (void)self;
  // Truthful no-op: a stopped graph with no filters needs no clock.
  return k_s_ok;
}
i32 TRT_GUEST_ABI gb_connect(void* self, void* pin_out, void* pin_in) {
  (void)pin_out;
  (void)pin_in;
  return graph_cannot_render(graph_from(self), "Connect", nullptr);
}
i32 TRT_GUEST_ABI gb_render(void* self, void* pin_out) {
  (void)pin_out;
  return graph_cannot_render(graph_from(self), "Render", nullptr);
}
i32 TRT_GUEST_ABI gb_render_file(void* self, const u16* file,
                                 const u16* playlist) {
  (void)playlist;
  if (!file) return k_e_pointer;
  return graph_cannot_render(graph_from(self), "RenderFile", file);
}
i32 TRT_GUEST_ABI gb_add_source_filter(void* self, const u16* file,
                                       const u16* name, void** out) {
  (void)name;
  if (out) *out = nullptr;
  if (!file) return k_e_pointer;
  return graph_cannot_render(graph_from(self), "AddSourceFilter", file);
}
i32 TRT_GUEST_ABI gb_set_log_file(void* self, intptr_t handle) {
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  g->log_file = handle;
  return k_s_ok;
}
i32 TRT_GUEST_ABI gb_abort(void* self) {
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  g->aborted = true;
  return k_s_ok;
}
i32 TRT_GUEST_ABI gb_should_operation_continue(void* self) {
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  return g->aborted ? k_s_false : k_s_ok;
}
const void* k_graph_builder_vtbl[] = {
    DS_GRAPH_IUNKNOWN,
    (const void*)&gb_add_filter,
    (const void*)&gb_remove_filter,
    (const void*)&gb_enum_filters,
    (const void*)&gb_find_filter_by_name,
    (const void*)&gb_connect_direct,
    (const void*)&gb_reconnect,
    (const void*)&gb_disconnect,
    (const void*)&gb_set_default_sync_source,
    (const void*)&gb_connect,
    (const void*)&gb_render,
    (const void*)&gb_render_file,
    (const void*)&gb_add_source_filter,
    (const void*)&gb_set_log_file,
    (const void*)&gb_abort,
    (const void*)&gb_should_operation_continue,
};

// ---- IMediaControl ----
i32 media_control_not_connected(const char* method) {
  return named_fail(method, k_vfw_e_not_connected,
                    "VFW_E_NOT_CONNECTED (the graph is unrendered; no "
                    "DirectShow decoder -- cutscene skipped)");
}
i32 TRT_GUEST_ABI mc_run(void* self) {
  (void)self;
  return media_control_not_connected("IMediaControl::Run");
}
i32 TRT_GUEST_ABI mc_pause(void* self) {
  (void)self;
  return media_control_not_connected("IMediaControl::Pause");
}
i32 TRT_GUEST_ABI mc_stop(void* self) {
  (void)self;
  return k_s_ok;  // already stopped, truthfully
}
i32 TRT_GUEST_ABI mc_get_state(void* self, i32 timeout_ms, i32* state) {
  (void)self;
  (void)timeout_ms;
  if (!state) return k_e_pointer;
  *state = k_state_stopped;
  return k_s_ok;
}
i32 TRT_GUEST_ABI mc_render_file(void* self, const u16* file) {
  if (!file) return k_e_pointer;
  return graph_cannot_render(graph_from(self), "RenderFile", file);
}
i32 TRT_GUEST_ABI mc_add_source_filter(void* self, const u16* file,
                                       void** out) {
  if (out) *out = nullptr;
  if (!file) return k_e_pointer;
  return graph_cannot_render(graph_from(self), "AddSourceFilter", file);
}
i32 TRT_GUEST_ABI mc_get_filter_collection(void* self, void** out) {
  (void)self;
  if (out) *out = nullptr;
  return named_fail("IMediaControl::get_FilterCollection", k_e_notimpl,
                    "E_NOTIMPL (no Automation filter collection here)");
}
i32 TRT_GUEST_ABI mc_get_reg_filter_collection(void* self, void** out) {
  (void)self;
  if (out) *out = nullptr;
  return named_fail("IMediaControl::get_RegFilterCollection", k_e_notimpl,
                    "E_NOTIMPL (no registered DirectShow filters here)");
}
i32 TRT_GUEST_ABI mc_stop_when_ready(void* self) {
  (void)self;
  return k_s_ok;  // already stopped, truthfully
}
const void* k_media_control_vtbl[] = {
    DS_GRAPH_IUNKNOWN, DS_DISPATCH_SLOTS,
    (const void*)&mc_run,
    (const void*)&mc_pause,
    (const void*)&mc_stop,
    (const void*)&mc_get_state,
    (const void*)&mc_render_file,
    (const void*)&mc_add_source_filter,
    (const void*)&mc_get_filter_collection,
    (const void*)&mc_get_reg_filter_collection,
    (const void*)&mc_stop_when_ready,
};

// ---- IMediaEvent / IMediaEventEx ----
i32 TRT_GUEST_ABI me_get_event_handle(void* self, intptr_t* handle) {
  (void)self;
  if (handle) *handle = 0;
  return named_fail("IMediaEvent::GetEventHandle", k_e_notimpl,
                    "E_NOTIMPL (no waitable event handle; use GetEvent / "
                    "WaitForCompletion, which return the queued "
                    "EC_ERRORABORT immediately)");
}
i32 TRT_GUEST_ABI me_get_event(void* self, i32* code, intptr_t* param1,
                               intptr_t* param2, i32 timeout_ms) {
  (void)timeout_ms;  // documented skip: never block (see header)
  if (!code || !param1 || !param2) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  if (g->events.empty()) {
    *code = 0;
    *param1 = 0;
    *param2 = 0;
    return k_e_abort;
  }
  const ds_event e = g->events.front();
  g->events.erase(g->events.begin());
  *code = e.code;
  *param1 = e.param1;
  *param2 = e.param2;
  return k_s_ok;
}
i32 TRT_GUEST_ABI me_wait_for_completion(void* self, i32 timeout_ms,
                                         i32* ev_code) {
  (void)timeout_ms;  // documented skip: never hang (see header)
  if (!ev_code) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  if (g->events.empty()) {
    *ev_code = 0;
    return k_e_abort;
  }
  // Peek, do not consume: GetEvent still drains the queued abort.
  *ev_code = g->events.front().code;
  return k_s_ok;
}
i32 TRT_GUEST_ABI me_cancel_default_handling(void* self, i32 code) {
  (void)self;
  (void)code;
  return k_s_ok;  // no default handling exists to cancel
}
i32 TRT_GUEST_ABI me_restore_default_handling(void* self, i32 code) {
  (void)self;
  (void)code;
  return k_s_ok;
}
i32 TRT_GUEST_ABI me_free_event_params(void* self, i32 code, intptr_t param1,
                                       intptr_t param2) {
  (void)self;
  (void)code;
  (void)param1;
  (void)param2;
  return k_s_ok;  // our event params own nothing
}
i32 TRT_GUEST_ABI me_set_notify_window(void* self, intptr_t hwnd, i32 msg,
                                       intptr_t instance) {
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  g->notify_hwnd = hwnd;
  g->notify_msg = msg;
  g->notify_instance = instance;
  return k_s_ok;
}
i32 TRT_GUEST_ABI me_set_notify_flags(void* self, i32 flags) {
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  g->notify_flags = flags;
  return k_s_ok;
}
i32 TRT_GUEST_ABI me_get_notify_flags(void* self, i32* flags) {
  if (!flags) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *flags = g->notify_flags;
  return k_s_ok;
}
const void* k_media_event_vtbl[] = {
    DS_GRAPH_IUNKNOWN, DS_DISPATCH_SLOTS,
    (const void*)&me_get_event_handle,
    (const void*)&me_get_event,
    (const void*)&me_wait_for_completion,
    (const void*)&me_cancel_default_handling,
    (const void*)&me_restore_default_handling,
    (const void*)&me_free_event_params,
    (const void*)&me_set_notify_window,
    (const void*)&me_set_notify_flags,
    (const void*)&me_get_notify_flags,
};

// ---- IMediaSeeking ----
i32 seeking_not_connected(const char* method) {
  return named_fail(method, k_vfw_e_not_connected,
                    "VFW_E_NOT_CONNECTED (unrendered graph has no "
                    "duration or position)");
}
i32 TRT_GUEST_ABI ms_get_capabilities(void* self, u32* caps) {
  (void)self;
  if (!caps) return k_e_pointer;
  *caps = 0;  // truthful: cannot seek
  return k_s_ok;
}
i32 TRT_GUEST_ABI ms_check_capabilities(void* self, u32* caps) {
  (void)self;
  if (!caps) return k_e_pointer;
  const u32 wanted = *caps;
  *caps = 0;
  return wanted == 0 ? k_s_ok : k_s_false;
}
i32 TRT_GUEST_ABI ms_is_format_supported(void* self, const void* format) {
  (void)self;
  if (!format) return k_e_pointer;
  return guid_eq(format, k_time_format_media_time) ? k_s_ok : k_s_false;
}
i32 write_media_time_format(void* format) {
  if (!format) return k_e_pointer;
  memcpy(format, k_time_format_media_time, 16);
  return k_s_ok;
}
i32 TRT_GUEST_ABI ms_query_preferred_format(void* self, void* format) {
  (void)self;
  return write_media_time_format(format);
}
i32 TRT_GUEST_ABI ms_get_time_format(void* self, void* format) {
  (void)self;
  return write_media_time_format(format);
}
i32 TRT_GUEST_ABI ms_is_using_time_format(void* self, const void* format) {
  (void)self;
  if (!format) return k_e_pointer;
  return guid_eq(format, k_time_format_media_time) ? k_s_ok : k_s_false;
}
i32 TRT_GUEST_ABI ms_set_time_format(void* self, const void* format) {
  (void)self;
  if (!format) return k_e_pointer;
  if (guid_eq(format, k_time_format_media_time)) return k_s_ok;
  return named_fail("IMediaSeeking::SetTimeFormat", k_e_invalidarg,
                    "E_INVALIDARG (only TIME_FORMAT_MEDIA_TIME)");
}
i32 seeking_out_i64(const char* method, i64* out) {
  if (!out) return k_e_pointer;
  *out = 0;
  return seeking_not_connected(method);
}
i32 TRT_GUEST_ABI ms_get_duration(void* self, i64* out) {
  (void)self;
  return seeking_out_i64("IMediaSeeking::GetDuration", out);
}
i32 TRT_GUEST_ABI ms_get_stop_position(void* self, i64* out) {
  (void)self;
  return seeking_out_i64("IMediaSeeking::GetStopPosition", out);
}
i32 TRT_GUEST_ABI ms_get_current_position(void* self, i64* out) {
  (void)self;
  return seeking_out_i64("IMediaSeeking::GetCurrentPosition", out);
}
i32 TRT_GUEST_ABI ms_convert_time_format(void* self, i64* target,
                                         const void* target_format,
                                         i64 source,
                                         const void* source_format) {
  (void)self;
  if (!target || !target_format || !source_format) return k_e_pointer;
  if (guid_eq(target_format, k_time_format_media_time) &&
      guid_eq(source_format, k_time_format_media_time)) {
    *target = source;
    return k_s_ok;
  }
  *target = 0;
  return named_fail("IMediaSeeking::ConvertTimeFormat", k_e_invalidarg,
                    "E_INVALIDARG (only TIME_FORMAT_MEDIA_TIME)");
}
i32 TRT_GUEST_ABI ms_set_positions(void* self, i64* current,
                                   u32 current_flags, i64* stop,
                                   u32 stop_flags) {
  (void)self;
  (void)current;
  (void)current_flags;
  (void)stop;
  (void)stop_flags;
  return seeking_not_connected("IMediaSeeking::SetPositions");
}
i32 TRT_GUEST_ABI ms_get_positions(void* self, i64* current, i64* stop) {
  (void)self;
  if (current) *current = 0;
  if (stop) *stop = 0;
  if (!current || !stop) return k_e_pointer;
  return seeking_not_connected("IMediaSeeking::GetPositions");
}
i32 TRT_GUEST_ABI ms_get_available(void* self, i64* earliest, i64* latest) {
  (void)self;
  if (earliest) *earliest = 0;
  if (latest) *latest = 0;
  if (!earliest || !latest) return k_e_pointer;
  return seeking_not_connected("IMediaSeeking::GetAvailable");
}
i32 TRT_GUEST_ABI ms_set_rate(void* self, double rate) {
  (void)self;
  if (rate == 1.0) return k_s_ok;
  return named_fail("IMediaSeeking::SetRate", k_e_notimpl,
                    "E_NOTIMPL (no playback, so no rate but 1.0)");
}
i32 TRT_GUEST_ABI ms_get_rate(void* self, double* rate) {
  (void)self;
  if (!rate) return k_e_pointer;
  *rate = 1.0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ms_get_preroll(void* self, i64* out) {
  (void)self;
  return seeking_out_i64("IMediaSeeking::GetPreroll", out);
}
const void* k_media_seeking_vtbl[] = {
    DS_GRAPH_IUNKNOWN,
    (const void*)&ms_get_capabilities,
    (const void*)&ms_check_capabilities,
    (const void*)&ms_is_format_supported,
    (const void*)&ms_query_preferred_format,
    (const void*)&ms_get_time_format,
    (const void*)&ms_is_using_time_format,
    (const void*)&ms_set_time_format,
    (const void*)&ms_get_duration,
    (const void*)&ms_get_stop_position,
    (const void*)&ms_get_current_position,
    (const void*)&ms_convert_time_format,
    (const void*)&ms_set_positions,
    (const void*)&ms_get_positions,
    (const void*)&ms_get_available,
    (const void*)&ms_set_rate,
    (const void*)&ms_get_rate,
    (const void*)&ms_get_preroll,
};

// ---- IMediaPosition ----
i32 position_out_double(const char* method, double* out) {
  if (!out) return k_e_pointer;
  *out = 0.0;
  return seeking_not_connected(method);
}
i32 TRT_GUEST_ABI mp_get_duration(void* self, double* out) {
  (void)self;
  return position_out_double("IMediaPosition::get_Duration", out);
}
i32 TRT_GUEST_ABI mp_put_current_position(void* self, double value) {
  (void)self;
  (void)value;
  return seeking_not_connected("IMediaPosition::put_CurrentPosition");
}
i32 TRT_GUEST_ABI mp_get_current_position(void* self, double* out) {
  (void)self;
  return position_out_double("IMediaPosition::get_CurrentPosition", out);
}
i32 TRT_GUEST_ABI mp_get_stop_time(void* self, double* out) {
  (void)self;
  return position_out_double("IMediaPosition::get_StopTime", out);
}
i32 TRT_GUEST_ABI mp_put_stop_time(void* self, double value) {
  (void)self;
  (void)value;
  return seeking_not_connected("IMediaPosition::put_StopTime");
}
i32 TRT_GUEST_ABI mp_get_preroll_time(void* self, double* out) {
  (void)self;
  return position_out_double("IMediaPosition::get_PrerollTime", out);
}
i32 TRT_GUEST_ABI mp_put_preroll_time(void* self, double value) {
  (void)self;
  (void)value;
  return seeking_not_connected("IMediaPosition::put_PrerollTime");
}
i32 TRT_GUEST_ABI mp_put_rate(void* self, double rate) {
  (void)self;
  if (rate == 1.0) return k_s_ok;
  return named_fail("IMediaPosition::put_Rate", k_e_notimpl,
                    "E_NOTIMPL (no playback, so no rate but 1.0)");
}
i32 TRT_GUEST_ABI mp_get_rate(void* self, double* rate) {
  (void)self;
  if (!rate) return k_e_pointer;
  *rate = 1.0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI mp_can_seek_forward(void* self, i32* out) {
  (void)self;
  if (!out) return k_e_pointer;
  *out = k_oafalse;
  return k_s_ok;
}
i32 TRT_GUEST_ABI mp_can_seek_backward(void* self, i32* out) {
  (void)self;
  if (!out) return k_e_pointer;
  *out = k_oafalse;
  return k_s_ok;
}
const void* k_media_position_vtbl[] = {
    DS_GRAPH_IUNKNOWN, DS_DISPATCH_SLOTS,
    (const void*)&mp_get_duration,
    (const void*)&mp_put_current_position,
    (const void*)&mp_get_current_position,
    (const void*)&mp_get_stop_time,
    (const void*)&mp_put_stop_time,
    (const void*)&mp_get_preroll_time,
    (const void*)&mp_put_preroll_time,
    (const void*)&mp_put_rate,
    (const void*)&mp_get_rate,
    (const void*)&mp_can_seek_forward,
    (const void*)&mp_can_seek_backward,
};

// ---- IBasicAudio (stored state; applies in slice 2+) ----
i32 TRT_GUEST_ABI ba_put_volume(void* self, i32 volume) {
  if (volume < -10000 || volume > 0) return k_e_invalidarg;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  g->volume = volume;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ba_get_volume(void* self, i32* volume) {
  if (!volume) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *volume = g->volume;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ba_put_balance(void* self, i32 balance) {
  if (balance < -10000 || balance > 10000) return k_e_invalidarg;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  g->balance = balance;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ba_get_balance(void* self, i32* balance) {
  if (!balance) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *balance = g->balance;
  return k_s_ok;
}
const void* k_basic_audio_vtbl[] = {
    DS_GRAPH_IUNKNOWN, DS_DISPATCH_SLOTS,
    (const void*)&ba_put_volume,
    (const void*)&ba_get_volume,
    (const void*)&ba_put_balance,
    (const void*)&ba_get_balance,
};

// ---- IBasicVideo ----
i32 video_not_connected(const char* method) {
  return named_fail(method, k_vfw_e_not_connected,
                    "VFW_E_NOT_CONNECTED (no video renderer or stream; "
                    "no geometry is invented)");
}
i32 video_out_i32(const char* method, i32* out) {
  if (!out) return k_e_pointer;
  *out = 0;
  return video_not_connected(method);
}
i32 TRT_GUEST_ABI bv_get_avg_time_per_frame(void* self, double* out) {
  (void)self;
  if (!out) return k_e_pointer;
  *out = 0.0;
  return video_not_connected("IBasicVideo::get_AvgTimePerFrame");
}
i32 TRT_GUEST_ABI bv_get_bit_rate(void* self, i32* out) {
  (void)self;
  return video_out_i32("IBasicVideo::get_BitRate", out);
}
i32 TRT_GUEST_ABI bv_get_bit_error_rate(void* self, i32* out) {
  (void)self;
  return video_out_i32("IBasicVideo::get_BitErrorRate", out);
}
i32 TRT_GUEST_ABI bv_get_video_width(void* self, i32* out) {
  (void)self;
  return video_out_i32("IBasicVideo::get_VideoWidth", out);
}
i32 TRT_GUEST_ABI bv_get_video_height(void* self, i32* out) {
  (void)self;
  return video_out_i32("IBasicVideo::get_VideoHeight", out);
}
#define DS_RECT_PUT(name, field)                                              \
  i32 TRT_GUEST_ABI name(void* self, i32 value) {                             \
    graph_obj* g = graph_from(self);                                          \
    std::lock_guard<std::mutex> lk(g->mu);                                    \
    g->field = value;                                                         \
    return k_s_ok;                                                            \
  }
#define DS_SRC_GET(name, method)                                              \
  i32 TRT_GUEST_ABI name(void* self, i32* out) {                              \
    (void)self;                                                               \
    return video_out_i32(method, out);                                        \
  }
#define DS_DST_GET(name, field)                                               \
  i32 TRT_GUEST_ABI name(void* self, i32* out) {                              \
    if (!out) return k_e_pointer;                                             \
    graph_obj* g = graph_from(self);                                          \
    std::lock_guard<std::mutex> lk(g->mu);                                    \
    *out = g->field;                                                          \
    return k_s_ok;                                                            \
  }
DS_RECT_PUT(bv_put_source_left, src_left)
DS_SRC_GET(bv_get_source_left, "IBasicVideo::get_SourceLeft")
DS_RECT_PUT(bv_put_source_width, src_width)
DS_SRC_GET(bv_get_source_width, "IBasicVideo::get_SourceWidth")
DS_RECT_PUT(bv_put_source_top, src_top)
DS_SRC_GET(bv_get_source_top, "IBasicVideo::get_SourceTop")
DS_RECT_PUT(bv_put_source_height, src_height)
DS_SRC_GET(bv_get_source_height, "IBasicVideo::get_SourceHeight")
DS_RECT_PUT(bv_put_destination_left, dst_left)
DS_DST_GET(bv_get_destination_left, dst_left)
DS_RECT_PUT(bv_put_destination_width, dst_width)
DS_DST_GET(bv_get_destination_width, dst_width)
DS_RECT_PUT(bv_put_destination_top, dst_top)
DS_DST_GET(bv_get_destination_top, dst_top)
DS_RECT_PUT(bv_put_destination_height, dst_height)
DS_DST_GET(bv_get_destination_height, dst_height)
i32 TRT_GUEST_ABI bv_set_source_position(void* self, i32 left, i32 top,
                                         i32 width, i32 height) {
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  g->src_left = left;
  g->src_top = top;
  g->src_width = width;
  g->src_height = height;
  return k_s_ok;
}
i32 TRT_GUEST_ABI bv_get_source_position(void* self, i32* left, i32* top,
                                         i32* width, i32* height) {
  (void)self;
  if (left) *left = 0;
  if (top) *top = 0;
  if (width) *width = 0;
  if (height) *height = 0;
  if (!left || !top || !width || !height) return k_e_pointer;
  return video_not_connected("IBasicVideo::GetSourcePosition");
}
i32 TRT_GUEST_ABI bv_set_default_source_position(void* self) {
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  g->src_left = g->src_top = g->src_width = g->src_height = 0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI bv_set_destination_position(void* self, i32 left, i32 top,
                                              i32 width, i32 height) {
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  g->dst_left = left;
  g->dst_top = top;
  g->dst_width = width;
  g->dst_height = height;
  return k_s_ok;
}
i32 TRT_GUEST_ABI bv_get_destination_position(void* self, i32* left,
                                              i32* top, i32* width,
                                              i32* height) {
  if (!left || !top || !width || !height) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *left = g->dst_left;
  *top = g->dst_top;
  *width = g->dst_width;
  *height = g->dst_height;
  return k_s_ok;
}
i32 TRT_GUEST_ABI bv_set_default_destination_position(void* self) {
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  g->dst_left = g->dst_top = g->dst_width = g->dst_height = 0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI bv_get_video_size(void* self, i32* width, i32* height) {
  (void)self;
  if (width) *width = 0;
  if (height) *height = 0;
  if (!width || !height) return k_e_pointer;
  return video_not_connected("IBasicVideo::GetVideoSize");
}
i32 TRT_GUEST_ABI bv_get_video_palette_entries(void* self, i32 start,
                                               i32 count, void* entries) {
  (void)self;
  (void)start;
  (void)count;
  (void)entries;
  return video_not_connected("IBasicVideo::GetVideoPaletteEntries");
}
i32 TRT_GUEST_ABI bv_get_current_image(void* self, i32* size, void* image) {
  (void)self;
  (void)image;
  if (size) *size = 0;
  return video_not_connected("IBasicVideo::GetCurrentImage");
}
i32 TRT_GUEST_ABI bv_is_using_default_source(void* self, i32* out) {
  if (!out) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *out = (g->src_left == 0 && g->src_top == 0 && g->src_width == 0 &&
          g->src_height == 0)
             ? k_oatrue
             : k_oafalse;
  return k_s_ok;
}
i32 TRT_GUEST_ABI bv_is_using_default_destination(void* self, i32* out) {
  if (!out) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *out = (g->dst_left == 0 && g->dst_top == 0 && g->dst_width == 0 &&
          g->dst_height == 0)
             ? k_oatrue
             : k_oafalse;
  return k_s_ok;
}
const void* k_basic_video_vtbl[] = {
    DS_GRAPH_IUNKNOWN, DS_DISPATCH_SLOTS,
    (const void*)&bv_get_avg_time_per_frame,
    (const void*)&bv_get_bit_rate,
    (const void*)&bv_get_bit_error_rate,
    (const void*)&bv_get_video_width,
    (const void*)&bv_get_video_height,
    (const void*)&bv_put_source_left,
    (const void*)&bv_get_source_left,
    (const void*)&bv_put_source_width,
    (const void*)&bv_get_source_width,
    (const void*)&bv_put_source_top,
    (const void*)&bv_get_source_top,
    (const void*)&bv_put_source_height,
    (const void*)&bv_get_source_height,
    (const void*)&bv_put_destination_left,
    (const void*)&bv_get_destination_left,
    (const void*)&bv_put_destination_width,
    (const void*)&bv_get_destination_width,
    (const void*)&bv_put_destination_top,
    (const void*)&bv_get_destination_top,
    (const void*)&bv_put_destination_height,
    (const void*)&bv_get_destination_height,
    (const void*)&bv_set_source_position,
    (const void*)&bv_get_source_position,
    (const void*)&bv_set_default_source_position,
    (const void*)&bv_set_destination_position,
    (const void*)&bv_get_destination_position,
    (const void*)&bv_set_default_destination_position,
    (const void*)&bv_get_video_size,
    (const void*)&bv_get_video_palette_entries,
    (const void*)&bv_get_current_image,
    (const void*)&bv_is_using_default_source,
    (const void*)&bv_is_using_default_destination,
};

// ---- IVideoWindow (stored properties; no window exists) ----
u16* make_bstr(const std::vector<u16>& s) {
  const u32 bytes = (u32)(s.size() * sizeof(u16));
  u8* raw = (u8*)ole_CoTaskMemAlloc(bytes + 4 + sizeof(u16));
  if (!raw) return nullptr;
  *(u32*)raw = bytes;
  u16* out = (u16*)(raw + 4);
  if (bytes) memcpy(out, s.data(), bytes);
  out[s.size()] = 0;
  return out;
}
i32 TRT_GUEST_ABI vw_put_caption(void* self, const u16* caption) {
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  g->caption.clear();
  if (caption)
    for (const u16* p = caption; *p; ++p) g->caption.push_back(*p);
  return k_s_ok;
}
i32 TRT_GUEST_ABI vw_get_caption(void* self, u16** caption) {
  if (!caption) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *caption = make_bstr(g->caption);
  return *caption ? k_s_ok : k_e_pointer;
}
#define DS_WIN_PUT(name, field)                                               \
  i32 TRT_GUEST_ABI name(void* self, i32 value) {                             \
    graph_obj* g = graph_from(self);                                          \
    std::lock_guard<std::mutex> lk(g->mu);                                    \
    g->field = value;                                                         \
    return k_s_ok;                                                            \
  }
#define DS_WIN_GET(name, field)                                               \
  i32 TRT_GUEST_ABI name(void* self, i32* out) {                              \
    if (!out) return k_e_pointer;                                             \
    graph_obj* g = graph_from(self);                                          \
    std::lock_guard<std::mutex> lk(g->mu);                                    \
    *out = g->field;                                                          \
    return k_s_ok;                                                            \
  }
DS_WIN_PUT(vw_put_window_style, win_style)
DS_WIN_GET(vw_get_window_style, win_style)
DS_WIN_PUT(vw_put_window_style_ex, win_style_ex)
DS_WIN_GET(vw_get_window_style_ex, win_style_ex)
DS_WIN_PUT(vw_put_auto_show, auto_show)
DS_WIN_GET(vw_get_auto_show, auto_show)
DS_WIN_PUT(vw_put_window_state, win_state)
DS_WIN_GET(vw_get_window_state, win_state)
DS_WIN_PUT(vw_put_background_palette, bg_palette)
DS_WIN_GET(vw_get_background_palette, bg_palette)
DS_WIN_PUT(vw_put_visible, visible_put)
i32 TRT_GUEST_ABI vw_get_visible(void* self, i32* out) {
  (void)self;
  if (!out) return k_e_pointer;
  *out = k_oafalse;  // no window exists, whatever was put
  return k_s_ok;
}
DS_WIN_PUT(vw_put_left, win_left)
DS_WIN_GET(vw_get_left, win_left)
DS_WIN_PUT(vw_put_width, win_width)
DS_WIN_GET(vw_get_width, win_width)
DS_WIN_PUT(vw_put_top, win_top)
DS_WIN_GET(vw_get_top, win_top)
DS_WIN_PUT(vw_put_height, win_height)
DS_WIN_GET(vw_get_height, win_height)
#define DS_WIN_PUT_PTR(name, field)                                           \
  i32 TRT_GUEST_ABI name(void* self, intptr_t value) {                        \
    graph_obj* g = graph_from(self);                                          \
    std::lock_guard<std::mutex> lk(g->mu);                                    \
    g->field = value;                                                         \
    return k_s_ok;                                                            \
  }
#define DS_WIN_GET_PTR(name, field)                                           \
  i32 TRT_GUEST_ABI name(void* self, intptr_t* out) {                         \
    if (!out) return k_e_pointer;                                             \
    graph_obj* g = graph_from(self);                                          \
    std::lock_guard<std::mutex> lk(g->mu);                                    \
    *out = g->field;                                                          \
    return k_s_ok;                                                            \
  }
DS_WIN_PUT_PTR(vw_put_owner, owner)
DS_WIN_GET_PTR(vw_get_owner, owner)
DS_WIN_PUT_PTR(vw_put_message_drain, drain)
DS_WIN_GET_PTR(vw_get_message_drain, drain)
DS_WIN_GET(vw_get_border_color, border_color)
DS_WIN_PUT(vw_put_border_color, border_color)
i32 TRT_GUEST_ABI vw_get_full_screen_mode(void* self, i32* out) {
  (void)self;
  if (!out) return k_e_pointer;
  *out = k_oafalse;
  return k_s_ok;
}
i32 TRT_GUEST_ABI vw_put_full_screen_mode(void* self, i32 value) {
  (void)self;
  if (value == k_oafalse) return k_s_ok;
  return named_fail("IVideoWindow::put_FullScreenMode", k_e_notimpl,
                    "E_NOTIMPL (no video window to make full-screen)");
}
i32 TRT_GUEST_ABI vw_set_window_foreground(void* self, i32 focus) {
  (void)self;
  (void)focus;
  return video_not_connected("IVideoWindow::SetWindowForeground");
}
i32 TRT_GUEST_ABI vw_notify_owner_message(void* self, intptr_t hwnd, i32 msg,
                                          intptr_t wparam, intptr_t lparam) {
  (void)self;
  (void)hwnd;
  (void)msg;
  (void)wparam;
  (void)lparam;
  return named_fail("IVideoWindow::NotifyOwnerMessage", k_e_notimpl,
                    "E_NOTIMPL (no video window receives messages)");
}
i32 TRT_GUEST_ABI vw_set_window_position(void* self, i32 left, i32 top,
                                         i32 width, i32 height) {
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  g->win_left = left;
  g->win_top = top;
  g->win_width = width;
  g->win_height = height;
  return k_s_ok;
}
i32 TRT_GUEST_ABI vw_get_window_position(void* self, i32* left, i32* top,
                                         i32* width, i32* height) {
  if (!left || !top || !width || !height) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *left = g->win_left;
  *top = g->win_top;
  *width = g->win_width;
  *height = g->win_height;
  return k_s_ok;
}
i32 vw_ideal_image_size(const char* method, i32* width, i32* height) {
  if (width) *width = 0;
  if (height) *height = 0;
  if (!width || !height) return k_e_pointer;
  return video_not_connected(method);
}
i32 TRT_GUEST_ABI vw_get_min_ideal_image_size(void* self, i32* width,
                                              i32* height) {
  (void)self;
  return vw_ideal_image_size("IVideoWindow::GetMinIdealImageSize", width,
                             height);
}
i32 TRT_GUEST_ABI vw_get_max_ideal_image_size(void* self, i32* width,
                                              i32* height) {
  (void)self;
  return vw_ideal_image_size("IVideoWindow::GetMaxIdealImageSize", width,
                             height);
}
i32 TRT_GUEST_ABI vw_get_restore_position(void* self, i32* left, i32* top,
                                          i32* width, i32* height) {
  return vw_get_window_position(self, left, top, width, height);
}
DS_WIN_PUT(vw_hide_cursor, cursor_hidden)
DS_WIN_GET(vw_is_cursor_hidden, cursor_hidden)
const void* k_video_window_vtbl[] = {
    DS_GRAPH_IUNKNOWN, DS_DISPATCH_SLOTS,
    (const void*)&vw_put_caption,
    (const void*)&vw_get_caption,
    (const void*)&vw_put_window_style,
    (const void*)&vw_get_window_style,
    (const void*)&vw_put_window_style_ex,
    (const void*)&vw_get_window_style_ex,
    (const void*)&vw_put_auto_show,
    (const void*)&vw_get_auto_show,
    (const void*)&vw_put_window_state,
    (const void*)&vw_get_window_state,
    (const void*)&vw_put_background_palette,
    (const void*)&vw_get_background_palette,
    (const void*)&vw_put_visible,
    (const void*)&vw_get_visible,
    (const void*)&vw_put_left,
    (const void*)&vw_get_left,
    (const void*)&vw_put_width,
    (const void*)&vw_get_width,
    (const void*)&vw_put_top,
    (const void*)&vw_get_top,
    (const void*)&vw_put_height,
    (const void*)&vw_get_height,
    (const void*)&vw_put_owner,
    (const void*)&vw_get_owner,
    (const void*)&vw_put_message_drain,
    (const void*)&vw_get_message_drain,
    (const void*)&vw_get_border_color,
    (const void*)&vw_put_border_color,
    (const void*)&vw_get_full_screen_mode,
    (const void*)&vw_put_full_screen_mode,
    (const void*)&vw_set_window_foreground,
    (const void*)&vw_notify_owner_message,
    (const void*)&vw_set_window_position,
    (const void*)&vw_get_window_position,
    (const void*)&vw_get_min_ideal_image_size,
    (const void*)&vw_get_max_ideal_image_size,
    (const void*)&vw_get_restore_position,
    (const void*)&vw_hide_cursor,
    (const void*)&vw_is_cursor_hidden,
};

void graph_destroy(void* p) { delete (graph_obj*)p; }
graph_obj* make_graph() {
  auto* g = new graph_obj();
  g->base.destroy = &graph_destroy;
  g->graph_builder = {k_graph_builder_vtbl, &g->base};
  g->media_control = {k_media_control_vtbl, &g->base};
  g->media_event = {k_media_event_vtbl, &g->base};
  g->media_seeking = {k_media_seeking_vtbl, &g->base};
  g->media_position = {k_media_position_vtbl, &g->base};
  g->basic_video = {k_basic_video_vtbl, &g->base};
  g->basic_audio = {k_basic_audio_vtbl, &g->base};
  g->video_window = {k_video_window_vtbl, &g->base};
  log_once("ds:filtergraph",
           "quartz: FilterGraph created (honest shell: no DirectShow "
           "decoder/renderer -- cutscenes unsupported (skipped))");
  return g;
}
int graph_factory(const void* iid, void** out, void* user) {
  (void)user;
  if (!out) return k_e_pointer;
  *out = nullptr;
  graph_obj* g = make_graph();
  const i32 hr = graph_qi(&g->graph_builder, iid, out);
  base_release(&g->base);  // QI AddRef'd on success
  return hr;
}

// ---- CaptureGraphBuilder2 shell (qcap) ----
struct capture_obj {
  obj_base base;
  iface self;
  std::mutex mu;
  void* filter_graph = nullptr;  // AddRef'd guest IGraphBuilder
};
i32 TRT_GUEST_ABI capture_qi(void* self, const void* riid, void** out) {
  if (!out) return k_e_pointer;
  *out = nullptr;
  if (!guid_eq(riid, k_iid_unknown) &&
      !guid_eq(riid, k_iid_capture_graph_builder2))
    return k_e_nointerface;
  capture_obj* c = (capture_obj*)((iface*)self)->base;
  base_addref(&c->base);
  *out = &c->self;
  return k_s_ok;
}
i32 TRT_GUEST_ABI capture_set_filtergraph(void* self, void* graph) {
  capture_obj* c = (capture_obj*)((iface*)self)->base;
  std::lock_guard<std::mutex> lk(c->mu);
  unk_addref(graph);
  unk_release(c->filter_graph);
  c->filter_graph = graph;
  return k_s_ok;
}
i32 TRT_GUEST_ABI capture_get_filtergraph(void* self, void** out) {
  if (!out) return k_e_pointer;
  capture_obj* c = (capture_obj*)((iface*)self)->base;
  std::lock_guard<std::mutex> lk(c->mu);
  *out = c->filter_graph;
  unk_addref(*out);
  return *out ? k_s_ok : k_vfw_e_not_connected;
}
i32 TRT_GUEST_ABI capture_set_output_file_name(void* self,
                                               const void* media_type,
                                               const u16* file, void** filter,
                                               void** sink) {
  (void)self;
  (void)media_type;
  (void)file;
  if (filter) *filter = nullptr;
  if (sink) *sink = nullptr;
  return named_fail("ICaptureGraphBuilder2::SetOutputFileName",
                    k_vfw_e_cannot_render,
                    "VFW_E_CANNOT_RENDER (no capture graph here)");
}
i32 TRT_GUEST_ABI capture_find_interface(void* self, const void* category,
                                         const void* media_type, void* filter,
                                         const void* riid, void** out) {
  (void)self;
  (void)category;
  (void)media_type;
  (void)filter;
  (void)riid;
  if (out) *out = nullptr;
  return named_fail("ICaptureGraphBuilder2::FindInterface",
                    k_vfw_e_not_found,
                    "VFW_E_NOT_FOUND (no capture filters exist)");
}
i32 TRT_GUEST_ABI capture_render_stream(void* self, const void* category,
                                        const void* media_type, void* source,
                                        void* compressor, void* renderer) {
  (void)self;
  (void)category;
  (void)media_type;
  (void)source;
  (void)compressor;
  (void)renderer;
  return named_fail("ICaptureGraphBuilder2::RenderStream",
                    k_vfw_e_cannot_render,
                    "VFW_E_CANNOT_RENDER (no capture graph here)");
}
i32 TRT_GUEST_ABI capture_control_stream(void* self, const void* category,
                                         const void* media_type, void* filter,
                                         i64* start, i64* stop, u16 start_cookie,
                                         u16 stop_cookie) {
  (void)self;
  (void)category;
  (void)media_type;
  (void)filter;
  (void)start;
  (void)stop;
  (void)start_cookie;
  (void)stop_cookie;
  return named_fail("ICaptureGraphBuilder2::ControlStream", k_e_notimpl,
                    "E_NOTIMPL (no capture graph here)");
}
i32 TRT_GUEST_ABI capture_alloc_cap_file(void* self, const u16* file,
                                         u64 size) {
  (void)self;
  (void)file;
  (void)size;
  return named_fail("ICaptureGraphBuilder2::AllocCapFile", k_e_notimpl,
                    "E_NOTIMPL (no capture graph here)");
}
i32 TRT_GUEST_ABI capture_copy_capture_file(void* self, const u16* old_file,
                                            const u16* new_file,
                                            i32 allow_escalation,
                                            void* callback) {
  (void)self;
  (void)old_file;
  (void)new_file;
  (void)allow_escalation;
  (void)callback;
  return named_fail("ICaptureGraphBuilder2::CopyCaptureFile", k_e_notimpl,
                    "E_NOTIMPL (no capture graph here)");
}
i32 TRT_GUEST_ABI capture_find_pin(void* self, void* source,
                                   i32 pin_direction, const void* category,
                                   const void* media_type, i32 unconnected,
                                   i32 index, void** out) {
  (void)self;
  (void)source;
  (void)pin_direction;
  (void)category;
  (void)media_type;
  (void)unconnected;
  (void)index;
  if (out) *out = nullptr;
  return named_fail("ICaptureGraphBuilder2::FindPin", k_vfw_e_not_found,
                    "VFW_E_NOT_FOUND (no capture filters exist)");
}
const void* k_capture_vtbl[] = {
    (const void*)&capture_qi, (const void*)&iface_addref,
    (const void*)&iface_release,
    (const void*)&capture_set_filtergraph,
    (const void*)&capture_get_filtergraph,
    (const void*)&capture_set_output_file_name,
    (const void*)&capture_find_interface,
    (const void*)&capture_render_stream,
    (const void*)&capture_control_stream,
    (const void*)&capture_alloc_cap_file,
    (const void*)&capture_copy_capture_file,
    (const void*)&capture_find_pin,
};
void capture_destroy(void* p) {
  capture_obj* c = (capture_obj*)p;
  unk_release(c->filter_graph);
  delete c;
}
int capture_factory(const void* iid, void** out, void* user) {
  (void)user;
  if (!out) return k_e_pointer;
  *out = nullptr;
  auto* c = new capture_obj();
  c->base.destroy = &capture_destroy;
  c->self = {k_capture_vtbl, &c->base};
  const i32 hr = capture_qi(&c->self, iid, out);
  base_release(&c->base);
  return hr;
}

// ---- SystemDeviceEnum shell (devenum) ----
struct devenum_obj {
  obj_base base;
  iface self;
};
i32 TRT_GUEST_ABI devenum_qi(void* self, const void* riid, void** out) {
  if (!out) return k_e_pointer;
  *out = nullptr;
  if (!guid_eq(riid, k_iid_unknown) &&
      !guid_eq(riid, k_iid_create_dev_enum))
    return k_e_nointerface;
  devenum_obj* d = (devenum_obj*)((iface*)self)->base;
  base_addref(&d->base);
  *out = &d->self;
  return k_s_ok;
}
i32 TRT_GUEST_ABI devenum_create_class_enumerator(void* self,
                                                  const void* category,
                                                  void** out, u32 flags) {
  (void)self;
  (void)category;
  (void)flags;
  if (!out) return k_e_pointer;
  *out = nullptr;
  log_once("ds:devenum",
           "devenum: CreateClassEnumerator -> S_FALSE (no DirectShow "
           "capture/renderer devices exist here)");
  return k_s_false;  // truthful-empty, per SDK for an empty category
}
const void* k_devenum_vtbl[] = {
    (const void*)&devenum_qi, (const void*)&iface_addref,
    (const void*)&iface_release,
    (const void*)&devenum_create_class_enumerator,
};
void devenum_destroy(void* p) { delete (devenum_obj*)p; }
int devenum_factory(const void* iid, void** out, void* user) {
  (void)user;
  if (!out) return k_e_pointer;
  *out = nullptr;
  auto* d = new devenum_obj();
  d->base.destroy = &devenum_destroy;
  d->self = {k_devenum_vtbl, &d->base};
  const i32 hr = devenum_qi(&d->self, iid, out);
  base_release(&d->base);
  return hr;
}

// ---- Named-fail classes (amstream / qedit / VMR9) ----
struct named_class {
  const char* name;
  const char* fate;
};
int named_class_factory(const void* iid, void** out, void* user) {
  (void)iid;
  if (out) *out = nullptr;
  const named_class* cls = (const named_class*)user;
  if (cls)
    log_once(std::string("ds:class:") + cls->name,
             std::string("quartz: CoCreateInstance(CLSID_") + cls->name +
                 ") -> REGDB_E_CLASSNOTREG (" + cls->fate + ")");
  return k_regdb_e_classnotreg;
}
const named_class k_named_am_multimedia_stream = {
    "AMMultiMediaStream", "DirectX Media streams are not supported here"};
const named_class k_named_sample_grabber = {
    "SampleGrabber", "DirectShow filter graphs cannot host filters here"};
const named_class k_named_null_renderer = {
    "NullRenderer", "DirectShow filter graphs cannot host filters here"};
const named_class k_named_vmr9 = {
    "VideoMixingRenderer9",
    "the DirectShow Video Mixing Renderer is not supported here"};

// ---- IClassFactory for DllGetClassObject ----
struct factory_obj {
  obj_base base;
  iface self;
  int (*create)(const void* iid, void** out, void* user) = nullptr;
  void* user = nullptr;
};
i32 TRT_GUEST_ABI factory_qi(void* self, const void* riid, void** out) {
  if (!out) return k_e_pointer;
  *out = nullptr;
  if (!guid_eq(riid, k_iid_unknown) &&
      !guid_eq(riid, k_iid_class_factory))
    return k_e_nointerface;
  factory_obj* f = (factory_obj*)((iface*)self)->base;
  base_addref(&f->base);
  *out = &f->self;
  return k_s_ok;
}
i32 TRT_GUEST_ABI factory_create_instance(void* self, void* outer,
                                          const void* iid, void** out) {
  if (out) *out = nullptr;
  if (outer)
    return named_fail("IClassFactory::CreateInstance", k_e_invalidarg,
                      "E_INVALIDARG (aggregation is not supported)");
  factory_obj* f = (factory_obj*)((iface*)self)->base;
  return f->create(iid, out, f->user);
}
i32 TRT_GUEST_ABI factory_lock_server(void* self, i32 lock) {
  (void)self;
  (void)lock;
  return k_s_ok;  // builtin bridge is never unloaded
}
const void* k_factory_vtbl[] = {
    (const void*)&factory_qi, (const void*)&iface_addref,
    (const void*)&iface_release,
    (const void*)&factory_create_instance,
    (const void*)&factory_lock_server,
};
void factory_destroy(void* p) { delete (factory_obj*)p; }

struct class_entry {
  const u8* clsid;
  int (*create)(const void* iid, void** out, void* user);
  void* user;
};
// DllGetClassObject for one module: only that module's classes answer,
// everything else is CLASS_E_CLASSNOTAVAILABLE named.
i32 dll_get_class_object(const char* module, const class_entry* entries,
                         size_t count, const void* clsid, const void* iid,
                         void** out) {
  if (!clsid || !iid || !out) return k_e_invalidarg;
  *out = nullptr;
  for (size_t i = 0; i < count; ++i) {
    if (!guid_eq(clsid, entries[i].clsid)) continue;
    auto* f = new factory_obj();
    f->base.destroy = &factory_destroy;
    f->self = {k_factory_vtbl, &f->base};
    f->create = entries[i].create;
    f->user = entries[i].user;
    const i32 hr = factory_qi(&f->self, iid, out);
    base_release(&f->base);
    return hr;
  }
  return named_fail(module, k_class_e_classnotavailable,
                    "CLASS_E_CLASSNOTAVAILABLE (no such DirectShow class "
                    "in this module here)");
}
i32 dll_register_server(const char* module, const char* what) {
  return named_fail((std::string(module) + "::" + what).c_str(), k_e_notimpl,
                    "E_NOTIMPL (nothing is registered; no registry COM "
                    "server registration here)");
}

}  // namespace

extern "C" {

// ---- COM server exports, per module ----
#define DS_SERVER_EXPORTS(prefix, module)                                     \
  i32 TRT_GUEST_ABI prefix##_DllCanUnloadNow(void) { return k_s_false; }      \
  i32 TRT_GUEST_ABI prefix##_DllRegisterServer(void) {                        \
    return dll_register_server(module, "DllRegisterServer");                  \
  }                                                                           \
  i32 TRT_GUEST_ABI prefix##_DllUnregisterServer(void) {                      \
    return dll_register_server(module, "DllUnregisterServer");                \
  }                                                                           \
  i32 TRT_GUEST_ABI prefix##_DllInstall(int install, const u16* cmdline) {    \
    (void)install;                                                            \
    (void)cmdline;                                                            \
    return dll_register_server(module, "DllInstall");                         \
  }

DS_SERVER_EXPORTS(trt_ds_quartz, "quartz.dll")
DS_SERVER_EXPORTS(trt_ds_devenum, "devenum.dll")
DS_SERVER_EXPORTS(trt_ds_qcap, "qcap.dll")
DS_SERVER_EXPORTS(trt_ds_qedit, "qedit.dll")
DS_SERVER_EXPORTS(trt_ds_amstream, "amstream.dll")
DS_SERVER_EXPORTS(trt_ds_msdmo, "msdmo.dll")

i32 TRT_GUEST_ABI trt_ds_quartz_DllGetClassObject(const void* clsid,
                                                  const void* iid,
                                                  void** out) {
  static const class_entry k_entries[] = {
      {k_clsid_filter_graph, &graph_factory, nullptr},
      {k_clsid_filter_graph_no_thread, &graph_factory, nullptr},
  };
  return dll_get_class_object("quartz.dll::DllGetClassObject", k_entries,
                              sizeof(k_entries) / sizeof(k_entries[0]), clsid,
                              iid, out);
}
i32 TRT_GUEST_ABI trt_ds_devenum_DllGetClassObject(const void* clsid,
                                                   const void* iid,
                                                   void** out) {
  static const class_entry k_entries[] = {
      {k_clsid_system_device_enum, &devenum_factory, nullptr},
  };
  return dll_get_class_object("devenum.dll::DllGetClassObject", k_entries,
                              sizeof(k_entries) / sizeof(k_entries[0]), clsid,
                              iid, out);
}
i32 TRT_GUEST_ABI trt_ds_qcap_DllGetClassObject(const void* clsid,
                                                const void* iid, void** out) {
  static const class_entry k_entries[] = {
      {k_clsid_capture_graph_builder2, &capture_factory, nullptr},
  };
  return dll_get_class_object("qcap.dll::DllGetClassObject", k_entries,
                              sizeof(k_entries) / sizeof(k_entries[0]), clsid,
                              iid, out);
}
i32 TRT_GUEST_ABI trt_ds_qedit_DllGetClassObject(const void* clsid,
                                                 const void* iid, void** out) {
  return dll_get_class_object("qedit.dll::DllGetClassObject", nullptr, 0,
                              clsid, iid, out);
}
i32 TRT_GUEST_ABI trt_ds_amstream_DllGetClassObject(const void* clsid,
                                                    const void* iid,
                                                    void** out) {
  return dll_get_class_object("amstream.dll::DllGetClassObject", nullptr, 0,
                              clsid, iid, out);
}
i32 TRT_GUEST_ABI trt_ds_msdmo_DllGetClassObject(const void* clsid,
                                                 const void* iid, void** out) {
  return dll_get_class_object("msdmo.dll::DllGetClassObject", nullptr, 0,
                              clsid, iid, out);
}

// ---- AMGetErrorTextA/W (quartz): real text for the VFW codes this
// bridge returns; anything else is named by value, never invented. ----
const char* am_error_text(i32 hr, char* buf, size_t buf_size) {
  switch (hr) {
    case k_s_ok: return "The operation completed successfully.";
    case k_vfw_e_not_connected:
      return "The operation cannot be performed because the pins are not "
             "connected.";
    case k_vfw_e_not_found: return "An object or name was not found.";
    case k_vfw_e_cannot_connect:
      return "No combination of intermediate filters could be found to "
             "make the connection.";
    case k_vfw_e_cannot_render:
      return "No combination of filters could be found to render the "
             "stream.";
    default:
      snprintf(buf, buf_size, "DirectShow error 0x%08X", (unsigned)hr);
      return buf;
  }
}
u32 TRT_GUEST_ABI trt_ds_AMGetErrorTextA(i32 hr, char* buf, u32 max_len) {
  if (!buf || max_len == 0) return 0;
  char scratch[64];
  const char* text = am_error_text(hr, scratch, sizeof(scratch));
  const u32 len = (u32)strlen(text);
  const u32 copy = len < max_len - 1 ? len : max_len - 1;
  memcpy(buf, text, copy);
  buf[copy] = '\0';
  return copy;
}
u32 TRT_GUEST_ABI trt_ds_AMGetErrorTextW(i32 hr, u16* buf, u32 max_len) {
  if (!buf || max_len == 0) return 0;
  char scratch[64];
  const char* text = am_error_text(hr, scratch, sizeof(scratch));
  const u32 len = (u32)strlen(text);
  const u32 copy = len < max_len - 1 ? len : max_len - 1;
  for (u32 i = 0; i < copy; ++i) buf[i] = (u16)text[i];
  buf[copy] = 0;
  return copy;
}

// ---- msdmo.dll: no DMOs exist; enumeration is truthful-empty. ----
i32 TRT_GUEST_ABI trt_ds_DMOEnum(const void* category, u32 flags,
                                 u32 in_count, const void* in_types,
                                 u32 out_count, const void* out_types,
                                 void** enum_out) {
  (void)category;
  (void)flags;
  (void)in_count;
  (void)in_types;
  (void)out_count;
  (void)out_types;
  if (enum_out) *enum_out = nullptr;
  log_once("ds:dmoenum",
           "msdmo: DMOEnum -> S_FALSE (no DirectX Media Objects exist "
           "here)");
  return k_s_false;
}
i32 TRT_GUEST_ABI trt_ds_DMOGetName(const void* clsid, u16* name) {
  (void)clsid;
  if (name) name[0] = 0;
  return named_fail("msdmo::DMOGetName", k_regdb_e_classnotreg,
                    "REGDB_E_CLASSNOTREG (no DirectX Media Objects exist "
                    "here)");
}
i32 TRT_GUEST_ABI trt_ds_DMOGetTypes(const void* clsid, u32 in_requested,
                                     u32* in_supplied, void* in_types,
                                     u32 out_requested, u32* out_supplied,
                                     void* out_types) {
  (void)clsid;
  (void)in_requested;
  (void)in_types;
  (void)out_requested;
  (void)out_types;
  if (in_supplied) *in_supplied = 0;
  if (out_supplied) *out_supplied = 0;
  return named_fail("msdmo::DMOGetTypes", k_regdb_e_classnotreg,
                    "REGDB_E_CLASSNOTREG (no DirectX Media Objects exist "
                    "here)");
}
i32 TRT_GUEST_ABI trt_ds_DMORegister(const u16* name, const void* clsid,
                                     const void* category, u32 flags,
                                     u32 in_count, const void* in_types,
                                     u32 out_count, const void* out_types) {
  (void)name;
  (void)clsid;
  (void)category;
  (void)flags;
  (void)in_count;
  (void)in_types;
  (void)out_count;
  (void)out_types;
  return named_fail("msdmo::DMORegister", k_e_notimpl,
                    "E_NOTIMPL (DMO registration is not supported here)");
}
i32 TRT_GUEST_ABI trt_ds_DMOUnregister(const void* clsid,
                                       const void* category) {
  (void)clsid;
  (void)category;
  return named_fail("msdmo::DMOUnregister", k_regdb_e_classnotreg,
                    "REGDB_E_CLASSNOTREG (no DirectX Media Objects exist "
                    "here)");
}

}  // extern "C"

namespace {

constexpr unsigned char k_named = TRT_IMPL_NAMED_SILENT;
constexpr unsigned char k_real = TRT_IMPL_REAL;
#define DS_NAMED(name, fn) {name, (void*)&fn, k_named}
#define DS_REAL(name, fn) {name, (void*)&fn, k_real}
#define DS_COUNT(table) (int)(sizeof(table) / sizeof(table[0]))

const trt_named_fn k_quartz[] = {
    DS_NAMED("DllCanUnloadNow", trt_ds_quartz_DllCanUnloadNow),
    DS_REAL("DllGetClassObject", trt_ds_quartz_DllGetClassObject),
    DS_NAMED("DllRegisterServer", trt_ds_quartz_DllRegisterServer),
    DS_NAMED("DllUnregisterServer", trt_ds_quartz_DllUnregisterServer),
    DS_NAMED("DllInstall", trt_ds_quartz_DllInstall),
    DS_REAL("AMGetErrorTextA", trt_ds_AMGetErrorTextA),
    DS_REAL("AMGetErrorTextW", trt_ds_AMGetErrorTextW),
};
const trt_named_fn k_devenum[] = {
    DS_NAMED("DllCanUnloadNow", trt_ds_devenum_DllCanUnloadNow),
    DS_REAL("DllGetClassObject", trt_ds_devenum_DllGetClassObject),
    DS_NAMED("DllRegisterServer", trt_ds_devenum_DllRegisterServer),
    DS_NAMED("DllUnregisterServer", trt_ds_devenum_DllUnregisterServer),
    DS_NAMED("DllInstall", trt_ds_devenum_DllInstall),
};
const trt_named_fn k_qcap[] = {
    DS_NAMED("DllCanUnloadNow", trt_ds_qcap_DllCanUnloadNow),
    DS_REAL("DllGetClassObject", trt_ds_qcap_DllGetClassObject),
    DS_NAMED("DllRegisterServer", trt_ds_qcap_DllRegisterServer),
    DS_NAMED("DllUnregisterServer", trt_ds_qcap_DllUnregisterServer),
    DS_NAMED("DllInstall", trt_ds_qcap_DllInstall),
};
const trt_named_fn k_qedit[] = {
    DS_NAMED("DllCanUnloadNow", trt_ds_qedit_DllCanUnloadNow),
    DS_NAMED("DllGetClassObject", trt_ds_qedit_DllGetClassObject),
    DS_NAMED("DllRegisterServer", trt_ds_qedit_DllRegisterServer),
    DS_NAMED("DllUnregisterServer", trt_ds_qedit_DllUnregisterServer),
    DS_NAMED("DllInstall", trt_ds_qedit_DllInstall),
};
const trt_named_fn k_amstream[] = {
    DS_NAMED("DllCanUnloadNow", trt_ds_amstream_DllCanUnloadNow),
    DS_NAMED("DllGetClassObject", trt_ds_amstream_DllGetClassObject),
    DS_NAMED("DllRegisterServer", trt_ds_amstream_DllRegisterServer),
    DS_NAMED("DllUnregisterServer", trt_ds_amstream_DllUnregisterServer),
    DS_NAMED("DllInstall", trt_ds_amstream_DllInstall),
};
const trt_named_fn k_msdmo[] = {
    DS_NAMED("DllCanUnloadNow", trt_ds_msdmo_DllCanUnloadNow),
    DS_NAMED("DllGetClassObject", trt_ds_msdmo_DllGetClassObject),
    DS_NAMED("DllRegisterServer", trt_ds_msdmo_DllRegisterServer),
    DS_NAMED("DllUnregisterServer", trt_ds_msdmo_DllUnregisterServer),
    DS_NAMED("DllInstall", trt_ds_msdmo_DllInstall),
    DS_NAMED("DMOEnum", trt_ds_DMOEnum),
    DS_NAMED("DMOGetName", trt_ds_DMOGetName),
    DS_NAMED("DMOGetTypes", trt_ds_DMOGetTypes),
    DS_NAMED("DMORegister", trt_ds_DMORegister),
    DS_NAMED("DMOUnregister", trt_ds_DMOUnregister),
};

}  // namespace

extern "C" int trt_bridge_register_directshow(void) {
  trt_module_register("quartz.dll", TRT_ROUTE_BUILTIN, k_quartz,
                      DS_COUNT(k_quartz));
  trt_module_register("devenum.dll", TRT_ROUTE_BUILTIN, k_devenum,
                      DS_COUNT(k_devenum));
  // strmiids is a GUID data module: registered empty, like mfuuid.
  trt_module_register("strmiids.dll", TRT_ROUTE_BUILTIN, nullptr, 0);
  trt_module_register("qcap.dll", TRT_ROUTE_BUILTIN, k_qcap,
                      DS_COUNT(k_qcap));
  trt_module_register("qedit.dll", TRT_ROUTE_BUILTIN, k_qedit,
                      DS_COUNT(k_qedit));
  trt_module_register("amstream.dll", TRT_ROUTE_BUILTIN, k_amstream,
                      DS_COUNT(k_amstream));
  trt_module_register("msdmo.dll", TRT_ROUTE_BUILTIN, k_msdmo,
                      DS_COUNT(k_msdmo));

  trt_ole_register_class(k_clsid_filter_graph, &graph_factory, nullptr);
  trt_ole_register_class(k_clsid_filter_graph_no_thread, &graph_factory,
                         nullptr);
  trt_ole_register_class(k_clsid_capture_graph_builder2, &capture_factory,
                         nullptr);
  trt_ole_register_class(k_clsid_system_device_enum, &devenum_factory,
                         nullptr);
  trt_ole_register_class(k_clsid_am_multimedia_stream, &named_class_factory,
                         (void*)&k_named_am_multimedia_stream);
  trt_ole_register_class(k_clsid_sample_grabber, &named_class_factory,
                         (void*)&k_named_sample_grabber);
  trt_ole_register_class(k_clsid_null_renderer, &named_class_factory,
                         (void*)&k_named_null_renderer);
  trt_ole_register_class(k_clsid_vmr9, &named_class_factory,
                         (void*)&k_named_vmr9);
  return 0;
}

// tiramisu/src/trt/bridge_directshow.cpp
// DirectShow slices 1+2: registered honest surface, FilterGraph shell,
// and a real AVI/WAV/MP3/Ogg source+renderer engine (see the slice-2
// section below and bridge_directshow.h for the honesty contract).
// Unsupported containers/codecs still fail named (VFW_E_CANNOT_RENDER +
// EC_ERRORABORT); EC_COMPLETE is queued only at true end-of-stream.
//
// GUIDs/IIDs below were verified 2026-12-22 against Wine's control.idl /
// devenum.idl / qedit.idl / amstream classes and the Wine-derived
// strmiids table -- never from memory. (The paused honest-surfaces
// draft had three wrong GUID tails: CaptureGraphBuilder2,
// FilterGraphNoThread and VideoMixingRenderer9; the verified values
// here differ from that draft on purpose.)
#include "bridge_directshow.h"
#include "acm_codec.h"
#include "audio_codecs.h"
#include "bridge_audio.h"
#include "bridge_ole.h"
#include "thunk.h"
#include "trt.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <thread>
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

struct graph_obj;
void graph_queue_event(graph_obj* g, i32 code, intptr_t p1, intptr_t p2);
// ---- Slice 2: real AVI/WAV/MP3/Ogg source + renderer engine ----
// One combined source/splitter/decoder filter plus audio/video renderer
// filters, all embedded in the graph object (shared refcount, so a guest
// holding a filter or pin keeps the graph alive). Audio is decoded to
// s16 PCM at load (PCM/float/A-law/u-law via ACM, IMA + MS ADPCM via
// ACM, MP3 via the in-tree dr_mp3, Ogg Vorbis via stb_vorbis) and paced
// into the host voice sink (trt_audio_submit_voice, the same sink
// XAudio2/DirectSound/WASAPI feed) by a worker thread against a
// steady_clock position. Uncompressed video frames (RGB24/32, YUY2,
// UYVY, I420/IYUV, YV12, NV12) are retained as offsets into the file
// bytes; IBasicVideo geometry and GetCurrentImage come from the real
// frames. There is no video window presentation here (parked: no
// IVideoWindow surface on the console compositor yet), and no
// compressed-video decoder: an unsupported fourcc or audio tag fails
// the whole render named, never partial silent playback.
// EC_COMPLETE is queued only when the clock actually reaches the stop
// position. Files over the 128MB load cap, OpenDML (AVIX) files, and
// multi-audio/multi-video-stream AVIs fail named (parked, not faked).

u16* make_bstr(const std::vector<u16>& s);
i32 media_control_not_connected(const char* method);
extern "C" int TRT_STDCALL trt_PostMessageW(void* hwnd, u32 msg, u64 wp,
                                            i64 lp);

constexpr i32 k_ec_complete = 0x01;
constexpr i32 k_state_paused = 1;
constexpr i32 k_state_running = 2;
constexpr i32 k_vfw_e_already_connected = (i32)0x80040204u;
constexpr i32 k_vfw_e_filter_active = (i32)0x80040205u;
constexpr i32 k_vfw_e_no_acceptable_types = (i32)0x80040207u;
constexpr i32 k_vfw_e_invalid_direction = (i32)0x80040208u;
constexpr i32 k_vfw_e_invalid_media_type = (i32)0x80040200u;
constexpr i32 k_vfw_e_wrong_state = (i32)0x80040227u;
constexpr i32 k_vfw_e_start_time_after_end = (i32)0x80040228u;
constexpr u32 k_seek_caps = 0x1u | 0x2u | 0x4u | 0x8u | 0x10u | 0x20u;
constexpr size_t k_ds_file_cap = 128u << 20;

const u8 k_iid_base_filter[16] = GUID_BYTES(
    0x56a86895, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_pin[16] = GUID_BYTES(
    0x56a86891, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_enum_pins[16] = GUID_BYTES(
    0x56a86892, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_enum_filters[16] = GUID_BYTES(
    0x56a86893, 0x0ad4, 0x11ce, 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_iid_enum_media_types[16] = GUID_BYTES(
    0x89c31040, 0x846b, 0x11ce, 0x97, 0xd3, 0x00, 0xaa, 0x00, 0x55, 0x59, 0x5a);
const u8 k_iid_persist[16] = GUID_BYTES(
    0x0000010c, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
const u8 k_mediatype_audio[16] = GUID_BYTES(
    0x73647561, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
const u8 k_mediatype_video[16] = GUID_BYTES(
    0x73646976, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
const u8 k_format_waveformatex[16] = GUID_BYTES(
    0x05589f81, 0xc356, 0x11ce, 0xbf, 0x01, 0x00, 0xaa, 0x00, 0x55, 0x59, 0x5a);
const u8 k_format_videoinfo[16] = GUID_BYTES(
    0x05589f80, 0xc356, 0x11ce, 0xbf, 0x01, 0x00, 0xaa, 0x00, 0x55, 0x59, 0x5a);
const u8 k_subtype_rgb24[16] = GUID_BYTES(
    0xe436eb7d, 0x524f, 0x11ce, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
const u8 k_subtype_rgb32[16] = GUID_BYTES(
    0xe436eb7e, 0x524f, 0x11ce, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);

u16 rd16(const u8* p) { return (u16)(p[0] | (p[1] << 8)); }
u32 rd32(const u8* p) {
  return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
         ((u32)p[3] << 24);
}
void wr16(u8* p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
void wr32(u8* p, u32 v) {
  p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16);
  p[3] = (u8)(v >> 24);
}
void wr64(u8* p, u64 v) { wr32(p, (u32)v); wr32(p + 4, (u32)(v >> 32)); }
bool fourcc_eq(const u8* p, const char* s) { return memcmp(p, s, 4) == 0; }
std::string fourcc_str(u32 f) {
  std::string s;
  for (int i = 0; i < 4; ++i) {
    const char c = (char)((f >> (8 * i)) & 0xFF);
    s += (c >= 32 && c < 127) ? c : '?';
  }
  return s;
}
i64 now_100ns() {
  return (i64)std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
             .count() /
         100;
}

struct ds_frame {
  u32 offset = 0;
  u32 size = 0;
};
struct ds_media {
  bool loaded = false;
  bool rendered_audio = false;
  bool rendered_video = false;
  bool has_audio = false;
  bool has_video = false;
  i64 duration = 0;  // 100ns units, from real stream data
  // audio (decoded s16 interleaved)
  u32 rate = 0;
  u32 channels = 0;
  u16 audio_tag = 0;
  std::vector<i16> pcm;
  u64 audio_frames = 0;
  // video (uncompressed frames retained in file bytes)
  u32 width = 0;
  u32 height = 0;
  u32 video_fourcc = 0;
  u16 video_bits = 0;
  bool video_top_down = false;
  i64 avg_frame_time = 0;  // 100ns
  u32 video_bitrate = 0;
  std::vector<ds_frame> frames;
  std::vector<u8> file;
  std::vector<u16> source_name;
  // playback clock
  i32 state = k_state_stopped;
  i64 position = 0;
  i64 stop_position = 0;
  i64 run_base = 0;
  i64 run_start = 0;
  i64 segment_position = 0;  // seek/run target the worker starts from
  u64 generation = 0;
  bool completed = false;
};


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
  iface source_filter;
  iface audio_renderer;
  iface video_renderer;
  iface source_audio_pin;
  iface source_video_pin;
  iface audio_in_pin;
  iface video_in_pin;
  std::mutex mu;
  std::condition_variable cv;
  ds_media media;
  std::thread worker;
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
  graph_queue_event(g, k_ec_errorabort, (intptr_t)hr, 0);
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

bool ds_any_rendered(const ds_media& m) {
  return m.loaded && (m.rendered_audio || m.rendered_video);
}
bool ds_stream_rendered(const ds_media& m, bool audio) {
  return m.loaded && (audio ? m.rendered_audio : m.rendered_video);
}
i64 graph_position_locked(graph_obj* g) {
  ds_media& m = g->media;
  if (!m.loaded) return 0;
  i64 pos = m.position;
  if (m.state == k_state_running && !m.completed)
    pos = m.run_base + (now_100ns() - m.run_start);
  if (pos < 0) pos = 0;
  if (pos > m.stop_position) pos = m.stop_position;
  return pos;
}

void graph_queue_event(graph_obj* g, i32 code, intptr_t p1, intptr_t p2) {
  intptr_t hwnd = 0, instance = 0;
  i32 msg = 0, flags = 0;
  {
    std::lock_guard<std::mutex> lk(g->mu);
    g->events.push_back({code, p1, p2});
    hwnd = g->notify_hwnd;
    msg = g->notify_msg;
    instance = g->notify_instance;
    flags = g->notify_flags;
  }
  g->cv.notify_all();
  // AM_MEDIAEVENT_NONOTIFY (0x02) suppresses the window message.
  if (hwnd && !(flags & 0x02))
    trt_PostMessageW((void*)hwnd, (u32)msg, 0, (i64)instance);
}

void graph_worker(graph_obj* g) {
  u64 seen_generation = ~(u64)0;
  u64 next_frame = 0;
  u64 voice_id = 0;
  for (;;) {
    std::vector<i16> chunk;
    u32 rate = 0, channels = 0;
    float volume = 1.0f;
    i32 balance = 0;
    bool submit = false;
    bool complete = false;
    {
      std::lock_guard<std::mutex> lk(g->mu);
      ds_media& m = g->media;
      if (!m.loaded || m.state != k_state_running || m.completed) return;
      if (seen_generation != m.generation) {
        seen_generation = m.generation;
        voice_id = 0x4453000000000000ULL ^
                   ((u64)(uintptr_t)g << 8) ^ (m.generation * 0x9E3779B1ULL);
        next_frame = m.rate ? (u64)((m.segment_position * (i64)m.rate) /
                                    10000000LL)
                            : 0;
        if (next_frame > m.audio_frames) next_frame = m.audio_frames;
      }
      const i64 pos = graph_position_locked(g);
      if (pos >= m.stop_position) {
        m.position = m.stop_position;
        m.completed = true;
        complete = true;
      } else if (m.has_audio && m.rendered_audio && m.rate &&
                 next_frame < m.audio_frames) {
        // Pace ~150ms ahead of the clock in 50ms chunks; the host
        // mixer FIFO is finite, so never dump the whole stream.
        const i64 ahead_until = pos + 1500000LL;
        const u64 want_frame =
            (u64)((ahead_until * (i64)m.rate) / 10000000LL);
        if (next_frame < want_frame) {
          u64 frames = m.rate / 20;  // 50ms
          if (frames == 0) frames = 1;
          if (next_frame + frames > m.audio_frames)
            frames = m.audio_frames - next_frame;
          const i64 stop_frame =
              (m.stop_position * (i64)m.rate + 9999999LL) / 10000000LL;
          if (stop_frame >= 0 && next_frame + frames > (u64)stop_frame)
            frames = (u64)stop_frame > next_frame
                         ? (u64)stop_frame - next_frame
                         : 0;
          if (frames) {
            chunk.assign(
                m.pcm.begin() + (size_t)(next_frame * m.channels),
                m.pcm.begin() +
                    (size_t)((next_frame + frames) * m.channels));
            next_frame += frames;
            rate = m.rate;
            channels = m.channels;
            balance = g->balance;
            volume = g->volume <= -10000
                         ? 0.0f
                         : (float)std::pow(10.0, g->volume / 2000.0);
            submit = true;
          }
        }
      }
    }
    if (complete) {
      graph_queue_event(g, k_ec_complete, 0, 0);
      return;
    }
    if (submit && !chunk.empty()) {
      if (balance != 0 && channels == 2) {
        const float l = balance > 0 ? 1.0f - balance / 10000.0f : 1.0f;
        const float r = balance < 0 ? 1.0f + balance / 10000.0f : 1.0f;
        for (size_t i = 0; i + 1 < chunk.size(); i += 2) {
          chunk[i] = (i16)(chunk[i] * l);
          chunk[i + 1] = (i16)(chunk[i + 1] * r);
        }
      }
      if (!trt_audio_submit_voice(voice_id, chunk.data(),
                                  (u32)(chunk.size() * sizeof(i16)), rate,
                                  channels, 2, 0, volume)) {
        void (*hook)(const void*, u32, u32, u32, u32, void*) = nullptr;
        void* user = nullptr;
        trt_audio_get_hooks(&hook, &user);
        if (hook)
          hook(chunk.data(), (u32)(chunk.size() * sizeof(i16)), rate,
               channels, 2, user);
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

void graph_join_worker(graph_obj* g) {
  if (g->worker.joinable()) g->worker.join();
}
// Caller must not hold g->mu (the worker takes it).
void graph_set_state(graph_obj* g, i32 state) {
  bool spawn = false;
  {
    std::lock_guard<std::mutex> lk(g->mu);
    ds_media& m = g->media;
    if (state == k_state_running) {
      if (m.position >= m.stop_position) m.position = 0;
      m.completed = false;
      m.run_base = m.position;
      m.segment_position = m.position;
      m.run_start = now_100ns();
      m.generation++;
      m.state = k_state_running;
      spawn = true;
    } else if (state == k_state_paused) {
      m.position = graph_position_locked(g);
      m.state = k_state_paused;
      m.generation++;
    } else {
      m.state = k_state_stopped;
      m.position = 0;
      m.stop_position = m.duration;
      m.completed = false;
      m.generation++;
    }
  }
  g->cv.notify_all();
  if (spawn) {
    graph_join_worker(g);  // previous segment worker, if any
    g->worker = std::thread(&graph_worker, g);
  } else {
    graph_join_worker(g);
  }
}

// ---- audio payload decode (shared by WAV and AVI) ----
bool ds_decode_audio(const u8* fmt, size_t fmt_len, const u8* payload,
                     size_t payload_len, ds_media* m, std::string* err) {
  if (!fmt || fmt_len < 16) { *err = "missing WAVEFORMATEX"; return false; }
  u16 tag = rd16(fmt);
  const u16 channels = rd16(fmt + 2);
  const u32 rate = rd32(fmt + 4);
  if (!channels || channels > 8 || !rate || rate > 384000) {
    *err = "implausible audio channels/rate";
    return false;
  }
  m->audio_tag = tag;
  if (tag == 0x0055) {  // MPEG Layer III in WAV/AVI: in-tree dr_mp3
    trt_decoded_pcm out{};
    if (trt_decode_audio_buffer(payload, payload_len, &out) != 0 ||
        !out.samples || !out.frames) {
      *err = "MP3 audio decode failed";
      return false;
    }
    m->pcm.assign(out.samples, out.samples + (size_t)out.frames * out.channels);
    m->audio_frames = out.frames;
    m->rate = out.rate ? out.rate : rate;
    m->channels = out.channels;
    free(out.samples);
    return true;
  }
  std::vector<u8> fmt_copy(fmt, fmt + fmt_len);
  if (fmt_copy.size() < 64) fmt_copy.resize(64, 0);  // acm parse reads cbSize
  if (tag == 0xFFFE && fmt_len >= 40) {  // WAVEFORMATEXTENSIBLE
    tag = rd16(fmt + 24);
    wr16(fmt_copy.data(), tag);
    m->audio_tag = tag;
  }
  if (!trt_acm_supported(tag)) {
    char buf[96];
    snprintf(buf, sizeof(buf),
             "unsupported audio format tag 0x%04X (no decoder here)", tag);
    *err = buf;
    return false;
  }
  trt_acm_fmt src{};
  if (!trt_acm_parse(fmt_copy.data(), &src)) {
    *err = "unusable WAVEFORMATEX";
    return false;
  }
  trt_acm_fmt dst{};
  dst.tag = TRT_ACM_TAG_PCM;
  dst.channels = channels;
  dst.rate = rate;
  dst.block_align = (u16)(channels * 2);
  dst.avg_bytes = rate * channels * 2;
  dst.bits = 16;
  const u32 out_cap = trt_acm_out_size(src, dst, (u32)payload_len);
  if (!out_cap) { *err = "audio conversion size is zero"; return false; }
  std::vector<u8> pcm_bytes(out_cap);
  u32 used_in = 0, used_out = 0;
  if (trt_acm_convert(src, dst, payload, (u32)payload_len, pcm_bytes.data(),
                      out_cap, &used_in, &used_out) != 0 ||
      !used_out) {
    *err = "audio decode failed";
    return false;
  }
  m->audio_frames = used_out / (channels * 2);
  m->pcm.resize((size_t)m->audio_frames * channels);
  memcpy(m->pcm.data(), pcm_bytes.data(), (size_t)used_out);
  m->rate = rate;
  m->channels = channels;
  return true;
}

bool ds_finish_media(ds_media* m, std::string* err) {
  i64 duration = 0;
  if (m->has_audio) {
    if (!m->audio_frames || !m->rate) { *err = "empty audio stream"; return false; }
    duration = (i64)((m->audio_frames * 10000000ULL) / m->rate);
  }
  if (m->has_video) {
    if (m->frames.empty() || !m->avg_frame_time) {
      *err = "empty video stream";
      return false;
    }
    const i64 vdur = m->avg_frame_time * (i64)m->frames.size();
    if (vdur > duration) duration = vdur;
    u64 vbytes = 0;
    for (const ds_frame& f : m->frames) vbytes += f.size;
    if (duration > 0)
      m->video_bitrate = (u32)((vbytes * 8 * 10000000ULL) / (u64)duration);
  }
  if (!duration) { *err = "zero-duration media"; return false; }
  m->duration = duration;
  m->stop_position = duration;
  m->loaded = true;
  return true;
}

bool ds_parse_wav(const std::vector<u8>& data, ds_media* m,
                  std::string* err) {
  const u8* fmt = nullptr;
  size_t fmt_len = 0;
  const u8* payload = nullptr;
  size_t payload_len = 0;
  size_t pos = 12;
  while (pos + 8 <= data.size()) {
    const u32 clen = rd32(&data[pos + 4]);
    if (pos + 8 + clen > data.size()) break;
    if (fourcc_eq(&data[pos], "fmt ")) {
      fmt = &data[pos + 8];
      fmt_len = clen;
    } else if (fourcc_eq(&data[pos], "data")) {
      payload = &data[pos + 8];
      payload_len = clen;
    }
    pos += 8 + clen + (clen & 1);
  }
  if (!fmt || !payload || !payload_len) {
    *err = "WAV missing fmt/data chunk";
    return false;
  }
  m->has_audio = true;
  if (!ds_decode_audio(fmt, fmt_len, payload, payload_len, m, err))
    return false;
  return ds_finish_media(m, err);
}

bool ds_video_fourcc_supported(u32 fcc, u16 bits) {
  switch (fcc) {
    case 0:  // BI_RGB
      return bits == 24 || bits == 32;
    case 0x20424944:  // "DIB "
      return bits == 24 || bits == 32;
    case 0x32595559:  // YUY2
    case 0x59565955:  // UYVY
    case 0x30323449:  // I420
    case 0x56555949:  // IYUV
    case 0x32315659:  // YV12
    case 0x3231564E:  // NV12
      return true;
    default:
      return false;
  }
}
u32 ds_video_frame_bytes(const ds_media& m) {
  const u64 px = (u64)m.width * m.height;
  switch (m.video_fourcc) {
    case 0:
    case 0x20424944: {
      const u32 stride = ((m.width * (m.video_bits / 8)) + 3u) & ~3u;
      return stride * m.height;
    }
    case 0x32595559:
    case 0x59565955:
      return (u32)(px * 2);
    default:  // 4:2:0 planar / NV12
      return (u32)(px + px / 2);
  }
}

struct ds_stream_head {
  u32 type = 0;
  u32 handler = 0;
  u32 scale = 0;
  u32 rate = 0;
  u32 length = 0;
  const u8* fmt = nullptr;
  size_t fmt_len = 0;
};

bool ds_parse_avi(std::vector<u8> data, ds_media* m, std::string* err) {
  // OpenDML: a second RIFF/AVIX segment would silently truncate here.
  for (size_t i = 12; i + 12 <= data.size(); ++i) {
    if (fourcc_eq(&data[i], "RIFF") && fourcc_eq(&data[i + 8], "AVIX")) {
      *err = "OpenDML AVIX AVI (parked: single-segment AVI only)";
      return false;
    }
  }
  u32 avih_usec = 0, avih_width = 0, avih_height = 0;
  std::vector<ds_stream_head> streams;
  size_t movi_begin = 0, movi_end = 0;
  size_t pos = 12;
  while (pos + 8 <= data.size()) {
    const u32 clen = rd32(&data[pos + 4]);
    const size_t body = pos + 8;
    if (body + clen > data.size()) break;
    if (fourcc_eq(&data[pos], "LIST") && clen >= 4 &&
        fourcc_eq(&data[body], "hdrl")) {
      size_t p = body + 4;
      const size_t end = body + clen;
      while (p + 8 <= end) {
        const u32 slen = rd32(&data[p + 4]);
        const size_t sbody = p + 8;
        if (sbody + slen > end) break;
        if (fourcc_eq(&data[p], "avih") && slen >= 40) {
          avih_usec = rd32(&data[sbody]);
          avih_width = rd32(&data[sbody + 32]);
          avih_height = rd32(&data[sbody + 36]);
        } else if (fourcc_eq(&data[p], "LIST") && slen >= 4 &&
                   fourcc_eq(&data[sbody], "strl")) {
          ds_stream_head sh;
          size_t q = sbody + 4;
          const size_t send = sbody + slen;
          while (q + 8 <= send) {
            const u32 qlen = rd32(&data[q + 4]);
            const size_t qbody = q + 8;
            if (qbody + qlen > send) break;
            if (fourcc_eq(&data[q], "strh") && qlen >= 40) {
              sh.type = rd32(&data[qbody]);
              sh.handler = rd32(&data[qbody + 4]);
              sh.scale = rd32(&data[qbody + 20]);
              sh.rate = rd32(&data[qbody + 24]);
              sh.length = rd32(&data[qbody + 32]);
            } else if (fourcc_eq(&data[q], "strf")) {
              sh.fmt = &data[qbody];
              sh.fmt_len = qlen;
            }
            q += 8 + qlen + (qlen & 1);
          }
          streams.push_back(sh);
        }
        p += 8 + slen + (slen & 1);
      }
    } else if (fourcc_eq(&data[pos], "LIST") && clen >= 4 &&
               fourcc_eq(&data[body], "movi")) {
      movi_begin = body + 4;
      movi_end = body + clen;
    }
    pos += 8 + clen + (clen & 1);
  }
  if (!movi_begin) { *err = "AVI missing movi list"; return false; }
  int video_idx = -1, audio_idx = -1;
  for (size_t i = 0; i < streams.size(); ++i) {
    if (streams[i].type == 0x73646976u) {  // vids
      if (video_idx >= 0) {
        *err = "multi-video-stream AVI (parked)";
        return false;
      }
      video_idx = (int)i;
    } else if (streams[i].type == 0x73647561u) {  // auds
      if (audio_idx >= 0) {
        *err = "multi-audio-stream AVI (parked)";
        return false;
      }
      audio_idx = (int)i;
    }
  }
  if (video_idx < 0 && audio_idx < 0) {
    *err = "AVI has no audio or video stream";
    return false;
  }
  if (video_idx >= 0) {
    const ds_stream_head& sh = streams[(size_t)video_idx];
    if (!sh.fmt || sh.fmt_len < 40) {
      *err = "AVI video stream missing BITMAPINFOHEADER";
      return false;
    }
    const i32 w = (i32)rd32(sh.fmt + 4);
    const i32 h = (i32)rd32(sh.fmt + 8);
    m->video_bits = rd16(sh.fmt + 14);
    m->video_fourcc = rd32(sh.fmt + 16);
    if (w <= 0 || w > 8192 || h == 0 || h > 8192 || h < -8192) {
      *err = "implausible AVI video geometry";
      return false;
    }
    m->width = (u32)w;
    m->height = (u32)(h < 0 ? -h : h);
    m->video_top_down = h < 0;
    if (!ds_video_fourcc_supported(m->video_fourcc, m->video_bits)) {
      *err = "unsupported video fourcc '" + fourcc_str(m->video_fourcc) +
             "' (no compressed-video decoder here)";
      return false;
    }
    if (sh.scale && sh.rate)
      m->avg_frame_time = (i64)(((u64)sh.scale * 10000000ULL) / sh.rate);
    else if (avih_usec)
      m->avg_frame_time = (i64)avih_usec * 10;
    if (!m->avg_frame_time) {
      *err = "AVI video stream has no frame rate";
      return false;
    }
    (void)avih_width;
    (void)avih_height;
    m->has_video = true;
  }
  std::vector<u8> audio_payload;
  // Walk movi chunks (recursing into 'rec ' lists one level).
  struct range { size_t begin, end; };
  std::vector<range> stack{{movi_begin, movi_end}};
  while (!stack.empty()) {
    const range r = stack.back();
    stack.pop_back();
    size_t p = r.begin;
    while (p + 8 <= r.end && p + 8 <= data.size()) {
      const u32 clen = rd32(&data[p + 4]);
      const size_t body = p + 8;
      if (body + clen > data.size()) break;
      if (fourcc_eq(&data[p], "LIST") && clen >= 4 &&
          fourcc_eq(&data[body], "rec ")) {
        stack.push_back({body + 4, body + clen});
      } else if (data[p] >= '0' && data[p] <= '9' && data[p + 1] >= '0' &&
                 data[p + 1] <= '9') {
        const int idx = (data[p] - '0') * 10 + (data[p + 1] - '0');
        const bool is_video = data[p + 2] == 'd' &&
                              (data[p + 3] == 'c' || data[p + 3] == 'b');
        const bool is_audio = data[p + 2] == 'w' && data[p + 3] == 'b';
        if (is_video && idx == video_idx) {
          if (m->frames.size() >= 4000000) {
            *err = "AVI frame count over cap";
            return false;
          }
          m->frames.push_back({(u32)body, clen});
        } else if (is_audio && idx == audio_idx) {
          audio_payload.insert(audio_payload.end(), data.begin() + body,
                               data.begin() + body + clen);
        }
      }
      p += 8 + clen + (clen & 1);
    }
  }
  const size_t audio_fmt_off =
      audio_idx >= 0 && streams[(size_t)audio_idx].fmt
          ? (size_t)(streams[(size_t)audio_idx].fmt - data.data())
          : 0;
  if (m->has_video) {
    const u32 want = ds_video_frame_bytes(*m);
    for (const ds_frame& f : m->frames) {
      if (f.size < want) {
        *err = "truncated uncompressed AVI video frame";
        return false;
      }
    }
    m->file = std::move(data);  // fmt offset computed below from sh
  }
  if (audio_idx >= 0) {
    const ds_stream_head& sh = streams[(size_t)audio_idx];
    if (audio_payload.empty()) {
      *err = "AVI audio stream has no samples";
      return false;
    }
    // fmt pointer may reference the moved-from vector; re-derive from
    // the retained copy when video kept it, else from the original.
    const std::vector<u8>& holder = m->has_video ? m->file : data;
    const size_t fmt_off = audio_fmt_off;
    m->has_audio = true;
    if (!ds_decode_audio(holder.data() + fmt_off, sh.fmt_len,
                         audio_payload.data(), audio_payload.size(), m,
                         err))
      return false;
  }
  return ds_finish_media(m, err);
}

// Load + parse a guest file. On failure returns the HRESULT and a
// named detail; nothing is installed in the graph.
i32 ds_load_file(const u16* file, ds_media* out, std::string* detail) {
  char host[4096];
  if (trt_vfs_resolve_utf16_rw(file, 0, host, sizeof(host)) != 0) {
    *detail = "path does not resolve in the VFS";
    return k_vfw_e_not_found;
  }
  FILE* fp = fopen(host, "rb");
  if (!fp) {
    *detail = "file not found";
    return k_vfw_e_not_found;
  }
  fseek(fp, 0, SEEK_END);
  const long size = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  if (size <= 0) {
    fclose(fp);
    *detail = "empty file";
    return k_vfw_e_cannot_render;
  }
  if ((size_t)size > k_ds_file_cap) {
    fclose(fp);
    *detail = "file over the 128MB DirectShow load cap (parked: "
              "streaming source)";
    return k_vfw_e_cannot_render;
  }
  std::vector<u8> data((size_t)size);
  const size_t got = fread(data.data(), 1, data.size(), fp);
  fclose(fp);
  if (got != data.size()) {
    *detail = "short read";
    return k_vfw_e_cannot_render;
  }
  ds_media m;
  // Source filter name = basename.
  const u16* base = file;
  for (const u16* p = file; *p; ++p)
    if (*p == '/' || *p == '\\') base = p + 1;
  for (const u16* p = base; *p && m.source_name.size() < 120; ++p)
    m.source_name.push_back(*p);
  std::string err;
  bool ok = false;
  if (data.size() >= 12 && fourcc_eq(data.data(), "RIFF") &&
      fourcc_eq(data.data() + 8, "WAVE")) {
    ok = ds_parse_wav(data, &m, &err);
  } else if (data.size() >= 12 && fourcc_eq(data.data(), "RIFF") &&
             fourcc_eq(data.data() + 8, "AVI ")) {
    ok = ds_parse_avi(std::move(data), &m, &err);
  } else if (data.size() >= 4 &&
             (fourcc_eq(data.data(), "OggS") ||
              (data.size() >= 3 && memcmp(data.data(), "ID3", 3) == 0) ||
              (data[0] == 0xFF && (data[1] & 0xE0) == 0xE0))) {
    trt_decoded_pcm decoded{};
    if (trt_decode_audio_buffer(data.data(), data.size(), &decoded) == 0 &&
        decoded.samples && decoded.frames) {
      m.has_audio = true;
      m.audio_tag = fourcc_eq(data.data(), "OggS") ? 0xFFFF : 0x0055;
      m.pcm.assign(decoded.samples,
                   decoded.samples +
                       (size_t)decoded.frames * decoded.channels);
      m.audio_frames = decoded.frames;
      m.rate = decoded.rate;
      m.channels = decoded.channels;
      ok = ds_finish_media(&m, &err);
    } else {
      err = "MP3/Ogg decode failed";
    }
    free(decoded.samples);
  } else {
    err = "unsupported container (no DirectShow decoder for it here)";
  }
  if (!ok) {
    *detail = err;
    return k_vfw_e_cannot_render;
  }
  *out = std::move(m);
  return k_s_ok;
}

// Install loaded media (replacing any stopped media) and optionally
// render it. Returns S_OK or a named failure with EC_ERRORABORT queued.
i32 graph_load(graph_obj* g, const char* method, const u16* file,
               bool render) {
  {
    std::lock_guard<std::mutex> lk(g->mu);
    if (g->media.loaded && g->media.state == k_state_running)
      return named_fail(method, k_vfw_e_filter_active,
                        "VFW_E_FILTER_ACTIVE (stop the graph before "
                        "loading another file; multi-file graphs parked)");
  }
  ds_media m;
  std::string detail;
  const i32 hr = ds_load_file(file, &m, &detail);
  if (hr != k_s_ok) {
    const std::string ext = path_extension(file);
    log_once("ds:load:" + ext + ":" + detail,
             std::string("quartz: ") + method + " " +
                 (ext.empty() ? std::string("(no extension)") : ext) +
                 " failed: " + detail + " -- cutscene skipped");
    graph_queue_event(g, k_ec_errorabort, (intptr_t)hr, 0);
    return hr;
  }
  graph_set_state(g, k_state_stopped);  // joins any worker
  {
    std::lock_guard<std::mutex> lk(g->mu);
    m.rendered_audio = render && m.has_audio;
    m.rendered_video = render && m.has_video;
    g->events.clear();  // no stale EC_COMPLETE for the new file
    g->media = std::move(m);
  }
  char line[256];
  std::lock_guard<std::mutex> lk(g->mu);
  snprintf(line, sizeof(line),
           "quartz: %s loaded %s%s duration=%lldms%s",
           method, g->media.has_video ? "video " : "",
           g->media.has_audio ? "audio" : "",
           (long long)(g->media.duration / 10000),
           render ? " rendered" : " (source only)");
  trt_core_log(line);
  return k_s_ok;
}

// Convert the frame at the current position to a 24bpp bottom-up DIB
// (BITMAPINFOHEADER + bits), the IBasicVideo::GetCurrentImage shape.
bool ds_current_image(graph_obj* g, std::vector<u8>* dib) {
  ds_media m;  // header fields only; frame bytes copied separately
  std::vector<u8> frame_bytes;
  {
    std::lock_guard<std::mutex> lk(g->mu);
    if (!g->media.loaded || !g->media.has_video) return false;
    const i64 pos = graph_position_locked(g);
    size_t index = g->media.avg_frame_time
                       ? (size_t)(pos / g->media.avg_frame_time)
                       : 0;
    if (index >= g->media.frames.size()) index = g->media.frames.size() - 1;
    const ds_frame& fr = g->media.frames[index];
    frame_bytes.assign(g->media.file.begin() + fr.offset,
                       g->media.file.begin() + fr.offset + fr.size);
    m.width = g->media.width;
    m.height = g->media.height;
    m.video_fourcc = g->media.video_fourcc;
    m.video_bits = g->media.video_bits;
    m.video_top_down = g->media.video_top_down;
  }
  const u8* src = frame_bytes.data();
  const u32 w = m.width, h = m.height;
  const u32 stride = ((w * 3) + 3u) & ~3u;
  dib->assign(40 + (size_t)stride * h, 0);
  u8* hdr = dib->data();
  wr32(hdr, 40);
  wr32(hdr + 4, w);
  wr32(hdr + 8, h);  // positive: bottom-up
  wr16(hdr + 12, 1);
  wr16(hdr + 14, 24);
  wr32(hdr + 20, stride * h);
  auto put_px = [&](u32 x, u32 y_top, u8 b, u8 gg, u8 r) {
    u8* d = dib->data() + 40 + (size_t)(h - 1 - y_top) * stride + x * 3;
    d[0] = b; d[1] = gg; d[2] = r;
  };
  auto yuv_px = [&](u32 x, u32 y_top, int yv, int u, int v) {
    const int c = yv - 16, d = u - 128, e = v - 128;
    auto clamp = [](int v) { return (u8)(v < 0 ? 0 : v > 255 ? 255 : v); };
    put_px(x, y_top, clamp((298 * c + 516 * d + 128) >> 8),
           clamp((298 * c - 100 * d - 208 * e + 128) >> 8),
           clamp((298 * c + 409 * e + 128) >> 8));
  };
  switch (m.video_fourcc) {
    case 0:
    case 0x20424944: {  // BI_RGB / DIB
      const u32 bpp = m.video_bits / 8;
      const u32 sstride = ((w * bpp) + 3u) & ~3u;
      for (u32 y = 0; y < h; ++y) {
        const u32 sy = m.video_top_down ? y : (h - 1 - y);
        const u8* row = src + (size_t)sy * sstride;
        for (u32 x = 0; x < w; ++x)
          put_px(x, y, row[x * bpp], row[x * bpp + 1], row[x * bpp + 2]);
      }
      return true;
    }
    case 0x32595559:  // YUY2: Y0 U Y1 V, top-down
    case 0x59565955: {  // UYVY: U Y0 V Y1, top-down
      const bool uyvy = m.video_fourcc == 0x59565955;
      for (u32 y = 0; y < h; ++y) {
        const u8* row = src + (size_t)y * w * 2;
        for (u32 x = 0; x + 1 < w; x += 2) {
          const u8* p = row + x * 2;
          const int u = uyvy ? p[0] : p[1];
          const int v = uyvy ? p[2] : p[3];
          yuv_px(x, y, uyvy ? p[1] : p[0], u, v);
          yuv_px(x + 1, y, uyvy ? p[3] : p[2], u, v);
        }
        if (w & 1) {
          const u8* p = row + (w - 1) * 2;
          yuv_px(w - 1, y, uyvy ? p[1] : p[0], uyvy ? p[0] : p[1],
                 uyvy ? p[2] : p[3]);
        }
      }
      return true;
    }
    default: {  // I420/IYUV, YV12, NV12: Y plane then chroma, top-down
      const u8* yplane = src;
      const u8* c1 = src + (size_t)w * h;
      const u8* c2 = c1 + (size_t)(w / 2) * (h / 2);
      const bool nv12 = m.video_fourcc == 0x3231564E;
      const bool yv12 = m.video_fourcc == 0x32315659;
      for (u32 y = 0; y < h; ++y) {
        for (u32 x = 0; x < w; ++x) {
          int u, v;
          if (nv12) {
            const u8* c = c1 + (size_t)(y / 2) * w + (x & ~1u);
            u = c[0]; v = c[1];
          } else {
            const size_t ci = (size_t)(y / 2) * (w / 2) + x / 2;
            u = yv12 ? c2[ci] : c1[ci];
            v = yv12 ? c1[ci] : c2[ci];
          }
          yuv_px(x, y, yplane[(size_t)y * w + x], u, v);
        }
      }
      return true;
    }
  }
}

// ---- AM_MEDIA_TYPE ----
struct ds_media_type {
  u8 major[16];
  u8 subtype[16];
  i32 fixed_size;
  i32 temporal;
  u32 sample_size;
  u8 format_type[16];
  void* unk;
  u32 format_len;
  u8* format;
};
bool ds_fill_media_type(graph_obj* g, bool audio, ds_media_type* mt) {
  memset(mt, 0, sizeof(*mt));
  std::lock_guard<std::mutex> lk(g->mu);
  const ds_media& m = g->media;
  if (!m.loaded) return false;
  if (audio) {
    if (!m.has_audio) return false;
    memcpy(mt->major, k_mediatype_audio, 16);
    const u8 pcm_sub[16] = GUID_BYTES(1, 0, 0x0010, 0x80, 0x00, 0x00, 0xaa,
                                      0x00, 0x38, 0x9b, 0x71);
    memcpy(mt->subtype, pcm_sub, 16);
    memcpy(mt->format_type, k_format_waveformatex, 16);
    mt->fixed_size = 1;
    mt->sample_size = m.channels * 2;
    mt->format_len = 18;
    mt->format = (u8*)ole_CoTaskMemAlloc(18);
    if (!mt->format) return false;
    memset(mt->format, 0, 18);
    wr16(mt->format, 1);
    wr16(mt->format + 2, (u16)m.channels);
    wr32(mt->format + 4, m.rate);
    wr32(mt->format + 8, m.rate * m.channels * 2);
    wr16(mt->format + 12, (u16)(m.channels * 2));
    wr16(mt->format + 14, 16);
    return true;
  }
  if (!m.has_video) return false;
  memcpy(mt->major, k_mediatype_video, 16);
  if (m.video_fourcc == 0 || m.video_fourcc == 0x20424944) {
    memcpy(mt->subtype,
           m.video_bits == 32 ? k_subtype_rgb32 : k_subtype_rgb24, 16);
  } else {
    const u8 sub[16] = GUID_BYTES(m.video_fourcc, 0, 0x0010, 0x80, 0x00,
                                  0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
    memcpy(mt->subtype, sub, 16);
  }
  memcpy(mt->format_type, k_format_videoinfo, 16);
  mt->fixed_size = 1;
  mt->sample_size = ds_video_frame_bytes(m);
  mt->format_len = 88;
  mt->format = (u8*)ole_CoTaskMemAlloc(88);
  if (!mt->format) return false;
  memset(mt->format, 0, 88);
  wr32(mt->format + 8, m.width);    // rcSource.right
  wr32(mt->format + 12, m.height);  // rcSource.bottom
  wr32(mt->format + 24, m.width);   // rcTarget.right
  wr32(mt->format + 28, m.height);  // rcTarget.bottom
  wr32(mt->format + 32, m.video_bitrate);
  wr64(mt->format + 40, (u64)m.avg_frame_time);
  u8* bmi = mt->format + 48;
  wr32(bmi, 40);
  wr32(bmi + 4, m.width);
  wr32(bmi + 8, m.video_top_down ? (u32)(-(i32)m.height) : m.height);
  wr16(bmi + 12, 1);
  const u16 bits = (m.video_fourcc == 0 || m.video_fourcc == 0x20424944)
                       ? m.video_bits
                       : (m.video_fourcc == 0x32595559 ||
                                  m.video_fourcc == 0x59565955
                              ? 16
                              : 12);
  wr16(bmi + 14, bits);
  wr32(bmi + 16, m.video_fourcc == 0x20424944 ? 0 : m.video_fourcc);
  wr32(bmi + 20, ds_video_frame_bytes(m));
  return true;
}

// ---- filters and pins (embedded in the graph; shared refcount) ----
// kind: filter 0=source 1=audio renderer 2=video renderer;
// pin 0=source audio out 1=source video out 2=audio in 3=video in.
int ds_filter_kind(graph_obj* g, void* self) {
  if (self == &g->source_filter) return 0;
  if (self == &g->audio_renderer) return 1;
  if (self == &g->video_renderer) return 2;
  return -1;
}
int ds_pin_kind(graph_obj* g, void* self) {
  if (self == &g->source_audio_pin) return 0;
  if (self == &g->source_video_pin) return 1;
  if (self == &g->audio_in_pin) return 2;
  if (self == &g->video_in_pin) return 3;
  return -1;
}
iface* ds_counterpart_pin(graph_obj* g, int kind) {
  switch (kind) {
    case 0: return &g->audio_in_pin;
    case 1: return &g->video_in_pin;
    case 2: return &g->source_audio_pin;
    default: return &g->source_video_pin;
  }
}
iface* ds_pin_filter(graph_obj* g, int kind) {
  switch (kind) {
    case 0:
    case 1: return &g->source_filter;
    case 2: return &g->audio_renderer;
    default: return &g->video_renderer;
  }
}
std::vector<u16> ds_wide(const char* s) {
  std::vector<u16> out;
  for (; *s; ++s) out.push_back((u16)*s);
  return out;
}
std::vector<u16> ds_filter_name(graph_obj* g, int kind) {
  if (kind == 1) return ds_wide("Default DirectSound Device");
  if (kind == 2) return ds_wide("Video Renderer");
  std::lock_guard<std::mutex> lk(g->mu);
  return g->media.source_name;
}
const char* ds_pin_name(int kind) {
  switch (kind) {
    case 0: return "Audio";
    case 1: return "Video";
    default: return "Input";
  }
}
void ds_copy_wide(u16* dst, size_t cap, const std::vector<u16>& src) {
  size_t n = src.size() < cap - 1 ? src.size() : cap - 1;
  for (size_t i = 0; i < n; ++i) dst[i] = src[i];
  dst[n] = 0;
}

// Generic enumerator for filters / pins / media types. Holds a graph
// reference so embedded iface pointers stay valid.
struct ds_enum_obj {
  obj_base base;
  iface self;
  graph_obj* graph = nullptr;
  std::vector<iface*> items;
  size_t index = 0;
  bool media_types = false;
  bool audio = false;
};
void ds_enum_destroy(void* p) {
  ds_enum_obj* e = (ds_enum_obj*)p;
  if (e->graph) base_release(&e->graph->base);
  delete e;
}
extern const void* k_ds_enum_vtbl[];
ds_enum_obj* make_ds_enum(graph_obj* g, std::vector<iface*> items) {
  auto* e = new ds_enum_obj();
  e->base.destroy = &ds_enum_destroy;
  e->self = {k_ds_enum_vtbl, &e->base};
  e->graph = g;
  base_addref(&g->base);
  e->items = std::move(items);
  return e;
}
i32 TRT_GUEST_ABI ds_enum_qi(void* self, const void* riid, void** out) {
  if (!out) return k_e_pointer;
  *out = nullptr;
  ds_enum_obj* e = (ds_enum_obj*)((iface*)self)->base;
  const bool ok = guid_eq(riid, k_iid_unknown) ||
                  (e->media_types && guid_eq(riid, k_iid_enum_media_types)) ||
                  (!e->media_types &&
                   (guid_eq(riid, k_iid_enum_filters) ||
                    guid_eq(riid, k_iid_enum_pins)));
  if (!ok) return k_e_nointerface;
  base_addref(&e->base);
  *out = &e->self;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_enum_next(void* self, u32 count, void** items,
                               u32* fetched) {
  ds_enum_obj* e = (ds_enum_obj*)((iface*)self)->base;
  if (fetched) *fetched = 0;
  if (!items) return k_e_pointer;
  if (e->media_types) {
    if (e->index >= 1 || count == 0) return k_s_false;
    auto* mt = (ds_media_type*)ole_CoTaskMemAlloc(sizeof(ds_media_type));
    if (!mt) return k_e_pointer;
    if (!ds_fill_media_type(e->graph, e->audio, mt)) {
      // format block may be allocated; guest frees via CoTaskMemFree,
      // and our allocator is plain heap-compatible (see ole bridge).
      return k_s_false;
    }
    items[0] = mt;
    e->index = 1;
    if (fetched) *fetched = 1;
    return count == 1 ? k_s_ok : k_s_false;
  }
  u32 n = 0;
  while (n < count && e->index < e->items.size()) {
    iface* item = e->items[e->index++];
    base_addref(&e->graph->base);
    items[n++] = item;
  }
  if (fetched) *fetched = n;
  return n == count ? k_s_ok : k_s_false;
}
i32 TRT_GUEST_ABI ds_enum_skip(void* self, u32 count) {
  ds_enum_obj* e = (ds_enum_obj*)((iface*)self)->base;
  const size_t total = e->media_types ? 1 : e->items.size();
  if (e->index + count > total) {
    e->index = total;
    return k_s_false;
  }
  e->index += count;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_enum_reset(void* self) {
  ((ds_enum_obj*)((iface*)self)->base)->index = 0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_enum_clone(void* self, void** out) {
  if (!out) return k_e_pointer;
  ds_enum_obj* e = (ds_enum_obj*)((iface*)self)->base;
  ds_enum_obj* copy = make_ds_enum(e->graph, e->items);
  copy->index = e->index;
  copy->media_types = e->media_types;
  copy->audio = e->audio;
  *out = &copy->self;
  return k_s_ok;
}
const void* k_ds_enum_vtbl[] = {
    (const void*)&ds_enum_qi, (const void*)&iface_addref,
    (const void*)&iface_release, (const void*)&ds_enum_next,
    (const void*)&ds_enum_skip, (const void*)&ds_enum_reset,
    (const void*)&ds_enum_clone,
};

std::vector<iface*> ds_graph_filters(graph_obj* g) {
  std::vector<iface*> out;
  std::lock_guard<std::mutex> lk(g->mu);
  if (!g->media.loaded) return out;
  out.push_back(&g->source_filter);
  if (g->media.rendered_audio && g->media.has_audio)
    out.push_back(&g->audio_renderer);
  if (g->media.rendered_video && g->media.has_video)
    out.push_back(&g->video_renderer);
  return out;
}
std::vector<iface*> ds_filter_pins(graph_obj* g, int kind) {
  std::vector<iface*> out;
  std::lock_guard<std::mutex> lk(g->mu);
  if (!g->media.loaded) return out;
  if (kind == 0) {
    if (g->media.has_audio) out.push_back(&g->source_audio_pin);
    if (g->media.has_video) out.push_back(&g->source_video_pin);
  } else if (kind == 1 && g->media.has_audio) {
    out.push_back(&g->audio_in_pin);
  } else if (kind == 2 && g->media.has_video) {
    out.push_back(&g->video_in_pin);
  }
  return out;
}

// Connect two of our pins (either order). S_OK only for a matching
// source->renderer pair of this graph; named failure otherwise.
i32 ds_connect_pins(graph_obj* g, void* a, void* b) {
  const int ka = ds_pin_kind(g, a);
  const int kb = ds_pin_kind(g, b);
  if (ka < 0 || kb < 0)
    return named_fail("Connect", k_vfw_e_cannot_connect,
                      "VFW_E_CANNOT_CONNECT (guest filters/pins cannot "
                      "be hosted here)");
  const int out_kind = ka < 2 ? ka : kb;
  const int in_kind = ka < 2 ? kb : ka;
  if (ka >= 2 && kb >= 2)
    return named_fail("Connect", k_vfw_e_invalid_direction,
                      "VFW_E_INVALID_DIRECTION (two input pins)");
  if (ka < 2 && kb < 2)
    return named_fail("Connect", k_vfw_e_invalid_direction,
                      "VFW_E_INVALID_DIRECTION (two output pins)");
  if ((out_kind % 2) != (in_kind % 2))
    return named_fail("Connect", k_vfw_e_no_acceptable_types,
                      "VFW_E_NO_ACCEPTABLE_TYPES (audio/video mismatch)");
  std::lock_guard<std::mutex> lk(g->mu);
  if (!g->media.loaded)
    return named_fail("Connect", k_vfw_e_not_connected,
                      "VFW_E_NOT_CONNECTED (no media loaded)");
  bool& flag = (out_kind % 2) == 0 ? g->media.rendered_audio
                                   : g->media.rendered_video;
  if (flag)
    return named_fail("Connect", k_vfw_e_already_connected,
                      "VFW_E_ALREADY_CONNECTED");
  flag = true;
  return k_s_ok;
}

i32 TRT_GUEST_ABI ds_filter_qi(void* self, const void* riid, void** out) {
  if (!out) return k_e_pointer;
  *out = nullptr;
  if (!guid_eq(riid, k_iid_unknown) && !guid_eq(riid, k_iid_persist) &&
      !guid_eq(riid, k_iid_base_filter))
    return k_e_nointerface;
  graph_obj* g = graph_from(self);
  base_addref(&g->base);
  *out = self;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_filter_get_class_id(void* self, void* clsid) {
  (void)self;
  if (clsid) memset(clsid, 0, 16);
  return named_fail("IBaseFilter::GetClassID", k_e_notimpl,
                    "E_NOTIMPL (internal combined source/renderer, no "
                    "registered CLSID)");
}
i32 TRT_GUEST_ABI ds_filter_stop(void* self) {
  graph_set_state(graph_from(self), k_state_stopped);
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_filter_pause(void* self) {
  graph_obj* g = graph_from(self);
  {
    std::lock_guard<std::mutex> lk(g->mu);
    if (!ds_any_rendered(g->media))
      return media_control_not_connected("IBaseFilter::Pause");
  }
  graph_set_state(g, k_state_paused);
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_filter_run(void* self, i64 start_time) {
  (void)start_time;  // reference-clock start offset parked
  graph_obj* g = graph_from(self);
  {
    std::lock_guard<std::mutex> lk(g->mu);
    if (!ds_any_rendered(g->media))
      return media_control_not_connected("IBaseFilter::Run");
  }
  graph_set_state(g, k_state_running);
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_filter_get_state(void* self, u32 timeout_ms,
                                      i32* state) {
  (void)timeout_ms;
  if (!state) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *state = g->media.loaded ? g->media.state : k_state_stopped;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_filter_set_sync_source(void* self, void* clock) {
  (void)self;
  if (!clock) return k_s_ok;
  return named_fail("IBaseFilter::SetSyncSource", k_e_notimpl,
                    "E_NOTIMPL (external reference clocks parked; the "
                    "graph clock is steady_clock)");
}
i32 TRT_GUEST_ABI ds_filter_get_sync_source(void* self, void** clock) {
  (void)self;
  if (clock) *clock = nullptr;
  return named_fail("IBaseFilter::GetSyncSource", k_e_notimpl,
                    "E_NOTIMPL (no IReferenceClock object here)");
}
i32 TRT_GUEST_ABI ds_filter_enum_pins(void* self, void** out) {
  if (!out) return k_e_pointer;
  graph_obj* g = graph_from(self);
  *out = &make_ds_enum(g, ds_filter_pins(g, ds_filter_kind(g, self)))->self;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_filter_find_pin(void* self, const u16* id, void** out) {
  if (!out) return k_e_pointer;
  *out = nullptr;
  if (!id) return k_e_pointer;
  graph_obj* g = graph_from(self);
  for (iface* pin : ds_filter_pins(g, ds_filter_kind(g, self))) {
    const std::vector<u16> name = ds_wide(ds_pin_name(ds_pin_kind(g, pin)));
    bool eq = true;
    for (size_t i = 0;; ++i) {
      const u16 want = i < name.size() ? name[i] : 0;
      if (id[i] != want) { eq = false; break; }
      if (!want) break;
    }
    if (eq) {
      base_addref(&g->base);
      *out = pin;
      return k_s_ok;
    }
  }
  return named_fail("IBaseFilter::FindPin", k_vfw_e_not_found,
                    "VFW_E_NOT_FOUND (no pin with that id)");
}
i32 TRT_GUEST_ABI ds_filter_query_info(void* self, void* info) {
  if (!info) return k_e_pointer;
  graph_obj* g = graph_from(self);
  memset(info, 0, 256 + sizeof(void*));
  ds_copy_wide((u16*)info, 128, ds_filter_name(g, ds_filter_kind(g, self)));
  base_addref(&g->base);
  *(void**)((u8*)info + 256) = &g->graph_builder;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_filter_join_graph(void* self, void* graph,
                                       const u16* name) {
  (void)name;
  graph_obj* g = graph_from(self);
  if (!graph || graph == &g->graph_builder) return k_s_ok;
  return named_fail("IBaseFilter::JoinFilterGraph", k_e_notimpl,
                    "E_NOTIMPL (filters belong to their own graph)");
}
i32 TRT_GUEST_ABI ds_filter_query_vendor(void* self, u16** vendor) {
  (void)self;
  if (vendor) *vendor = nullptr;
  return named_fail("IBaseFilter::QueryVendorInfo", k_e_notimpl,
                    "E_NOTIMPL (no vendor string)");
}
const void* k_ds_filter_vtbl[] = {
    (const void*)&ds_filter_qi, (const void*)&iface_addref,
    (const void*)&iface_release,
    (const void*)&ds_filter_get_class_id,   // IPersist
    (const void*)&ds_filter_stop,           // IMediaFilter
    (const void*)&ds_filter_pause,
    (const void*)&ds_filter_run,
    (const void*)&ds_filter_get_state,
    (const void*)&ds_filter_set_sync_source,
    (const void*)&ds_filter_get_sync_source,
    (const void*)&ds_filter_enum_pins,      // IBaseFilter
    (const void*)&ds_filter_find_pin,
    (const void*)&ds_filter_query_info,
    (const void*)&ds_filter_join_graph,
    (const void*)&ds_filter_query_vendor,
};

i32 TRT_GUEST_ABI ds_pin_qi(void* self, const void* riid, void** out) {
  if (!out) return k_e_pointer;
  *out = nullptr;
  if (!guid_eq(riid, k_iid_unknown) && !guid_eq(riid, k_iid_pin))
    return k_e_nointerface;
  graph_obj* g = graph_from(self);
  base_addref(&g->base);
  *out = self;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_pin_connect(void* self, void* receive_pin,
                                 const void* media_type) {
  graph_obj* g = graph_from(self);
  if (media_type) {
    const ds_media_type* mt = (const ds_media_type*)media_type;
    const bool audio = (ds_pin_kind(g, self) % 2) == 0;
    bool null_major = true;
    for (int i = 0; i < 16; ++i) null_major = null_major && mt->major[i] == 0;
    const bool major_ok =
        guid_eq(mt->major, audio ? k_mediatype_audio : k_mediatype_video) ||
        null_major;
    if (!major_ok)
      return named_fail("IPin::Connect", k_vfw_e_invalid_media_type,
                        "VFW_E_INVALIDMEDIATYPE");
  }
  return ds_connect_pins(g, self, receive_pin);
}
i32 TRT_GUEST_ABI ds_pin_receive_connection(void* self, void* connector,
                                            const void* media_type) {
  return ds_pin_connect(self, connector, media_type);
}
i32 TRT_GUEST_ABI ds_pin_disconnect(void* self) {
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  const bool audio = (ds_pin_kind(g, self) % 2) == 0;
  if (!ds_stream_rendered(g->media, audio))
    return named_fail("IPin::Disconnect", k_vfw_e_not_connected,
                      "VFW_E_NOT_CONNECTED");
  if (g->media.state == k_state_running)
    return named_fail("IPin::Disconnect", k_vfw_e_filter_active,
                      "VFW_E_FILTER_ACTIVE");
  (audio ? g->media.rendered_audio : g->media.rendered_video) = false;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_pin_connected_to(void* self, void** out) {
  if (!out) return k_e_pointer;
  *out = nullptr;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  if (!ds_stream_rendered(g->media, (ds_pin_kind(g, self) % 2) == 0))
    return k_vfw_e_not_connected;
  base_addref(&g->base);
  *out = ds_counterpart_pin(g, ds_pin_kind(g, self));
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_pin_connection_media_type(void* self, void* mt) {
  if (!mt) return k_e_pointer;
  graph_obj* g = graph_from(self);
  {
    std::lock_guard<std::mutex> lk(g->mu);
    if (!ds_stream_rendered(g->media, (ds_pin_kind(g, self) % 2) == 0))
      return k_vfw_e_not_connected;
  }
  const bool audio = (ds_pin_kind(g, self) % 2) == 0;
  return ds_fill_media_type(g, audio, (ds_media_type*)mt) ? k_s_ok
                                                          : k_vfw_e_not_found;
}
i32 TRT_GUEST_ABI ds_pin_query_info(void* self, void* info) {
  if (!info) return k_e_pointer;
  graph_obj* g = graph_from(self);
  const int kind = ds_pin_kind(g, self);
  memset(info, 0, 16 + 256);
  base_addref(&g->base);
  *(void**)info = ds_pin_filter(g, kind);
  *(i32*)((u8*)info + 8) = kind < 2 ? 1 : 0;  // PINDIR_OUTPUT / INPUT
  ds_copy_wide((u16*)((u8*)info + 16), 128, ds_wide(ds_pin_name(kind)));
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_pin_query_direction(void* self, i32* dir) {
  if (!dir) return k_e_pointer;
  graph_obj* g = graph_from(self);
  *dir = ds_pin_kind(g, self) < 2 ? 1 : 0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_pin_query_id(void* self, u16** id) {
  if (!id) return k_e_pointer;
  graph_obj* g = graph_from(self);
  *id = make_bstr(ds_wide(ds_pin_name(ds_pin_kind(g, self))));
  return *id ? k_s_ok : k_e_pointer;
}
i32 TRT_GUEST_ABI ds_pin_query_accept(void* self, const void* media_type) {
  if (!media_type) return k_e_pointer;
  graph_obj* g = graph_from(self);
  const ds_media_type* mt = (const ds_media_type*)media_type;
  const bool audio = (ds_pin_kind(g, self) % 2) == 0;
  return guid_eq(mt->major, audio ? k_mediatype_audio : k_mediatype_video)
             ? k_s_ok
             : k_s_false;
}
i32 TRT_GUEST_ABI ds_pin_enum_media_types(void* self, void** out) {
  if (!out) return k_e_pointer;
  graph_obj* g = graph_from(self);
  ds_enum_obj* e = make_ds_enum(g, {});
  e->media_types = true;
  e->audio = (ds_pin_kind(g, self) % 2) == 0;
  *out = &e->self;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ds_pin_query_internal(void* self, void** pins, u32* count) {
  (void)self;
  (void)pins;
  if (count) *count = 0;
  return k_s_false;  // no internal connections to report
}
i32 ds_pin_flush_like(void* self, const char* method) {
  graph_obj* g = graph_from(self);
  if (ds_pin_kind(g, self) >= 2) return k_s_ok;  // renderer input: accept
  return named_fail(method, k_e_notimpl,
                    "E_NOTIMPL (source pin does not receive flush/EOS)");
}
i32 TRT_GUEST_ABI ds_pin_end_of_stream(void* self) {
  return ds_pin_flush_like(self, "IPin::EndOfStream");
}
i32 TRT_GUEST_ABI ds_pin_begin_flush(void* self) {
  return ds_pin_flush_like(self, "IPin::BeginFlush");
}
i32 TRT_GUEST_ABI ds_pin_end_flush(void* self) {
  return ds_pin_flush_like(self, "IPin::EndFlush");
}
i32 TRT_GUEST_ABI ds_pin_new_segment(void* self, i64 start, i64 stop,
                                     double rate) {
  (void)start;
  (void)stop;
  (void)rate;
  return ds_pin_flush_like(self, "IPin::NewSegment");
}
const void* k_ds_pin_vtbl[] = {
    (const void*)&ds_pin_qi, (const void*)&iface_addref,
    (const void*)&iface_release,
    (const void*)&ds_pin_connect,
    (const void*)&ds_pin_receive_connection,
    (const void*)&ds_pin_disconnect,
    (const void*)&ds_pin_connected_to,
    (const void*)&ds_pin_connection_media_type,
    (const void*)&ds_pin_query_info,
    (const void*)&ds_pin_query_direction,
    (const void*)&ds_pin_query_id,
    (const void*)&ds_pin_query_accept,
    (const void*)&ds_pin_enum_media_types,
    (const void*)&ds_pin_query_internal,
    (const void*)&ds_pin_end_of_stream,
    (const void*)&ds_pin_begin_flush,
    (const void*)&ds_pin_end_flush,
    (const void*)&ds_pin_new_segment,
};


// ---- IGraphBuilder / IFilterGraph ----
i32 TRT_GUEST_ABI gb_add_filter(void* self, void* filter, const u16* name) {
  (void)name;
  graph_obj* g = graph_from(self);
  if (filter && ds_filter_kind(g, filter) >= 0) return k_s_ok;
  return named_fail("IGraphBuilder::AddFilter", k_e_notimpl,
                    "E_NOTIMPL (guest filters cannot be hosted here)");
}
i32 TRT_GUEST_ABI gb_remove_filter(void* self, void* filter) {
  if (!filter) return k_e_pointer;
  graph_obj* g = graph_from(self);
  const int kind = ds_filter_kind(g, filter);
  if (kind < 0)
    return named_fail("IGraphBuilder::RemoveFilter", k_vfw_e_not_found,
                      "VFW_E_NOT_FOUND (not a filter in this graph)");
  {
    std::lock_guard<std::mutex> lk(g->mu);
    if (!g->media.loaded)
      return named_fail("IGraphBuilder::RemoveFilter", k_vfw_e_not_found,
                        "VFW_E_NOT_FOUND (graph is empty)");
    if (g->media.state == k_state_running)
      return named_fail("IGraphBuilder::RemoveFilter",
                        k_vfw_e_filter_active, "VFW_E_FILTER_ACTIVE");
    if (kind == 0) {
      g->media = ds_media();
    } else if (kind == 1) {
      g->media.rendered_audio = false;
    } else {
      g->media.rendered_video = false;
    }
  }
  return k_s_ok;
}
i32 TRT_GUEST_ABI gb_enum_filters(void* self, void** out) {
  if (!out) return k_e_pointer;
  graph_obj* g = graph_from(self);
  *out = &make_ds_enum(g, ds_graph_filters(g))->self;
  return k_s_ok;
}
i32 TRT_GUEST_ABI gb_find_filter_by_name(void* self, const u16* name,
                                         void** out) {
  if (out) *out = nullptr;
  if (!name || !out) return k_e_pointer;
  graph_obj* g = graph_from(self);
  for (iface* filter : ds_graph_filters(g)) {
    const std::vector<u16> fname =
        ds_filter_name(g, ds_filter_kind(g, filter));
    bool eq = true;
    for (size_t i = 0;; ++i) {
      const u16 want = i < fname.size() ? fname[i] : 0;
      if (name[i] != want) { eq = false; break; }
      if (!want) break;
    }
    if (eq) {
      base_addref(&g->base);
      *out = filter;
      return k_s_ok;
    }
  }
  return named_fail("IGraphBuilder::FindFilterByName", k_vfw_e_not_found,
                    "VFW_E_NOT_FOUND (no filter with that name)");
}
i32 TRT_GUEST_ABI gb_connect_direct(void* self, void* pin_out, void* pin_in,
                                    const void* media_type) {
  graph_obj* g = graph_from(self);
  if (ds_pin_kind(g, pin_out) >= 0 && ds_pin_kind(g, pin_in) >= 0)
    return ds_pin_connect(pin_out, pin_in, media_type);
  return graph_cannot_render(g, "ConnectDirect", nullptr);
}
i32 TRT_GUEST_ABI gb_reconnect(void* self, void* pin) {
  graph_obj* g = graph_from(self);
  if (ds_pin_kind(g, pin) >= 0) {
    std::lock_guard<std::mutex> lk(g->mu);
    if (!g->media.loaded)
      return named_fail("IGraphBuilder::Reconnect", k_vfw_e_not_connected,
                        "VFW_E_NOT_CONNECTED (no media loaded)");
    ((ds_pin_kind(g, pin) % 2) == 0 ? g->media.rendered_audio
                                    : g->media.rendered_video) = true;
    return k_s_ok;
  }
  return graph_cannot_render(g, "Reconnect", nullptr);
}
i32 TRT_GUEST_ABI gb_disconnect(void* self, void* pin) {
  graph_obj* g = graph_from(self);
  if (ds_pin_kind(g, pin) >= 0) return ds_pin_disconnect(pin);
  return named_fail("IGraphBuilder::Disconnect", k_vfw_e_not_connected,
                    "VFW_E_NOT_CONNECTED (nothing is connected)");
}
i32 TRT_GUEST_ABI gb_set_default_sync_source(void* self) {
  (void)self;
  // Truthful no-op: a stopped graph with no filters needs no clock.
  return k_s_ok;
}
i32 TRT_GUEST_ABI gb_connect(void* self, void* pin_out, void* pin_in) {
  graph_obj* g = graph_from(self);
  if (ds_pin_kind(g, pin_out) >= 0 && ds_pin_kind(g, pin_in) >= 0)
    return ds_connect_pins(g, pin_out, pin_in);
  return graph_cannot_render(g, "Connect", nullptr);
}
i32 TRT_GUEST_ABI gb_render(void* self, void* pin_out) {
  graph_obj* g = graph_from(self);
  if (ds_pin_kind(g, pin_out) >= 0 && ds_pin_kind(g, pin_out) < 2) {
    std::lock_guard<std::mutex> lk(g->mu);
    if (!g->media.loaded)
      return named_fail("IGraphBuilder::Render", k_vfw_e_not_connected,
                        "VFW_E_NOT_CONNECTED (no media loaded)");
    ((ds_pin_kind(g, pin_out) % 2) == 0 ? g->media.rendered_audio
                                        : g->media.rendered_video) = true;
    return k_s_ok;
  }
  return graph_cannot_render(g, "Render", nullptr);
}
i32 TRT_GUEST_ABI gb_render_file(void* self, const u16* file,
                                 const u16* playlist) {
  (void)playlist;
  if (!file) return k_e_pointer;
  return graph_load(graph_from(self), "RenderFile", file, true);
}
i32 TRT_GUEST_ABI gb_add_source_filter(void* self, const u16* file,
                                       const u16* name, void** out) {
  (void)name;
  if (out) *out = nullptr;
  if (!file) return k_e_pointer;
  graph_obj* g = graph_from(self);
  const i32 hr = graph_load(g, "AddSourceFilter", file, false);
  if (hr == k_s_ok && out) {
    base_addref(&g->base);
    *out = &g->source_filter;
  }
  return hr;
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
                    "VFW_E_NOT_CONNECTED (the graph is unrendered)");
}
bool graph_rendered(graph_obj* g) {
  std::lock_guard<std::mutex> lk(g->mu);
  return ds_any_rendered(g->media);
}
i32 TRT_GUEST_ABI mc_run(void* self) {
  graph_obj* g = graph_from(self);
  if (!graph_rendered(g))
    return media_control_not_connected("IMediaControl::Run");
  graph_set_state(g, k_state_running);
  return k_s_ok;
}
i32 TRT_GUEST_ABI mc_pause(void* self) {
  graph_obj* g = graph_from(self);
  if (!graph_rendered(g))
    return media_control_not_connected("IMediaControl::Pause");
  graph_set_state(g, k_state_paused);
  return k_s_ok;
}
i32 TRT_GUEST_ABI mc_stop(void* self) {
  graph_set_state(graph_from(self), k_state_stopped);
  return k_s_ok;
}
i32 TRT_GUEST_ABI mc_get_state(void* self, i32 timeout_ms, i32* state) {
  (void)timeout_ms;  // transitions are synchronous here
  if (!state) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *state = g->media.loaded ? g->media.state : k_state_stopped;
  return k_s_ok;
}
i32 TRT_GUEST_ABI mc_render_file(void* self, const u16* file) {
  if (!file) return k_e_pointer;
  return graph_load(graph_from(self), "RenderFile", file, true);
}
i32 TRT_GUEST_ABI mc_add_source_filter(void* self, const u16* file,
                                       void** out) {
  if (out) *out = nullptr;
  if (!file) return k_e_pointer;
  graph_obj* g = graph_from(self);
  const i32 hr = graph_load(g, "AddSourceFilter", file, false);
  if (hr == k_s_ok && out) {
    base_addref(&g->base);
    *out = &g->source_filter;
  }
  return hr;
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
  graph_set_state(graph_from(self), k_state_stopped);
  return k_s_ok;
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
  if (!code || !param1 || !param2) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::unique_lock<std::mutex> lk(g->mu);
  // Wait only while running (an EC_COMPLETE can actually arrive);
  // an unrendered/paused graph returns E_ABORT at once, never hangs.
  if (g->events.empty() && g->media.loaded &&
      g->media.state == k_state_running && !g->media.completed &&
      timeout_ms != 0) {
    auto ready = [&] {
      return !g->events.empty() || g->media.state != k_state_running ||
             g->media.completed;
    };
    if (timeout_ms < 0)
      g->cv.wait(lk, ready);
    else
      g->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), ready);
  }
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
  if (!ev_code) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::unique_lock<std::mutex> lk(g->mu);
  if (g->events.empty() && g->media.loaded &&
      g->media.state == k_state_running && !g->media.completed &&
      timeout_ms != 0) {
    auto ready = [&] {
      return !g->events.empty() || g->media.state != k_state_running ||
             g->media.completed;
    };
    if (timeout_ms < 0)
      g->cv.wait(lk, ready);
    else
      g->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), ready);
  }
  if (g->events.empty()) {
    *ev_code = 0;
    return k_e_abort;
  }
  // Peek, do not consume: GetEvent still drains the queued event.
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
  if (!caps) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *caps = g->media.loaded ? k_seek_caps : 0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ms_check_capabilities(void* self, u32* caps) {
  if (!caps) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  const u32 supported = g->media.loaded ? k_seek_caps : 0;
  const u32 wanted = *caps;
  *caps = wanted & supported;
  return (wanted & ~supported) == 0 ? k_s_ok : k_s_false;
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
i32 seeking_value(graph_obj* g, const char* method, i64* out, int which) {
  if (!out) return k_e_pointer;
  std::lock_guard<std::mutex> lk(g->mu);
  if (!g->media.loaded) {
    *out = 0;
    return seeking_not_connected(method);
  }
  *out = which == 0 ? g->media.duration
         : which == 1 ? g->media.stop_position
         : which == 2 ? graph_position_locked(g)
                      : 0;  // preroll
  return k_s_ok;
}
i32 TRT_GUEST_ABI ms_get_duration(void* self, i64* out) {
  return seeking_value(graph_from(self), "IMediaSeeking", out, 0);
}
i32 TRT_GUEST_ABI ms_get_stop_position(void* self, i64* out) {
  return seeking_value(graph_from(self), "IMediaSeeking", out, 1);
}
i32 TRT_GUEST_ABI ms_get_current_position(void* self, i64* out) {
  return seeking_value(graph_from(self), "IMediaSeeking", out, 2);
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
  graph_obj* g = graph_from(self);
  if ((current_flags | stop_flags) & 0x10u)  // AM_SEEKING_Segment
    return named_fail("IMediaSeeking::SetPositions", k_e_notimpl,
                      "E_NOTIMPL (segment seeking parked)");
  bool restart_worker = false;
  bool was_completed = false;
  i32 result = k_s_ok;
  {
    std::lock_guard<std::mutex> lk(g->mu);
    ds_media& m = g->media;
    if (!m.loaded) return seeking_not_connected("IMediaSeeking::SetPositions");
    i64 new_pos = graph_position_locked(g);
    i64 new_stop = m.stop_position;
    const u32 cmode = current_flags & 0x3u;
    const u32 smode = stop_flags & 0x3u;
    if (current && cmode == 1) new_pos = *current;
    else if (current && cmode != 0) new_pos += *current;
    if (stop && smode == 1) new_stop = *stop;
    else if (stop && smode == 2) new_stop += *stop;
    else if (stop && smode == 3) new_stop = new_pos + *stop;
    if (new_pos < 0) new_pos = 0;
    if (new_pos > m.duration) new_pos = m.duration;
    if (new_stop < 0) new_stop = 0;
    if (new_stop > m.duration) new_stop = m.duration;
    if (new_stop < new_pos) {
      result = named_fail("IMediaSeeking::SetPositions",
                          k_vfw_e_start_time_after_end,
                          "VFW_E_START_TIME_AFTER_END");
    } else {
      m.position = new_pos;
      m.stop_position = new_stop;
      was_completed = m.completed;
      m.completed = false;
      if (m.state == k_state_running) {
        m.run_base = new_pos;
        m.segment_position = new_pos;
        m.run_start = now_100ns();
        m.generation++;
        restart_worker = true;
      }
      if (current && (current_flags & 0x8u)) *current = new_pos;
      if (stop && (stop_flags & 0x8u)) *stop = new_stop;
    }
  }
  g->cv.notify_all();
  if (restart_worker && was_completed) {
    // Worker had exited at the previous EC_COMPLETE; respawn it.
    graph_join_worker(g);
    std::lock_guard<std::mutex> lk(g->mu);
    if (g->media.state == k_state_running && !g->worker.joinable())
      g->worker = std::thread(&graph_worker, g);
  }
  return result;
}
i32 TRT_GUEST_ABI ms_get_positions(void* self, i64* current, i64* stop) {
  if (!current || !stop) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  if (!g->media.loaded) {
    *current = 0;
    *stop = 0;
    return seeking_not_connected("IMediaSeeking::GetPositions");
  }
  *current = graph_position_locked(g);
  *stop = g->media.stop_position;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ms_get_available(void* self, i64* earliest, i64* latest) {
  if (!earliest || !latest) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  if (!g->media.loaded) {
    *earliest = 0;
    *latest = 0;
    return seeking_not_connected("IMediaSeeking::GetAvailable");
  }
  *earliest = 0;
  *latest = g->media.duration;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ms_set_rate(void* self, double rate) {
  (void)self;
  if (rate == 1.0) return k_s_ok;
  return named_fail("IMediaSeeking::SetRate", k_e_notimpl,
                    "E_NOTIMPL (variable rate parked; rate is 1.0)");
}
i32 TRT_GUEST_ABI ms_get_rate(void* self, double* rate) {
  (void)self;
  if (!rate) return k_e_pointer;
  *rate = 1.0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI ms_get_preroll(void* self, i64* out) {
  return seeking_value(graph_from(self), "IMediaSeeking", out, 3);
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
i32 position_value(graph_obj* g, const char* method, double* out,
                   int which) {
  if (!out) return k_e_pointer;
  std::lock_guard<std::mutex> lk(g->mu);
  if (!g->media.loaded) {
    *out = 0.0;
    return seeking_not_connected(method);
  }
  const i64 v = which == 0 ? g->media.duration
                : which == 1 ? graph_position_locked(g)
                : which == 2 ? g->media.stop_position
                             : 0;
  *out = (double)v / 10000000.0;
  return k_s_ok;
}
i32 position_seek(graph_obj* g, double seconds, bool stop) {
  i64 value = (i64)(seconds * 10000000.0);
  u32 flags = 1;  // absolute
  if (stop)
    return ms_set_positions(&g->media_seeking, nullptr, 0, &value, flags);
  return ms_set_positions(&g->media_seeking, &value, flags, nullptr, 0);
}
i32 TRT_GUEST_ABI mp_get_duration(void* self, double* out) {
  return position_value(graph_from(self), "IMediaPosition", out, 0);
}
i32 TRT_GUEST_ABI mp_put_current_position(void* self, double value) {
  return position_seek(graph_from(self), value, false);
}
i32 TRT_GUEST_ABI mp_get_current_position(void* self, double* out) {
  return position_value(graph_from(self), "IMediaPosition", out, 1);
}
i32 TRT_GUEST_ABI mp_get_stop_time(void* self, double* out) {
  return position_value(graph_from(self), "IMediaPosition", out, 2);
}
i32 TRT_GUEST_ABI mp_put_stop_time(void* self, double value) {
  return position_seek(graph_from(self), value, true);
}
i32 TRT_GUEST_ABI mp_get_preroll_time(void* self, double* out) {
  return position_value(graph_from(self), "IMediaPosition", out, 3);
}
i32 TRT_GUEST_ABI mp_put_preroll_time(void* self, double value) {
  (void)self;
  if (value == 0.0) return k_s_ok;
  return named_fail("IMediaPosition::put_PrerollTime", k_e_notimpl,
                    "E_NOTIMPL (preroll is zero here)");
}
i32 TRT_GUEST_ABI mp_put_rate(void* self, double rate) {
  (void)self;
  if (rate == 1.0) return k_s_ok;
  return named_fail("IMediaPosition::put_Rate", k_e_notimpl,
                    "E_NOTIMPL (variable rate parked; rate is 1.0)");
}
i32 TRT_GUEST_ABI mp_get_rate(void* self, double* rate) {
  (void)self;
  if (!rate) return k_e_pointer;
  *rate = 1.0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI mp_can_seek_forward(void* self, i32* out) {
  if (!out) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *out = g->media.loaded ? k_oatrue : k_oafalse;
  return k_s_ok;
}
i32 TRT_GUEST_ABI mp_can_seek_backward(void* self, i32* out) {
  if (!out) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  *out = g->media.loaded ? k_oatrue : k_oafalse;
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
i32 TRT_GUEST_ABI bv_get_avg_time_per_frame(void* self, double* out) {
  if (!out) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  if (!g->media.loaded || !g->media.has_video) {
    *out = 0.0;
    return video_not_connected("IBasicVideo::get_AvgTimePerFrame");
  }
  *out = (double)g->media.avg_frame_time / 10000000.0;
  return k_s_ok;
}
i32 video_value(graph_obj* g, const char* method, i32* out, int which) {
  if (!out) return k_e_pointer;
  std::lock_guard<std::mutex> lk(g->mu);
  if (!g->media.loaded || !g->media.has_video) {
    *out = 0;
    return video_not_connected(method);
  }
  *out = which == 0 ? (i32)g->media.video_bitrate
         : which == 1 ? 0
         : which == 2 ? (i32)g->media.width
                      : (i32)g->media.height;
  return k_s_ok;
}
i32 TRT_GUEST_ABI bv_get_bit_rate(void* self, i32* out) {
  return video_value(graph_from(self), "IBasicVideo", out, 0);
}
i32 TRT_GUEST_ABI bv_get_bit_error_rate(void* self, i32* out) {
  return video_value(graph_from(self), "IBasicVideo", out, 1);
}
i32 TRT_GUEST_ABI bv_get_video_width(void* self, i32* out) {
  return video_value(graph_from(self), "IBasicVideo", out, 2);
}
i32 TRT_GUEST_ABI bv_get_video_height(void* self, i32* out) {
  return video_value(graph_from(self), "IBasicVideo", out, 3);
}
#define DS_RECT_PUT(name, field)                                              \
  i32 TRT_GUEST_ABI name(void* self, i32 value) {                             \
    graph_obj* g = graph_from(self);                                          \
    std::lock_guard<std::mutex> lk(g->mu);                                    \
    g->field = value;                                                         \
    return k_s_ok;                                                            \
  }
#define DS_SRC_GET(name, method, field, full)                                 \
  i32 TRT_GUEST_ABI name(void* self, i32* out) {                              \
    if (!out) return k_e_pointer;                                             \
    graph_obj* g = graph_from(self);                                          \
    std::lock_guard<std::mutex> lk(g->mu);                                    \
    if (!g->media.loaded || !g->media.has_video) {                            \
      *out = 0;                                                               \
      return video_not_connected(method);                                     \
    }                                                                         \
    *out = g->field ? g->field : (i32)(full);                                 \
    return k_s_ok;                                                            \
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
DS_SRC_GET(bv_get_source_left, "IBasicVideo::get_SourceLeft", src_left, 0)
DS_RECT_PUT(bv_put_source_width, src_width)
DS_SRC_GET(bv_get_source_width, "IBasicVideo::get_SourceWidth", src_width, g->media.width)
DS_RECT_PUT(bv_put_source_top, src_top)
DS_SRC_GET(bv_get_source_top, "IBasicVideo::get_SourceTop", src_top, 0)
DS_RECT_PUT(bv_put_source_height, src_height)
DS_SRC_GET(bv_get_source_height, "IBasicVideo::get_SourceHeight", src_height, g->media.height)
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
  if (!left || !top || !width || !height) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  if (!g->media.loaded || !g->media.has_video) {
    *left = *top = *width = *height = 0;
    return video_not_connected("IBasicVideo::GetSourcePosition");
  }
  *left = g->src_left;
  *top = g->src_top;
  *width = g->src_width ? g->src_width : (i32)g->media.width;
  *height = g->src_height ? g->src_height : (i32)g->media.height;
  return k_s_ok;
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
  if (!width || !height) return k_e_pointer;
  graph_obj* g = graph_from(self);
  std::lock_guard<std::mutex> lk(g->mu);
  if (!g->media.loaded || !g->media.has_video) {
    *width = 0;
    *height = 0;
    return video_not_connected("IBasicVideo::GetVideoSize");
  }
  *width = (i32)g->media.width;
  *height = (i32)g->media.height;
  return k_s_ok;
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
  if (!size) return k_e_pointer;
  std::vector<u8> dib;
  if (!ds_current_image(graph_from(self), &dib)) {
    *size = 0;
    return video_not_connected("IBasicVideo::GetCurrentImage");
  }
  if (!image || *size < (i32)dib.size()) {
    *size = (i32)dib.size();
    return image ? (i32)0x8007000Eu /* E_OUTOFMEMORY: buffer too small */
                 : k_s_ok;
  }
  memcpy(image, dib.data(), dib.size());
  *size = (i32)dib.size();
  return k_s_ok;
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
i32 vw_ideal_image_size(graph_obj* g, const char* method, i32* width,
                        i32* height) {
  if (!width || !height) return k_e_pointer;
  std::lock_guard<std::mutex> lk(g->mu);
  if (!g->media.loaded || !g->media.has_video) {
    *width = 0;
    *height = 0;
    return video_not_connected(method);
  }
  *width = (i32)g->media.width;
  *height = (i32)g->media.height;
  return k_s_ok;
}
i32 TRT_GUEST_ABI vw_get_min_ideal_image_size(void* self, i32* width,
                                              i32* height) {
  return vw_ideal_image_size(graph_from(self),
                             "IVideoWindow::GetMinIdealImageSize", width,
                             height);
}
i32 TRT_GUEST_ABI vw_get_max_ideal_image_size(void* self, i32* width,
                                              i32* height) {
  return vw_ideal_image_size(graph_from(self),
                             "IVideoWindow::GetMaxIdealImageSize", width,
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

void graph_destroy(void* p) {
  graph_obj* g = (graph_obj*)p;
  {
    std::lock_guard<std::mutex> lk(g->mu);
    g->media.state = k_state_stopped;
    g->media.generation++;
  }
  g->cv.notify_all();
  graph_join_worker(g);
  delete g;
}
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
  g->source_filter = {k_ds_filter_vtbl, &g->base};
  g->audio_renderer = {k_ds_filter_vtbl, &g->base};
  g->video_renderer = {k_ds_filter_vtbl, &g->base};
  g->source_audio_pin = {k_ds_pin_vtbl, &g->base};
  g->source_video_pin = {k_ds_pin_vtbl, &g->base};
  g->audio_in_pin = {k_ds_pin_vtbl, &g->base};
  g->video_in_pin = {k_ds_pin_vtbl, &g->base};
  log_once("ds:filtergraph",
           "quartz: FilterGraph created (AVI/WAV/MP3/Ogg source + "
           "renderer; compressed video unsupported named)");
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
    case k_vfw_e_filter_active:
      return "This operation cannot be performed because the filter is "
             "active.";
    case k_vfw_e_already_connected:
      return "At least one of the pins involved in the operation is "
             "already connected.";
    case k_vfw_e_no_acceptable_types:
      return "There is no common media type between these pins.";
    case k_vfw_e_invalid_direction:
      return "Two pins of the same direction cannot be connected.";
    case k_vfw_e_invalid_media_type:
      return "The specified media type is invalid.";
    case k_vfw_e_wrong_state:
      return "The operation could not be performed because the filter "
             "is in the wrong state.";
    case k_vfw_e_start_time_after_end:
      return "The start time is after the end time.";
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

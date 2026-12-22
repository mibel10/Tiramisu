// tiramisu/src/trt/bridge_dmusic.cpp
// DirectMusic family bridge (R6 slice 1): dmusic.dll / dmsynth.dll /
// dmloader.dll / dmime.dll / dmstyle.dll / dmband.dll / dmcompos.dll /
// dmusic32.dll / dmscript.dll.
//
// Why: the Wine-coverage matrix (2026-12-22, R6) found the whole
// DirectMusic family ABSENT. Late-90s/early-2000s titles that probe
// CoCreateInstance(CLSID_DirectMusicPerformance) either failed unnamed
// or (pre-R1) got a synthesized universal COM object that fake-succeeded
// PlaySegment into silence-as-success.
//
// What is REAL here: the registered module surface (COM server exports +
// DirectMusicCreate), truthful CoCreateInstance / QueryInterface for the
// entry objects a score title creates first -- IDirectMusicPerformance8,
// IDirectMusicLoader8, IDirectMusicComposer8 and the IDirectMusic8 core
// object -- with full Wine-header vtable layouts, refcounting, and the
// shell state that can be answered truthfully (prepare/bumper times,
// loader search directory + cache flags, notification types, IsPlaying
// = S_FALSE because nothing is playing, EnumPort/EnumObject = S_FALSE
// because the enumeration is genuinely empty, GetGraph/GetDefaultAudioPath
// report that none exists).
//
// What is NOT, and is a named failure, never fake success: there is no
// DirectMusic synthesizer, no DLS collection, no segment/style/band
// parser and no audiopath in this runtime. The existing winmm MIDI path
// does not render either (bridge_winmm.cpp midiOutShortMsg discards the
// message), so it cannot back PlaySegment. Therefore PlaySegment[Ex],
// DownloadInstrument, CreateAudioPath[Standard], InitAudio with a
// default audiopath, Loader GetObject/LoadObjectFromFile/ScanDirectory
// and every Composer method return E_NOTIMPL with a verdict-style log
// line ("DirectMusic score unsupported (silent): ..."), outs nulled, so
// the title takes its no-DirectMusic fallback and runs silent, exactly
// as on a PC without DirectMusic. EnumPort advertises NO software-synth
// port, because none renders. The remaining DirectMusic CLSIDs
// (Segment, Style, Band, Script, ...) fail CoCreateInstance with named
// REGDB_E_CLASSNOTREG.
//
// GUIDs and vtable slot order are from Wine's dmusici.h / dmusicc.h,
// verified 2026-12-22; none are guessed. (The paused honest-surfaces
// draft's CLSID_DirectMusic value d2ac2880-... was wrong; Wine dmusicc.h
// has 636b9f10-0c7d-11d1-95b2-0020afdc7421, used here.)
#include "bridge_dmusic.h"
#include "bridge_ole.h"
#include "thunk.h"
#include "trt.h"

#include <atomic>
#include <mutex>
#include <string>

#include <stdio.h>
#include <string.h>

extern "C" {
// Monotonic millisecond clock (bridge_kernel32.cpp), for GetTime.
u64 TRT_STDCALL trt_GetTickCount64(void);
}

namespace {

constexpr int S_OK_ = 0;
constexpr int S_FALSE_ = 1;
constexpr int E_NOTIMPL_ = (int)0x80004001;
constexpr int E_NOINTERFACE_ = (int)0x80004002;
constexpr int E_POINTER_ = (int)0x80004003;
constexpr int E_FAIL_ = (int)0x80004005;
constexpr int E_INVALIDARG_ = (int)0x80070057;
constexpr int REGDB_E_CLASSNOTREG_ = (int)0x80040154;

void log_line(const std::string& s) { trt_core_log(s.c_str()); }

// Named failure for anything that would need a real synth/parser.
// Log-once per call site name so a title polling PlaySegment in a loop
// does not flood the log; the first line carries the verdict wording.
int score_unsupported(const char* what) {
  static std::mutex mu;
  static std::string seen[64];
  static int seen_n = 0;
  bool first = false;
  {
    std::lock_guard<std::mutex> lock(mu);
    first = true;
    for (int i = 0; i < seen_n; ++i)
      if (seen[i] == what) first = false;
    if (first && seen_n < 64) seen[seen_n++] = what;
  }
  if (first) {
    log_line(std::string("trt: DirectMusic score unsupported (silent): ") +
             what +
             " -> E_NOTIMPL (no DirectMusic synthesizer/segment parser "
             "here; the title runs silent)");
  }
  return E_NOTIMPL_;
}

// ---- GUIDs (memory byte order), Wine dmusici.h / dmusicc.h ----
#define GUID_BYTES(a, b, c, d, e, f, g, h, i, j, k)                          \
  {                                                                           \
    (u8)((a) & 0xFF), (u8)(((a) >> 8) & 0xFF), (u8)(((a) >> 16) & 0xFF),      \
        (u8)(((a) >> 24) & 0xFF), (u8)((b) & 0xFF), (u8)(((b) >> 8) & 0xFF), \
        (u8)((c) & 0xFF), (u8)(((c) >> 8) & 0xFF), (u8)(d), (u8)(e),         \
        (u8)(f), (u8)(g), (u8)(h), (u8)(i), (u8)(j), (u8)(k)                  \
  }
#define DM_GUID(a) \
  GUID_BYTES(a, 0xB39B, 0x11D1, 0x87, 0x04, 0x00, 0x60, 0x08, 0x93, 0xB1, 0xBD)

constexpr u8 k_iid_iunknown[16] =
    GUID_BYTES(0x00000000, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00,
               0x00, 0x46);
constexpr u8 k_iid_classfactory[16] =
    GUID_BYTES(0x00000001, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00,
               0x00, 0x46);

// CLSIDs with a shell object.
constexpr u8 k_clsid_directmusic[16] =
    GUID_BYTES(0x636B9F10, 0x0C7D, 0x11D1, 0x95, 0xB2, 0x00, 0x20, 0xAF, 0xDC,
               0x74, 0x21);
constexpr u8 k_clsid_performance[16] = DM_GUID(0xD2AC2881);
constexpr u8 k_clsid_composer[16] = DM_GUID(0xD2AC2890);
constexpr u8 k_clsid_loader[16] = DM_GUID(0xD2AC2892);

// IIDs the shell objects answer to.
constexpr u8 k_iid_directmusic[16] =
    GUID_BYTES(0x6536115A, 0x7B2D, 0x11D2, 0xBA, 0x18, 0x00, 0x00, 0xF8, 0x75,
               0xAC, 0x12);
constexpr u8 k_iid_directmusic2[16] =
    GUID_BYTES(0x6FC2CAE1, 0xBC78, 0x11D2, 0xAF, 0xA6, 0x00, 0xAA, 0x00, 0x24,
               0xD8, 0xB6);
constexpr u8 k_iid_directmusic8[16] =
    GUID_BYTES(0x2D3629F7, 0x813D, 0x4939, 0x85, 0x08, 0xF0, 0x5C, 0x6B, 0x75,
               0xFD, 0x97);
constexpr u8 k_iid_performance[16] =
    GUID_BYTES(0x07D43D03, 0x6523, 0x11D2, 0x87, 0x1D, 0x00, 0x60, 0x08, 0x93,
               0xB1, 0xBD);
constexpr u8 k_iid_performance2[16] =
    GUID_BYTES(0x6FC2CAE0, 0xBC78, 0x11D2, 0xAF, 0xA6, 0x00, 0xAA, 0x00, 0x24,
               0xD8, 0xB6);
constexpr u8 k_iid_performance8[16] =
    GUID_BYTES(0x679C4137, 0xC62E, 0x4147, 0xB2, 0xB4, 0x9D, 0x56, 0x9A, 0xCB,
               0x25, 0x4C);
constexpr u8 k_iid_loader[16] =
    GUID_BYTES(0x2FFAACA2, 0x5DCA, 0x11D2, 0xAF, 0xA6, 0x00, 0xAA, 0x00, 0x24,
               0xD8, 0xB6);
constexpr u8 k_iid_loader8[16] =
    GUID_BYTES(0x19E7C08C, 0x0A44, 0x4E6A, 0xA1, 0x16, 0x59, 0x5A, 0x7C, 0xD5,
               0xDE, 0x8C);
// IID_IDirectMusicComposer8 is an alias of IID_IDirectMusicComposer.
constexpr u8 k_iid_composer[16] = DM_GUID(0xD2AC28BF);

bool guid_eq(const void* a, const u8* b) {
  return a && memcmp(a, b, 16) == 0;
}

// DirectMusic classes with no shell: named REGDB_E_CLASSNOTREG so the
// failure is countable instead of a bare-GUID ole miss.
struct named_class {
  const char* name;
  u8 clsid[16];
  std::atomic<bool> logged{false};
};
named_class g_named_classes[] = {
    {"DirectMusicSegment", DM_GUID(0xD2AC2882)},
    {"DirectMusicSegmentState", DM_GUID(0xD2AC2883)},
    {"DirectMusicGraph", DM_GUID(0xD2AC2884)},
    {"DirectMusicStyle", DM_GUID(0xD2AC288A)},
    {"DirectMusicChordMap", DM_GUID(0xD2AC288F)},
    {"DirectMusicBand",
     GUID_BYTES(0x79BA9E00, 0xB6EE, 0x11D1, 0x86, 0xBE, 0x00, 0xC0, 0x4F,
                0xBF, 0x8F, 0xEF)},
    {"DirectMusicContainer",
     GUID_BYTES(0x9301E380, 0x1F22, 0x11D3, 0x82, 0x26, 0xD2, 0xFA, 0x76,
                0x25, 0x5D, 0x47)},
    {"DirectMusicSong",
     GUID_BYTES(0xAED5F0A5, 0xD972, 0x483D, 0xA3, 0x84, 0x64, 0x9D, 0xFE,
                0xB9, 0xC1, 0x81)},
    {"DirectMusicScript",
     GUID_BYTES(0x810B5013, 0xE88D, 0x11D2, 0x8B, 0xC1, 0x00, 0x60, 0x08,
                0x93, 0xB1, 0xB6)},
    {"DirectMusicAudioPathConfig",
     GUID_BYTES(0xEE0B9CA0, 0xA81E, 0x11D3, 0x9B, 0xD1, 0x00, 0x80, 0xC7,
                0x15, 0x0A, 0x74)},
    {"DirectMusicSynthSink",
     GUID_BYTES(0xAEC17CE3, 0xA514, 0x11D1, 0xAF, 0xA6, 0x00, 0xAA, 0x00,
                0x24, 0xD8, 0xB6)},
    {"DirectMusicSection",
     GUID_BYTES(0x3F037241, 0x414E, 0x11D1, 0xA7, 0xCE, 0x00, 0xA0, 0xC9,
                0x13, 0xF7, 0x3C)},
    {"DirectMusicTemplate",
     GUID_BYTES(0xD30BCC65, 0x60E8, 0x11D1, 0xA7, 0xCE, 0x00, 0xA0, 0xC9,
                0x13, 0xF7, 0x3C)},
    {"DirectMusicCollection",
     GUID_BYTES(0x480FF4B0, 0x28B2, 0x11D1, 0xBE, 0xF7, 0x00, 0xC0, 0x4F,
                0xBF, 0x8F, 0xEF)},
    {"DirectMusicSynth",
     GUID_BYTES(0x58C2B4D0, 0x46E7, 0x11D1, 0x89, 0xAC, 0x00, 0xA0, 0xC9,
                0x05, 0x41, 0x29)},
};

int named_class_fail(named_class* cls, void** out) {
  if (out) *out = nullptr;
  if (cls && !cls->logged.exchange(true)) {
    log_line(std::string("trt: DirectMusic CoCreateInstance(CLSID_") +
             cls->name +
             ") -> REGDB_E_CLASSNOTREG (DirectMusic score unsupported "
             "(silent); the title runs silent)");
  }
  return REGDB_E_CLASSNOTREG_;
}

// ---- Shell objects ----
// One struct, one vtable per interface kind. The 8-suffixed vtable is a
// prefix extension of the base interface, so QueryInterface for any
// supported IID returns the same object.
enum class Kind { Core, Performance, Loader, Composer, ClassFactory };

struct DmObj {
  const void* const* vtbl;
  std::atomic<long> ref{1};
  Kind kind;
  // Performance shell state.
  bool initialized = false;
  u32 prepare_ms = 0;
  u32 bumper_ms = 0;
  void* notification_handle = nullptr;
  DmObj* core = nullptr;  // owned IDirectMusic core from Init, if any
  // Loader shell state.
  std::string search_dir;
  bool cache_enabled = true;
  // ClassFactory target CLSID (16 bytes, copied).
  u8 factory_clsid[16] = {};
};

extern const void* const k_core_vtbl[];
extern const void* const k_performance_vtbl[];
extern const void* const k_loader_vtbl[];
extern const void* const k_composer_vtbl[];
extern const void* const k_classfactory_vtbl[];

DmObj* new_obj(Kind kind, const void* const* vtbl) {
  DmObj* o = new DmObj();
  o->vtbl = vtbl;
  o->kind = kind;
  return o;
}

bool iid_supported(Kind kind, const void* iid) {
  if (guid_eq(iid, k_iid_iunknown)) return true;
  switch (kind) {
    case Kind::Core:
      return guid_eq(iid, k_iid_directmusic) ||
             guid_eq(iid, k_iid_directmusic2) ||
             guid_eq(iid, k_iid_directmusic8);
    case Kind::Performance:
      return guid_eq(iid, k_iid_performance) ||
             guid_eq(iid, k_iid_performance2) ||
             guid_eq(iid, k_iid_performance8);
    case Kind::Loader:
      return guid_eq(iid, k_iid_loader) || guid_eq(iid, k_iid_loader8);
    case Kind::Composer:
      return guid_eq(iid, k_iid_composer);
    case Kind::ClassFactory:
      return guid_eq(iid, k_iid_classfactory);
  }
  return false;
}

int TRT_GUEST_ABI com_qi(DmObj* self, const void* iid, void** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  if (!iid) return E_INVALIDARG_;
  if (!iid_supported(self->kind, iid)) return E_NOINTERFACE_;
  self->ref.fetch_add(1);
  *out = self;
  return S_OK_;
}
u32 TRT_GUEST_ABI com_addref(DmObj* self) {
  return (u32)self->ref.fetch_add(1) + 1;
}
u32 TRT_GUEST_ABI com_release(DmObj* self) {
  long n = self->ref.fetch_sub(1) - 1;
  if (n == 0) {
    if (self->core) com_release(self->core);
    delete self;
  }
  return (u32)(n < 0 ? 0 : n);
}

// Create a shell object for clsid/iid, or the named failure. Shared by
// CoCreateInstance personalities, DllGetClassObject factories and the
// host/test entry.
int create_for(const void* clsid, const void* iid, void** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  if (!clsid || !iid) return E_INVALIDARG_;
  Kind kind;
  const void* const* vtbl;
  if (guid_eq(clsid, k_clsid_directmusic)) {
    kind = Kind::Core; vtbl = k_core_vtbl;
  } else if (guid_eq(clsid, k_clsid_performance)) {
    kind = Kind::Performance; vtbl = k_performance_vtbl;
  } else if (guid_eq(clsid, k_clsid_loader)) {
    kind = Kind::Loader; vtbl = k_loader_vtbl;
  } else if (guid_eq(clsid, k_clsid_composer)) {
    kind = Kind::Composer; vtbl = k_composer_vtbl;
  } else {
    for (named_class& cls : g_named_classes)
      if (guid_eq(clsid, cls.clsid)) return named_class_fail(&cls, out);
    log_line("trt: DirectMusic CoCreateInstance(unknown CLSID) -> "
             "REGDB_E_CLASSNOTREG");
    return REGDB_E_CLASSNOTREG_;
  }
  if (!iid_supported(kind, iid)) return E_NOINTERFACE_;
  *out = new_obj(kind, vtbl);
  return S_OK_;
}

int shell_factory(const void* iid, void** out, void* user) {
  return create_for(user, iid, out);
}
int named_factory(const void* /*iid*/, void** out, void* user) {
  return named_class_fail(static_cast<named_class*>(user), out);
}

// ---- IDirectMusic8 core ----
// No port renders MIDI here, so enumeration is truthfully empty and
// every port/clock/buffer request is a named failure.
int TRT_GUEST_ABI core_enum_port(DmObj*, u32 /*index*/, void* caps) {
  if (!caps) return E_POINTER_;
  // S_FALSE: index is past the (empty) port list. Caps untouched apart
  // from what the caller set; no software-synth port is advertised.
  return S_FALSE_;
}
int TRT_GUEST_ABI core_create_music_buffer(DmObj*, void*, void** out,
                                           void*) {
  if (out) *out = nullptr;
  return score_unsupported("IDirectMusic8::CreateMusicBuffer");
}
int TRT_GUEST_ABI core_create_port(DmObj*, const void*, void*, void** out,
                                   void*) {
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusic8::CreatePort (no DirectMusic port exists here)");
}
int TRT_GUEST_ABI core_enum_master_clock(DmObj*, u32, void* info) {
  if (!info) return E_POINTER_;
  return S_FALSE_;  // no master clock to enumerate
}
int TRT_GUEST_ABI core_get_master_clock(DmObj*, void* guid, void** out) {
  if (guid) memset(guid, 0, 16);
  if (out) *out = nullptr;
  return score_unsupported("IDirectMusic8::GetMasterClock");
}
int TRT_GUEST_ABI core_set_master_clock(DmObj*, const void*) {
  return score_unsupported("IDirectMusic8::SetMasterClock");
}
int TRT_GUEST_ABI core_activate(DmObj*, int /*active*/) {
  // No ports exist to activate/deactivate; that part is truthfully done.
  return S_OK_;
}
int TRT_GUEST_ABI core_get_default_port(DmObj*, void* guid) {
  if (!guid) return E_POINTER_;
  memset(guid, 0, 16);  // GUID_NULL: there is no default port
  return score_unsupported(
      "IDirectMusic8::GetDefaultPort (no default DirectMusic port)");
}
int TRT_GUEST_ABI core_set_direct_sound(DmObj*, void*, void*) {
  return score_unsupported("IDirectMusic8::SetDirectSound");
}
int TRT_GUEST_ABI core_set_external_master_clock(DmObj*, void*) {
  return score_unsupported("IDirectMusic8::SetExternalMasterClock");
}

const void* const k_core_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release, (const void*)&core_enum_port,
    (const void*)&core_create_music_buffer, (const void*)&core_create_port,
    (const void*)&core_enum_master_clock,
    (const void*)&core_get_master_clock,
    (const void*)&core_set_master_clock, (const void*)&core_activate,
    (const void*)&core_get_default_port,
    (const void*)&core_set_direct_sound,
    (const void*)&core_set_external_master_clock,
};

// ---- IDirectMusicPerformance8 ----
int TRT_GUEST_ABI perf_init(DmObj* self, void** pp_directmusic,
                            void** pp_directsound, void* /*hwnd*/) {
  if (self->initialized) {
    log_line("trt: DirectMusic IDirectMusicPerformance8::Init called "
             "twice -> E_FAIL");
    return E_FAIL_;
  }
  // Init itself only binds a core object; it does not claim playback.
  // The core truthfully enumerates zero ports.
  DmObj* core = new_obj(Kind::Core, k_core_vtbl);
  if (pp_directmusic && *pp_directmusic) {
    // Caller supplied its own core object; keep it, drop ours. We do
    // not take ownership of the caller's pointer.
    com_release(core);
    core = nullptr;
  } else if (pp_directmusic) {
    *pp_directmusic = core;  // caller owns this reference
    core->ref.fetch_add(1);  // performance holds its own
  }
  self->core = core;
  if (pp_directsound && !*pp_directsound) *pp_directsound = nullptr;
  self->initialized = true;
  return S_OK_;
}
int TRT_GUEST_ABI perf_play_segment(DmObj*, void* segment, u32, i64,
                                    void** pp_state) {
  if (pp_state) *pp_state = nullptr;
  if (!segment) return E_INVALIDARG_;
  return score_unsupported("IDirectMusicPerformance8::PlaySegment");
}
int TRT_GUEST_ABI perf_stop(DmObj*, void*, void*, i64, u32) {
  return S_OK_;  // nothing is playing; stopping nothing is done
}
int TRT_GUEST_ABI perf_get_segment_state(DmObj*, void** out, i64) {
  if (out) *out = nullptr;
  return score_unsupported("IDirectMusicPerformance8::GetSegmentState");
}
int TRT_GUEST_ABI perf_set_prepare_time(DmObj* self, u32 ms) {
  self->prepare_ms = ms;
  return S_OK_;
}
int TRT_GUEST_ABI perf_get_prepare_time(DmObj* self, u32* ms) {
  if (!ms) return E_POINTER_;
  *ms = self->prepare_ms;
  return S_OK_;
}
int TRT_GUEST_ABI perf_set_bumper_length(DmObj* self, u32 ms) {
  self->bumper_ms = ms;
  return S_OK_;
}
int TRT_GUEST_ABI perf_get_bumper_length(DmObj* self, u32* ms) {
  if (!ms) return E_POINTER_;
  *ms = self->bumper_ms;
  return S_OK_;
}
int TRT_GUEST_ABI perf_send_pmsg(DmObj*, void*) {
  return score_unsupported("IDirectMusicPerformance8::SendPMsg");
}
int TRT_GUEST_ABI perf_music_to_reference(DmObj*, i64, i64* out) {
  if (out) *out = 0;
  return score_unsupported(
      "IDirectMusicPerformance8::MusicToReferenceTime");
}
int TRT_GUEST_ABI perf_reference_to_music(DmObj*, i64, i64* out) {
  if (out) *out = 0;
  return score_unsupported(
      "IDirectMusicPerformance8::ReferenceToMusicTime");
}
int TRT_GUEST_ABI perf_is_playing(DmObj*, void*, void*) {
  return S_FALSE_;  // truthful: no segment is playing
}
int TRT_GUEST_ABI perf_get_time(DmObj*, i64* reference, i64* music) {
  // Reference time is real (monotonic, 100ns units). Music time never
  // advances because nothing plays; reporting 0 with S_OK would fake a
  // running performance clock, so a music-time request fails named.
  if (reference) *reference = (i64)(trt_GetTickCount64() * 10000ull);
  if (music) {
    *music = 0;
    return score_unsupported(
        "IDirectMusicPerformance8::GetTime (music time; nothing plays)");
  }
  return reference ? S_OK_ : E_INVALIDARG_;
}
int TRT_GUEST_ABI perf_alloc_pmsg(DmObj*, u32, void** out) {
  if (out) *out = nullptr;
  return score_unsupported("IDirectMusicPerformance8::AllocPMsg");
}
int TRT_GUEST_ABI perf_free_pmsg(DmObj*, void*) {
  return score_unsupported("IDirectMusicPerformance8::FreePMsg");
}
int TRT_GUEST_ABI perf_get_graph(DmObj*, void** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;  // no graph was ever set
  return S_OK_;
}
int TRT_GUEST_ABI perf_set_graph(DmObj*, void* graph) {
  if (!graph) return S_OK_;  // clearing an unset graph
  return score_unsupported("IDirectMusicPerformance8::SetGraph");
}
int TRT_GUEST_ABI perf_set_notification_handle(DmObj* self, void* handle,
                                               i64) {
  self->notification_handle = handle;
  return S_OK_;  // stored; no notifications fire (nothing plays)
}
int TRT_GUEST_ABI perf_get_notification_pmsg(DmObj*, void** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  return S_FALSE_;  // none pending, truthfully
}
int TRT_GUEST_ABI perf_add_notification_type(DmObj*, const void*) {
  return S_OK_;  // accepted; none will fire (nothing plays)
}
int TRT_GUEST_ABI perf_remove_notification_type(DmObj*, const void*) {
  return S_OK_;
}
int TRT_GUEST_ABI perf_add_port(DmObj*, void* port) {
  return score_unsupported(
      port ? "IDirectMusicPerformance8::AddPort"
           : "IDirectMusicPerformance8::AddPort (default port; none "
             "exists here)");
}
int TRT_GUEST_ABI perf_remove_port(DmObj*, void*) {
  return S_OK_;  // no port was ever added
}
int TRT_GUEST_ABI perf_assign_pchannel_block(DmObj*, u32, void*, u32) {
  return score_unsupported(
      "IDirectMusicPerformance8::AssignPChannelBlock");
}
int TRT_GUEST_ABI perf_assign_pchannel(DmObj*, u32, void*, u32, u32) {
  return score_unsupported("IDirectMusicPerformance8::AssignPChannel");
}
int TRT_GUEST_ABI perf_pchannel_info(DmObj*, u32, void** port, u32* group,
                                     u32* channel) {
  if (port) *port = nullptr;
  if (group) *group = 0;
  if (channel) *channel = 0;
  return score_unsupported("IDirectMusicPerformance8::PChannelInfo");
}
int TRT_GUEST_ABI perf_download_instrument(DmObj*, void*, u32, void** out,
                                           void*, u32, void**, void*,
                                           void*) {
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusicPerformance8::DownloadInstrument (no DLS synth)");
}
int TRT_GUEST_ABI perf_invalidate(DmObj*, i64, u32) {
  return S_OK_;  // nothing queued to invalidate
}
int TRT_GUEST_ABI perf_get_param(DmObj*, const void*, u32, u32, i64, i64*,
                                 void*) {
  return score_unsupported("IDirectMusicPerformance8::GetParam");
}
int TRT_GUEST_ABI perf_set_param(DmObj*, const void*, u32, u32, i64, void*) {
  return score_unsupported("IDirectMusicPerformance8::SetParam");
}
int TRT_GUEST_ABI perf_get_global_param(DmObj*, const void*, void*, u32) {
  return score_unsupported("IDirectMusicPerformance8::GetGlobalParam");
}
int TRT_GUEST_ABI perf_set_global_param(DmObj*, const void*, void*, u32) {
  return score_unsupported("IDirectMusicPerformance8::SetGlobalParam");
}
int TRT_GUEST_ABI perf_get_latency_time(DmObj*, i64* out) {
  if (out) *out = 0;
  return score_unsupported("IDirectMusicPerformance8::GetLatencyTime");
}
int TRT_GUEST_ABI perf_get_queue_time(DmObj*, i64* out) {
  if (out) *out = 0;
  return score_unsupported("IDirectMusicPerformance8::GetQueueTime");
}
int TRT_GUEST_ABI perf_adjust_time(DmObj*, i64) {
  return score_unsupported("IDirectMusicPerformance8::AdjustTime");
}
int TRT_GUEST_ABI perf_close_down(DmObj* self) {
  if (self->core) {
    com_release(self->core);
    self->core = nullptr;
  }
  self->initialized = false;
  return S_OK_;
}
int TRT_GUEST_ABI perf_get_resolved_time(DmObj*, i64, i64* out, u32) {
  if (out) *out = 0;
  return score_unsupported("IDirectMusicPerformance8::GetResolvedTime");
}
int TRT_GUEST_ABI perf_midi_to_music(DmObj*, u8, void*, u8, i32, i64* out) {
  if (out) *out = 0;
  return score_unsupported("IDirectMusicPerformance8::MIDIToMusic");
}
int TRT_GUEST_ABI perf_music_to_midi(DmObj*, i64, void*, u8*, i32*) {
  return score_unsupported("IDirectMusicPerformance8::MusicToMIDI");
}
int TRT_GUEST_ABI perf_time_to_rhythm(DmObj*, i64, void*, u16*, u8*, u16*,
                                      u16*) {
  return score_unsupported("IDirectMusicPerformance8::TimeToRhythm");
}
int TRT_GUEST_ABI perf_rhythm_to_time(DmObj*, u16, u8, u16, u16, void*,
                                      i64* out) {
  if (out) *out = 0;
  return score_unsupported("IDirectMusicPerformance8::RhythmToTime");
}
int TRT_GUEST_ABI perf_init_audio(DmObj* self, void** pp_directmusic,
                                  void** pp_directsound, void* hwnd,
                                  u32 default_path_type, u32, u32, void*) {
  if (default_path_type != 0) {
    // A default audiopath needs a synth port; none exists. Fail named
    // before claiming initialization, outs nulled where we own them.
    if (pp_directmusic && !*pp_directmusic) *pp_directmusic = nullptr;
    if (pp_directsound && !*pp_directsound) *pp_directsound = nullptr;
    return score_unsupported(
        "IDirectMusicPerformance8::InitAudio (default audiopath; no "
        "DirectMusic port/synth here)");
  }
  return perf_init(self, pp_directmusic, pp_directsound, hwnd);
}
int TRT_GUEST_ABI perf_play_segment_ex(DmObj*, void* source, const u16*,
                                       void*, u32, i64, void** pp_state,
                                       void*, void*) {
  if (pp_state) *pp_state = nullptr;
  if (!source) return E_INVALIDARG_;
  return score_unsupported("IDirectMusicPerformance8::PlaySegmentEx");
}
int TRT_GUEST_ABI perf_stop_ex(DmObj*, void*, i64, u32) {
  return S_OK_;  // nothing is playing
}
int TRT_GUEST_ABI perf_clone_pmsg(DmObj*, void*, void** out) {
  if (out) *out = nullptr;
  return score_unsupported("IDirectMusicPerformance8::ClonePMsg");
}
int TRT_GUEST_ABI perf_create_audio_path(DmObj*, void*, int, void** out) {
  if (out) *out = nullptr;
  return score_unsupported("IDirectMusicPerformance8::CreateAudioPath");
}
int TRT_GUEST_ABI perf_create_standard_audio_path(DmObj*, u32, u32, int,
                                                  void** out) {
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusicPerformance8::CreateStandardAudioPath");
}
int TRT_GUEST_ABI perf_set_default_audio_path(DmObj*, void* path) {
  if (!path) return S_OK_;  // clearing a default that never existed
  return score_unsupported(
      "IDirectMusicPerformance8::SetDefaultAudioPath");
}
int TRT_GUEST_ABI perf_get_default_audio_path(DmObj*, void** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;  // truthful: there is no default audiopath
  return score_unsupported(
      "IDirectMusicPerformance8::GetDefaultAudioPath (none exists)");
}
int TRT_GUEST_ABI perf_get_param_ex(DmObj*, const void*, u32, u32, u32, i64,
                                    i64*, void*) {
  return score_unsupported("IDirectMusicPerformance8::GetParamEx");
}

// Slot order: Wine dmusici.h IDirectMusicPerformance, then the
// IDirectMusicPerformance8 additions (InitAudio .. GetParamEx).
const void* const k_performance_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release, (const void*)&perf_init,
    (const void*)&perf_play_segment, (const void*)&perf_stop,
    (const void*)&perf_get_segment_state,
    (const void*)&perf_set_prepare_time,
    (const void*)&perf_get_prepare_time,
    (const void*)&perf_set_bumper_length,
    (const void*)&perf_get_bumper_length, (const void*)&perf_send_pmsg,
    (const void*)&perf_music_to_reference,
    (const void*)&perf_reference_to_music, (const void*)&perf_is_playing,
    (const void*)&perf_get_time, (const void*)&perf_alloc_pmsg,
    (const void*)&perf_free_pmsg, (const void*)&perf_get_graph,
    (const void*)&perf_set_graph,
    (const void*)&perf_set_notification_handle,
    (const void*)&perf_get_notification_pmsg,
    (const void*)&perf_add_notification_type,
    (const void*)&perf_remove_notification_type,
    (const void*)&perf_add_port, (const void*)&perf_remove_port,
    (const void*)&perf_assign_pchannel_block,
    (const void*)&perf_assign_pchannel, (const void*)&perf_pchannel_info,
    (const void*)&perf_download_instrument, (const void*)&perf_invalidate,
    (const void*)&perf_get_param, (const void*)&perf_set_param,
    (const void*)&perf_get_global_param,
    (const void*)&perf_set_global_param,
    (const void*)&perf_get_latency_time, (const void*)&perf_get_queue_time,
    (const void*)&perf_adjust_time, (const void*)&perf_close_down,
    (const void*)&perf_get_resolved_time, (const void*)&perf_midi_to_music,
    (const void*)&perf_music_to_midi, (const void*)&perf_time_to_rhythm,
    (const void*)&perf_rhythm_to_time, (const void*)&perf_init_audio,
    (const void*)&perf_play_segment_ex, (const void*)&perf_stop_ex,
    (const void*)&perf_clone_pmsg, (const void*)&perf_create_audio_path,
    (const void*)&perf_create_standard_audio_path,
    (const void*)&perf_set_default_audio_path,
    (const void*)&perf_get_default_audio_path,
    (const void*)&perf_get_param_ex,
};

// ---- IDirectMusicLoader8 ----
std::string wide_to_ascii(const u16* s, size_t cap = 128) {
  std::string out;
  if (!s) return out;
  for (size_t i = 0; i < cap && s[i]; ++i)
    out += s[i] < 128 ? (char)s[i] : '?';
  return out;
}
int TRT_GUEST_ABI loader_get_object(DmObj*, void* desc, const void*,
                                    void** out) {
  if (out) *out = nullptr;
  if (!desc) return E_INVALIDARG_;
  return score_unsupported(
      "IDirectMusicLoader8::GetObject (segment/style/band objects "
      "cannot be loaded; no DirectMusic parser)");
}
int TRT_GUEST_ABI loader_set_object(DmObj*, void*) {
  return score_unsupported("IDirectMusicLoader8::SetObject");
}
int TRT_GUEST_ABI loader_set_search_directory(DmObj* self, const void*,
                                              const u16* path, int) {
  if (!path) return E_INVALIDARG_;
  self->search_dir = wide_to_ascii(path, 512);
  return S_OK_;  // stored state; loads still fail named above
}
int TRT_GUEST_ABI loader_scan_directory(DmObj*, const void*, const u16*,
                                        const u16*) {
  return score_unsupported(
      "IDirectMusicLoader8::ScanDirectory (no DirectMusic object "
      "database)");
}
int TRT_GUEST_ABI loader_cache_object(DmObj*, void*) {
  return score_unsupported("IDirectMusicLoader8::CacheObject");
}
int TRT_GUEST_ABI loader_release_object(DmObj*, void*) {
  return score_unsupported("IDirectMusicLoader8::ReleaseObject");
}
int TRT_GUEST_ABI loader_clear_cache(DmObj*, const void*) {
  return S_OK_;  // cache is empty; clearing it is truthfully done
}
int TRT_GUEST_ABI loader_enable_cache(DmObj* self, const void*, int enable) {
  self->cache_enabled = enable != 0;
  return S_OK_;
}
int TRT_GUEST_ABI loader_enum_object(DmObj*, const void*, u32, void* desc) {
  if (!desc) return E_POINTER_;
  return S_FALSE_;  // no objects are known; enumeration is empty
}
int TRT_GUEST_ABI loader_collect_garbage(DmObj*) {
  return S_OK_;  // nothing cached to collect
}
int TRT_GUEST_ABI loader_release_object_by_unknown(DmObj*, void*) {
  return score_unsupported(
      "IDirectMusicLoader8::ReleaseObjectByUnknown");
}
int TRT_GUEST_ABI loader_load_object_from_file(DmObj*, const void*,
                                               const void*,
                                               const u16* path,
                                               void** out) {
  if (out) *out = nullptr;
  if (!path) return E_INVALIDARG_;
  static std::atomic<bool> logged{false};
  if (!logged.exchange(true)) {
    log_line("trt: DirectMusic score unsupported (silent): "
             "IDirectMusicLoader8::LoadObjectFromFile(" +
             wide_to_ascii(path) +
             ") -> E_NOTIMPL (no DirectMusic segment parser; the title "
             "runs silent)");
  }
  return E_NOTIMPL_;
}

const void* const k_loader_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release, (const void*)&loader_get_object,
    (const void*)&loader_set_object,
    (const void*)&loader_set_search_directory,
    (const void*)&loader_scan_directory, (const void*)&loader_cache_object,
    (const void*)&loader_release_object, (const void*)&loader_clear_cache,
    (const void*)&loader_enable_cache, (const void*)&loader_enum_object,
    (const void*)&loader_collect_garbage,
    (const void*)&loader_release_object_by_unknown,
    (const void*)&loader_load_object_from_file,
};

// ---- IDirectMusicComposer8 (== IDirectMusicComposer) ----
int TRT_GUEST_ABI composer_from_template(DmObj*, void*, void*, u16, void*,
                                         void** out) {
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusicComposer8::ComposeSegmentFromTemplate");
}
int TRT_GUEST_ABI composer_from_shape(DmObj*, void*, u16, u16, u16, int, int,
                                      void*, void** out) {
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusicComposer8::ComposeSegmentFromShape");
}
int TRT_GUEST_ABI composer_transition(DmObj*, void*, void*, i64, u16, u32,
                                      void*, void** out) {
  if (out) *out = nullptr;
  return score_unsupported("IDirectMusicComposer8::ComposeTransition");
}
int TRT_GUEST_ABI composer_auto_transition(DmObj*, void*, void*, u16, u32,
                                           void*, void** trans,
                                           void** to_state,
                                           void** trans_state) {
  if (trans) *trans = nullptr;
  if (to_state) *to_state = nullptr;
  if (trans_state) *trans_state = nullptr;
  return score_unsupported("IDirectMusicComposer8::AutoTransition");
}
int TRT_GUEST_ABI composer_template_from_shape(DmObj*, u16, u16, int, int,
                                               u16, void** out) {
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusicComposer8::ComposeTemplateFromShape");
}
int TRT_GUEST_ABI composer_change_chord_map(DmObj*, void*, int, void*) {
  return score_unsupported("IDirectMusicComposer8::ChangeChordMap");
}

const void* const k_composer_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release, (const void*)&composer_from_template,
    (const void*)&composer_from_shape, (const void*)&composer_transition,
    (const void*)&composer_auto_transition,
    (const void*)&composer_template_from_shape,
    (const void*)&composer_change_chord_map,
};

// ---- IClassFactory (DllGetClassObject) ----
int TRT_GUEST_ABI factory_create_instance(DmObj* self, void* outer,
                                          const void* iid, void** out) {
  if (outer) {
    if (out) *out = nullptr;
    return (int)0x80040110;  // CLASS_E_NOAGGREGATION
  }
  return create_for(self->factory_clsid, iid, out);
}
int TRT_GUEST_ABI factory_lock_server(DmObj*, int) { return S_OK_; }

const void* const k_classfactory_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release, (const void*)&factory_create_instance,
    (const void*)&factory_lock_server,
};

// ---- COM server exports (shared by the whole family) ----
bool is_known_clsid(const void* clsid) {
  if (guid_eq(clsid, k_clsid_directmusic) ||
      guid_eq(clsid, k_clsid_performance) ||
      guid_eq(clsid, k_clsid_loader) || guid_eq(clsid, k_clsid_composer))
    return true;
  for (named_class& cls : g_named_classes)
    if (guid_eq(clsid, cls.clsid)) return true;
  return false;
}

int TRT_GUEST_ABI dmusic_dll_get_class_object(const void* clsid,
                                              const void* iid, void** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  if (!is_known_clsid(clsid)) {
    log_line("trt: DirectMusic DllGetClassObject(unknown CLSID) -> "
             "REGDB_E_CLASSNOTREG");
    return REGDB_E_CLASSNOTREG_;
  }
  if (!guid_eq(iid, k_iid_iunknown) && !guid_eq(iid, k_iid_classfactory))
    return E_NOINTERFACE_;
  DmObj* o = new_obj(Kind::ClassFactory, k_classfactory_vtbl);
  memcpy(o->factory_clsid, clsid, 16);
  *out = o;
  return S_OK_;
}
int TRT_GUEST_ABI dmusic_dll_can_unload_now(void) {
  return S_FALSE_;  // never unload: truthful
}
int TRT_GUEST_ABI dmusic_dll_register_server(void) {
  return score_unsupported(
      "DirectMusic DllRegisterServer (classes registered in-process "
      "at boot)");
}
int TRT_GUEST_ABI dmusic_dll_unregister_server(void) {
  return score_unsupported("DirectMusic DllUnregisterServer");
}
int TRT_GUEST_ABI dmusic_dll_install(int, const u16*) {
  return score_unsupported("DirectMusic DllInstall");
}
// DirectMusicCreate (dmusic.dll pre-COM entry): creates the core object.
int TRT_GUEST_ABI dmusic_direct_music_create(const void* guid, void** out,
                                             void* /*outer*/) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  if (guid) {
    // A specific port GUID was requested; no port exists to bind.
    return score_unsupported(
        "DirectMusicCreate (specific port GUID; no DirectMusic port "
        "here)");
  }
  return create_for(k_clsid_directmusic, k_iid_directmusic, out);
}

}  // namespace

extern "C" {

int trt_dmusic_create(const void* clsid, const void* iid, void** out) {
  return create_for(clsid, iid, out);
}

int trt_bridge_register_dmusic(void) {
  static std::atomic<bool> done{false};
  if (done.exchange(true)) return 0;
  trt_ole_register_class(k_clsid_directmusic, &shell_factory,
                         (void*)k_clsid_directmusic);
  trt_ole_register_class(k_clsid_performance, &shell_factory,
                         (void*)k_clsid_performance);
  trt_ole_register_class(k_clsid_loader, &shell_factory,
                         (void*)k_clsid_loader);
  trt_ole_register_class(k_clsid_composer, &shell_factory,
                         (void*)k_clsid_composer);
  for (named_class& cls : g_named_classes)
    trt_ole_register_class(cls.clsid, &named_factory, &cls);

  static const trt_named_fn k_server_fns[] = {
      {"DllGetClassObject", (void*)&dmusic_dll_get_class_object},
      {"DllCanUnloadNow", (void*)&dmusic_dll_can_unload_now,
       TRT_IMPL_NAMED_SILENT},
      {"DllRegisterServer", (void*)&dmusic_dll_register_server,
       TRT_IMPL_NAMED_SILENT},
      {"DllUnregisterServer", (void*)&dmusic_dll_unregister_server,
       TRT_IMPL_NAMED_SILENT},
      {"DllInstall", (void*)&dmusic_dll_install, TRT_IMPL_NAMED_SILENT},
  };
  static const trt_named_fn k_dmusic_fns[] = {
      {"DllGetClassObject", (void*)&dmusic_dll_get_class_object},
      {"DllCanUnloadNow", (void*)&dmusic_dll_can_unload_now,
       TRT_IMPL_NAMED_SILENT},
      {"DllRegisterServer", (void*)&dmusic_dll_register_server,
       TRT_IMPL_NAMED_SILENT},
      {"DllUnregisterServer", (void*)&dmusic_dll_unregister_server,
       TRT_IMPL_NAMED_SILENT},
      {"DllInstall", (void*)&dmusic_dll_install, TRT_IMPL_NAMED_SILENT},
      {"DirectMusicCreate", (void*)&dmusic_direct_music_create},
  };
  const int n_server = (int)(sizeof(k_server_fns) / sizeof(k_server_fns[0]));
  const int n_dmusic = (int)(sizeof(k_dmusic_fns) / sizeof(k_dmusic_fns[0]));
  trt_module_register("dmusic.dll", TRT_ROUTE_BUILTIN, k_dmusic_fns,
                      n_dmusic);
  static const char* const k_family[] = {
      "dmsynth.dll", "dmloader.dll", "dmime.dll",  "dmstyle.dll",
      "dmband.dll",  "dmcompos.dll", "dmusic32.dll", "dmscript.dll",
  };
  for (const char* m : k_family)
    trt_module_register(m, TRT_ROUTE_BUILTIN, k_server_fns, n_server);
  return 0;
}

}  // extern "C"

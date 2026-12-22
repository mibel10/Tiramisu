// tiramisu/src/trt/bridge_dmusic.cpp
// DirectMusic family bridge: dmusic.dll / dmsynth.dll / dmloader.dll /
// dmime.dll / dmstyle.dll / dmband.dll / dmcompos.dll / dmusic32.dll /
// dmscript.dll.
//
// Slice 1 (R6) was an honest shell: truthful CoCreate/QI for
// Performance8/Loader8/Composer8/IDirectMusic8, every playback/load call
// a named E_NOTIMPL because no synthesizer existed.
//
// Slice 2 (this file) adds the real core a score title needs:
//   * IDirectMusicLoader8 GetObject/LoadObjectFromFile for
//     CLSID_DirectMusicSegment (Standard MIDI File type 0/1, incl. RMID
//     wrapper) and CLSID_DirectMusicCollection (RIFF DLS), from the VFS
//     (search directory + filename) or from memory (DMUS_OBJ_MEMORY).
//     Loader cache / EnumObject / ScanDirectory / SetObject are real.
//   * IDirectMusicSegment8 over the parsed SMF: length/start/loop
//     points/repeats/resolution in music time (768 PPQ), Clone,
//     SetParam GUID_StandardMIDIFile / GUID_Download / GUID_Unload,
//     Download/Unload against a performance.
//   * IDirectMusicCollection / IDirectMusicInstrument over the parsed
//     DLS: instruments, regions (key/velocity ranges), wave pool,
//     wsmp unity note/fine tune/attenuation/loops, art1/art2 EG1
//     articulation (attack/decay/sustain/release), pan.
//   * A software synth: segment events are rendered through the
//     downloaded DLS instruments (sample playback with pitch ratio,
//     loop wrap, EG1 envelope, velocity/channel volume/expression/pan,
//     pitch bend + RPN bend range, sustain pedal) to 44.1kHz stereo
//     PCM and streamed in ~100ms chunks to the host voice sink
//     (trt_audio_submit_voice, legacy hook fallback) from a playback
//     thread, so Stop/IsPlaying/GetTime/GetSeek track real wall time
//     and the real tempo map. Master tempo/volume global params scale
//     the render. One truthful software-synth port is enumerated
//     (EnumPort/GetDefaultPort/CreatePort, caps match the renderer:
//     DLS, 1 channel group, 64 voices, 2 audio channels, no effects).
//   * InitAudio/CreateStandardAudioPath for the dynamic mono/stereo
//     audiopaths (volume real); reverb/3D paths fail named.
//
// What is still NOT here, and fails named, never fake success: there is
// no General MIDI sample set in this runtime, so a segment whose
// programs have no downloaded/loaded DLS instrument fails PlaySegment
// named (patch listed) instead of playing silent. Style/band/script/
// song composition, authored DirectMusic segment RIFF (DMSG), wave
// tracks, audiopath effects, IStream loading, and the composer remain
// named failures; those CLSIDs keep REGDB_E_CLASSNOTREG. The winmm
// MIDI device still discards messages (bridge_winmm.cpp) and is not
// used here.
//
// GUIDs and vtable slot order are from Wine's dmusici.h / dmusicc.h /
// dxguid, verified 2026-12-22; none are guessed.
#include "bridge_audio.h"
#include "bridge_dmusic.h"
#include "bridge_ole.h"
#include "thunk.h"
#include "trt.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <stdio.h>
#include <string.h>

extern "C" {
// Monotonic millisecond clock (bridge_kernel32.cpp), for GetTime.
u64 TRT_STDCALL trt_GetTickCount64(void);
int trt_vfs_resolve_utf16_rw(const u16* guest_path, int for_write, char* out,
                             size_t out_cap);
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

// Named failure for anything that would need a real synth/parser piece
// this slice does not have. Log-once per call site name so a title
// polling in a loop does not flood the log.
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
    log_line(std::string("trt: DirectMusic unsupported (silent): ") + what +
             " -> E_NOTIMPL (the title runs silent for this piece)");
  }
  return E_NOTIMPL_;
}

// ---- GUIDs (memory byte order), Wine dmusici.h / dmusicc.h / dxguid ----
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
constexpr u8 k_iid_persist_stream[16] =
    GUID_BYTES(0x00000109, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00,
               0x00, 0x46);

// CLSIDs with a real object.
constexpr u8 k_clsid_directmusic[16] =
    GUID_BYTES(0x636B9F10, 0x0C7D, 0x11D1, 0x95, 0xB2, 0x00, 0x20, 0xAF, 0xDC,
               0x74, 0x21);
constexpr u8 k_clsid_performance[16] = DM_GUID(0xD2AC2881);
constexpr u8 k_clsid_segment[16] = DM_GUID(0xD2AC2882);
constexpr u8 k_clsid_composer[16] = DM_GUID(0xD2AC2890);
constexpr u8 k_clsid_loader[16] = DM_GUID(0xD2AC2892);
constexpr u8 k_clsid_collection[16] =
    GUID_BYTES(0x480FF4B0, 0x28B2, 0x11D1, 0xBE, 0xF7, 0x00, 0xC0, 0x4F, 0xBF,
               0x8F, 0xEF);

// IIDs the objects answer to.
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
constexpr u8 k_iid_segment[16] =
    GUID_BYTES(0xF96029A2, 0x4282, 0x11D2, 0x87, 0x17, 0x00, 0x60, 0x08, 0x93,
               0xB1, 0xBD);
constexpr u8 k_iid_segment2[16] =
    GUID_BYTES(0xD38894D1, 0xC052, 0x11D2, 0x87, 0x2F, 0x00, 0x60, 0x08, 0x93,
               0xB1, 0xBD);
constexpr u8 k_iid_segment8[16] =
    GUID_BYTES(0xC6784488, 0x41A3, 0x418F, 0xAA, 0x15, 0xB3, 0x50, 0x93, 0xBA,
               0x42, 0xD4);
constexpr u8 k_iid_segment_state[16] =
    GUID_BYTES(0xA3AFDCC7, 0xD3EE, 0x11D1, 0xBC, 0x8D, 0x00, 0xA0, 0xC9, 0x22,
               0xE6, 0xEB);
constexpr u8 k_iid_segment_state8[16] =
    GUID_BYTES(0xA50E4730, 0x0AE4, 0x48A7, 0x98, 0x39, 0xBC, 0x04, 0xBF, 0xE0,
               0x77, 0x72);
constexpr u8 k_iid_collection[16] = DM_GUID(0xD2AC287C);
constexpr u8 k_iid_instrument[16] = DM_GUID(0xD2AC287D);
constexpr u8 k_iid_downloaded_instrument[16] = DM_GUID(0xD2AC287E);
constexpr u8 k_iid_port[16] =
    GUID_BYTES(0x08F2D8C9, 0x37C2, 0x11D2, 0xB9, 0xF9, 0x00, 0x00, 0xF8, 0x75,
               0xAC, 0x12);
constexpr u8 k_iid_object[16] = DM_GUID(0xD2AC28B5);
constexpr u8 k_iid_audiopath[16] =
    GUID_BYTES(0xC87631F5, 0x23BE, 0x4986, 0x88, 0x36, 0x05, 0x83, 0x2F, 0xCC,
               0x48, 0xF9);

// Parameter / well-known GUIDs.
constexpr u8 k_guid_standard_midi[16] =
    GUID_BYTES(0x06621075, 0xE92E, 0x11D1, 0xA8, 0xC5, 0x00, 0xC0, 0x4F, 0xA3,
               0x72, 0x6E);
constexpr u8 k_guid_download[16] = DM_GUID(0xD2AC28A7);
constexpr u8 k_guid_unload[16] = DM_GUID(0xD2AC28A8);
constexpr u8 k_guid_perf_master_tempo[16] = DM_GUID(0xD2AC28B0);
constexpr u8 k_guid_perf_master_volume[16] = DM_GUID(0xD2AC28B1);
constexpr u8 k_guid_perf_auto_download[16] =
    GUID_BYTES(0xFB09565B, 0x3631, 0x11D2, 0xBC, 0xB8, 0x00, 0xA0, 0xC9, 0x22,
               0xE6, 0xEB);
// GUID_Synth_Default: the one software-synth port this runtime has.
constexpr u8 k_guid_synth_default[16] =
    GUID_BYTES(0x26BB9432, 0x45FE, 0x48D3, 0xA3, 0x75, 0x24, 0x72, 0xC5, 0xE3,
               0xE7, 0x86);

bool guid_eq(const void* a, const u8* b) {
  return a && memcmp(a, b, 16) == 0;
}
bool guid_is_null(const void* a) {
  if (!a) return true;
  const u8* p = (const u8*)a;
  for (int i = 0; i < 16; ++i)
    if (p[i]) return false;
  return true;
}

// DirectMusic classes with no object here: named REGDB_E_CLASSNOTREG so
// the failure is countable instead of a bare-GUID ole miss.
struct named_class {
  const char* name;
  u8 clsid[16];
  std::atomic<bool> logged{false};
};
named_class g_named_classes[] = {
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
    {"DirectMusicSynth",
     GUID_BYTES(0x58C2B4D0, 0x46E7, 0x11D1, 0x89, 0xAC, 0x00, 0xA0, 0xC9,
                0x05, 0x41, 0x29)},
};

int named_class_fail(named_class* cls, void** out) {
  if (out) *out = nullptr;
  if (cls && !cls->logged.exchange(true)) {
    log_line(std::string("trt: DirectMusic CoCreateInstance(CLSID_") +
             cls->name +
             ") -> REGDB_E_CLASSNOTREG (style/band/script/song "
             "composition unsupported (silent); SMF segments through a "
             "DLS collection do play)");
  }
  return REGDB_E_CLASSNOTREG_;
}

std::string wide_to_ascii(const u16* s, size_t cap = 512) {
  std::string out;
  if (!s) return out;
  for (size_t i = 0; i < cap && s[i]; ++i)
    out += s[i] < 128 ? (char)s[i] : '?';
  return out;
}
void ascii_to_wide(const std::string& s, u16* dst, size_t cap) {
  if (!dst || !cap) return;
  size_t n = std::min(s.size(), cap - 1);
  for (size_t i = 0; i < n; ++i) dst[i] = (u16)(u8)s[i];
  dst[n] = 0;
}
std::string lower_str(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  return s;
}

// ---- Parsed data: SMF segment + DLS collection ----
constexpr u32 k_sample_rate = 44100;
constexpr i32 k_music_ppq = 768;  // DMUS_PPQ

struct SmfEvent {
  u32 tick = 0;
  u8 status = 0;  // 0x80..0xE0 channel message, 0xFF tempo (tempo_us)
  u8 d1 = 0, d2 = 0;
  u32 tempo_us = 0;
};
struct SmfData {
  u16 format = 0;
  u16 ppq = 480;
  std::vector<SmfEvent> events;  // sorted by tick
  u32 length_ticks = 0;
  std::vector<std::pair<u32, u32>> tempo_map;  // (tick, usec/quarter)
  bool has_notes = false;
  double tick_to_sec(u32 tick, double tempo_scale) const {
    double sec = 0;
    u32 prev_tick = 0;
    u32 us = 500000;
    for (auto& tp : tempo_map) {
      if (tp.first >= tick) break;
      sec += (double)(tp.first - prev_tick) * (double)us / 1e6 / ppq;
      prev_tick = tp.first;
      us = tp.second;
    }
    sec += (double)(tick - prev_tick) * (double)us / 1e6 / ppq;
    return sec / tempo_scale;
  }
  u32 tempo_us_at(u32 tick) const {
    u32 us = 500000;
    for (auto& tp : tempo_map) {
      if (tp.first > tick) break;
      us = tp.second;
    }
    return us;
  }
};

struct DlsWave {
  u32 rate = 22050;
  u32 channels = 1;
  std::vector<float> samples;  // interleaved, -1..1
  u32 frames() const {
    return channels ? (u32)(samples.size() / channels) : 0;
  }
};
struct DlsRegion {
  u8 key_lo = 0, key_hi = 127, vel_lo = 0, vel_hi = 127;
  u32 wave_index = 0;
  u16 unity_note = 60;
  i16 fine_cents = 0;
  float attenuation_gain = 1.0f;
  bool loop_on = false;
  u32 loop_start = 0, loop_length = 0;  // frames
  float eg_attack = 0.001f, eg_decay = 0.001f, eg_sustain = 1.0f;
  float eg_release = 0.05f;
  float pan = 0.0f;  // -1..1
};
struct CollectionData;
struct DlsInstrument {
  u32 bank = 0;     // (msb<<7)|lsb, plus 0x8000 drum flag bit
  u32 program = 0;  // patch; for drums, the drum note
  std::string name;
  std::vector<DlsRegion> regions;
  std::shared_ptr<CollectionData> owner;  // wave pool
  u32 patch_key() const { return (bank << 8) | (program & 0xFF); }
};
struct CollectionData {
  std::vector<DlsWave> waves;
  std::vector<std::shared_ptr<DlsInstrument>> instruments;
  std::string name;
};

struct Reader {
  const u8* p;
  size_t n;
  bool ok(size_t off, size_t len) const { return off + len <= n; }
  u16 u16le(size_t off) const { return (u16)(p[off] | (p[off + 1] << 8)); }
  u32 u32le(size_t off) const {
    return (u32)p[off] | ((u32)p[off + 1] << 8) | ((u32)p[off + 2] << 16) |
           ((u32)p[off + 3] << 24);
  }
  i32 i32le(size_t off) const { return (i32)u32le(off); }
  bool fourcc(size_t off, const char* s) const {
    return ok(off, 4) && memcmp(p + off, s, 4) == 0;
  }
};

// ---- SMF parser (type 0/1, PPQ division, RMID wrapper) ----
bool parse_smf(const u8* data, size_t size, SmfData* out, std::string* err) {
  Reader r{data, size};
  size_t base = 0;
  if (r.fourcc(0, "RIFF") && r.fourcc(8, "RMID")) {
    size_t off = 12;
    bool found = false;
    while (r.ok(off, 8)) {
      u32 len = r.u32le(off + 4);
      if (r.fourcc(off, "data")) {
        base = off + 8;
        size = std::min(size, base + len);
        found = true;
        break;
      }
      off += 8 + len + (len & 1);
    }
    if (!found) {
      *err = "RMID without data chunk";
      return false;
    }
    r = Reader{data, size};
  }
  if (!r.fourcc(base, "MThd") || !r.ok(base, 14)) {
    *err = "not a Standard MIDI File (no MThd)";
    return false;
  }
  u32 hdr_len = ((u32)data[base + 4] << 24) | ((u32)data[base + 5] << 16) |
                ((u32)data[base + 6] << 8) | data[base + 7];
  if (hdr_len < 6 || !r.ok(base + 8, hdr_len)) {
    *err = "truncated MThd";
    return false;
  }
  auto be16 = [&](size_t o) { return (u16)((data[o] << 8) | data[o + 1]); };
  out->format = be16(base + 8);
  u16 ntracks = be16(base + 10);
  u16 division = be16(base + 12);
  if (out->format > 1) {
    *err = "SMF type 2 unsupported";
    return false;
  }
  if (division & 0x8000) {
    *err = "SMF SMPTE division unsupported";
    return false;
  }
  if (!division) {
    *err = "SMF zero PPQ division";
    return false;
  }
  out->ppq = division;
  size_t off = base + 8 + hdr_len;
  std::map<u32, u32> tempos;
  tempos[0] = 500000;
  auto read_vlq = [&](size_t* pos, size_t end, u32* val) {
    u32 v = 0;
    int nb = 0;
    while (true) {
      if (*pos >= end || nb >= 5) return false;
      u8 b = data[(*pos)++];
      v = (v << 7) | (b & 0x7F);
      ++nb;
      if (!(b & 0x80)) break;
    }
    *val = v;
    return true;
  };
  for (u16 t = 0; t < ntracks; ++t) {
    if (!r.fourcc(off, "MTrk") || !r.ok(off, 8)) {
      *err = "missing/truncated MTrk";
      return false;
    }
    u32 tlen = ((u32)data[off + 4] << 24) | ((u32)data[off + 5] << 16) |
               ((u32)data[off + 6] << 8) | data[off + 7];
    size_t pos = off + 8;
    if (pos + tlen > size) {
      *err = "truncated MTrk data";
      return false;
    }
    size_t end = pos + tlen;
    u32 tick = 0;
    u8 running = 0;
    bool done = false;
    while (pos < end && !done) {
      u32 delta = 0;
      if (!read_vlq(&pos, end, &delta)) {
        *err = "bad VLQ delta";
        return false;
      }
      tick += delta;
      if (pos >= end) break;
      u8 status = data[pos];
      if (status & 0x80) {
        ++pos;
        if (status < 0xF0) running = status;
      } else {
        status = running;
        if (!status) {
          *err = "running status with no prior status";
          return false;
        }
      }
      if (status == 0xFF) {
        if (pos >= end) break;
        u8 type = data[pos++];
        u32 len = 0;
        if (!read_vlq(&pos, end, &len) || pos + len > end) {
          *err = "truncated meta event";
          return false;
        }
        if (type == 0x51 && len == 3) {
          u32 us = ((u32)data[pos] << 16) | ((u32)data[pos + 1] << 8) |
                   data[pos + 2];
          if (us) tempos[tick] = us;
          SmfEvent e;
          e.tick = tick;
          e.status = 0xFF;
          e.tempo_us = us;
          out->events.push_back(e);
        } else if (type == 0x2F) {
          done = true;
        }
        pos += len;
        running = 0;
      } else if (status == 0xF0 || status == 0xF7) {
        u32 len = 0;
        if (!read_vlq(&pos, end, &len) || pos + len > end) {
          *err = "truncated sysex";
          return false;
        }
        pos += len;
        running = 0;
      } else if (status >= 0x80 && status < 0xF0) {
        int ndata = (status >= 0xC0 && status < 0xE0) ? 1 : 2;
        if (pos + (size_t)ndata > end) {
          *err = "truncated channel event";
          return false;
        }
        SmfEvent e;
        e.tick = tick;
        e.status = status;
        e.d1 = data[pos] & 0x7F;
        e.d2 = ndata > 1 ? (data[pos + 1] & 0x7F) : 0;
        pos += (size_t)ndata;
        out->events.push_back(e);
        if ((status & 0xF0) == 0x90 && e.d2) out->has_notes = true;
      } else {
        *err = "unsupported SMF status byte";
        return false;
      }
      out->length_ticks = std::max(out->length_ticks, tick);
    }
    off = end;
  }
  std::stable_sort(out->events.begin(), out->events.end(),
                   [](const SmfEvent& a, const SmfEvent& b) {
                     return a.tick < b.tick;
                   });
  for (auto& kv : tempos) out->tempo_map.push_back(kv);
  return true;
}

// ---- DLS parser (RIFF 'DLS ') ----
// Chunks handled: lins>ins (insh, lrgn>rgn (rgnh, wsmp, wlnk,
// lart/lar2>art1/art2), instrument lart, INFO INAM), wvpl>wave
// (fmt, data, wsmp), ptbl (validated). Unknown chunks skipped by size.
float timecents_to_sec(i32 tc) {
  if (tc <= -12000) return 0.001f;
  double s = std::pow(2.0, (double)tc / 1200.0);
  if (s < 0.001) s = 0.001;
  if (s > 10.0) s = 10.0;
  return (float)s;
}

void apply_articulation(const Reader& r, size_t off, size_t len,
                        DlsRegion* reg) {
  if (len < 8 || !r.ok(off, len)) return;
  u32 cb = r.u32le(off);
  u32 blocks = r.u32le(off + 4);
  size_t pos = off + cb;
  for (u32 i = 0; i < blocks; ++i) {
    if (!r.ok(pos, 12) || pos + 12 > off + len) break;
    u16 source = r.u16le(pos);
    u16 dest = r.u16le(pos + 4);
    i32 scale = r.i32le(pos + 8);
    pos += 12;
    if (source != 0) continue;  // only static (source=none) connections
    switch (dest) {
      case 0x0206: reg->eg_attack = timecents_to_sec(scale); break;
      case 0x0207: reg->eg_decay = timecents_to_sec(scale); break;
      case 0x0209: reg->eg_release = timecents_to_sec(scale); break;
      case 0x020A:  // EG1 sustain, 0..1000 per mille
        reg->eg_sustain =
            std::max(0.0f, std::min(1.0f, (float)scale / 1000.0f));
        break;
      case 0x0004:  // pan, -500..500
        reg->pan = std::max(-1.0f, std::min(1.0f, (float)scale / 500.0f));
        break;
      default: break;  // LFO/filter/EG2 destinations: not rendered
    }
  }
}

void apply_wsmp(const Reader& r, size_t off, size_t len, DlsRegion* reg) {
  if (len < 20 || !r.ok(off, len)) return;
  u32 cb = r.u32le(off);
  reg->unity_note = r.u16le(off + 4);
  reg->fine_cents = (i16)r.u16le(off + 6);
  i32 attenuation = r.i32le(off + 8);  // centibels, negative attenuates
  if (attenuation < -9600) attenuation = -9600;
  if (attenuation > 600) attenuation = 600;
  reg->attenuation_gain = (float)std::pow(10.0, (double)attenuation / 2000.0);
  u32 loops = r.u32le(off + 16);
  size_t pos = off + cb;
  if (loops >= 1 && r.ok(pos, 16) && pos + 16 <= off + len) {
    u32 type = r.u32le(pos + 4);
    if (type == 0 || type == 1) {  // forward loop (1 = release loop)
      reg->loop_on = true;
      reg->loop_start = r.u32le(pos + 8);
      reg->loop_length = r.u32le(pos + 12);
    }
  }
}

struct Chunk {
  size_t off;
  size_t data;
  u32 len;
  char id[5];
};
template <typename F>
bool each_chunk(const Reader& r, size_t begin, size_t end, F&& fn) {
  size_t pos = begin;
  while (pos + 8 <= end && r.ok(pos, 8)) {
    Chunk c;
    c.off = pos;
    c.len = r.u32le(pos + 4);
    c.data = pos + 8;
    memcpy(c.id, r.p + pos, 4);
    c.id[4] = 0;
    if (c.data + c.len > end || c.data + c.len > r.n) return false;
    fn(c);
    pos = c.data + c.len + (c.len & 1);
  }
  return true;
}

bool chunk_is(const Reader& r, const Chunk& c, const char* type) {
  return !strcmp(c.id, type) ||
         (!strcmp(c.id, "LIST") && c.len >= 4 && r.fourcc(c.data, type));
}
bool parse_wave(const Reader& r, const Chunk& list, DlsWave* wave,
                DlsRegion* wave_wsmp, bool* has_wsmp) {
  bool have_fmt = false, have_data = false;
  u16 fmt_tag = 0, channels = 1, bits = 16;
  u32 rate = 22050;
  size_t data_off = 0;
  u32 data_len = 0;
  *has_wsmp = false;
  bool ok = each_chunk(r, list.data + 4, list.data + list.len,
                       [&](const Chunk& c) {
                         if (!strcmp(c.id, "fmt ") && c.len >= 16) {
                           fmt_tag = r.u16le(c.data);
                           channels = r.u16le(c.data + 2);
                           rate = r.u32le(c.data + 4);
                           bits = r.u16le(c.data + 14);
                           have_fmt = true;
                         } else if (!strcmp(c.id, "data")) {
                           data_off = c.data;
                           data_len = c.len;
                           have_data = true;
                         } else if (!strcmp(c.id, "wsmp")) {
                           apply_wsmp(r, c.data, c.len, wave_wsmp);
                           *has_wsmp = true;
                         }
                       });
  if (!ok || !have_fmt || !have_data) return false;
  if (fmt_tag != 1) return false;  // PCM only
  if (channels < 1 || channels > 2 || !rate) return false;
  if (bits != 8 && bits != 16 && bits != 24) return false;
  u32 frame_bytes = channels * (bits / 8);
  u32 frames = data_len / frame_bytes;
  wave->rate = rate;
  wave->channels = channels;
  wave->samples.resize((size_t)frames * channels);
  for (u32 i = 0; i < frames * channels; ++i) {
    size_t o = data_off + (size_t)i * (bits / 8);
    float v = 0;
    if (bits == 8) {
      v = ((float)r.p[o] - 128.0f) / 128.0f;
    } else if (bits == 16) {
      v = (float)(i16)r.u16le(o) / 32768.0f;
    } else {
      i32 s = (i32)(r.p[o] | (r.p[o + 1] << 8) | (r.p[o + 2] << 16));
      if (s & 0x800000) s -= 0x1000000;
      v = (float)s / 8388608.0f;
    }
    wave->samples[i] = v;
  }
  return frames > 0;
}

bool parse_dls(const u8* data, size_t size,
               std::shared_ptr<CollectionData>* out, std::string* err) {
  Reader r{data, size};
  if (!r.fourcc(0, "RIFF") || !r.fourcc(8, "DLS ")) {
    *err = "not a DLS collection (no RIFF DLS)";
    return false;
  }
  auto coll = std::make_shared<CollectionData>();
  std::vector<DlsRegion> wave_defaults;
  std::vector<char> wave_has_default;
  std::vector<u32> pool_offsets;
  bool have_wvpl = false;
  bool ok = each_chunk(r, 12, size, [&](const Chunk& c) {
    if (chunk_is(r, c, "wvpl")) {
      have_wvpl = true;
      each_chunk(r, c.data + 4, c.data + c.len, [&](const Chunk& w) {
        if (!strcmp(w.id, "LIST") && r.fourcc(w.data, "wave")) {
          DlsWave wave;
          DlsRegion def;
          bool has = false;
          if (parse_wave(r, w, &wave, &def, &has)) {
            coll->waves.push_back(std::move(wave));
            wave_defaults.push_back(def);
            wave_has_default.push_back(has ? 1 : 0);
          } else {
            // Keep index alignment with ptbl: an unusable wave becomes
            // an empty slot; regions pointing at it fail at play time.
            coll->waves.push_back(DlsWave());
            wave_defaults.push_back(DlsRegion());
            wave_has_default.push_back(0);
          }
        }
      });
    } else if (!strcmp(c.id, "ptbl") && c.len >= 8) {
      u32 cues = r.u32le(c.data + 4);
      for (u32 i = 0;
           i < cues && c.data + 8 + (size_t)i * 4 + 4 <= c.data + c.len; ++i)
        pool_offsets.push_back(r.u32le(c.data + 8 + (size_t)i * 4));
    } else if (chunk_is(r, c, "lins")) {
      each_chunk(r, c.data + 4, c.data + c.len, [&](const Chunk& ins) {
        if (strcmp(ins.id, "LIST") || !r.fourcc(ins.data, "ins ")) return;
        auto inst = std::make_shared<DlsInstrument>();
        inst->owner = coll;
        DlsRegion inst_art;
        bool have_inst_art = false;
        each_chunk(r, ins.data + 4, ins.data + ins.len,
                   [&](const Chunk& ic) {
                     if (!strcmp(ic.id, "insh") && ic.len >= 12) {
                       u32 bank = r.u32le(ic.data + 4);
                       u32 program = r.u32le(ic.data + 8);
                       bool drum = (bank & 0x80000000u) != 0;
                       u32 msb = (bank >> 8) & 0x7F;
                       u32 lsb = bank & 0x7F;
                       inst->bank = (msb << 7) | lsb | (drum ? 0x8000 : 0);
                       inst->program = program & 0x7F;
                     } else if (chunk_is(r, ic, "lrgn")) {
                       each_chunk(r, ic.data + 4, ic.data + ic.len,
                                  [&](const Chunk& rgn) {
                                    if (strcmp(rgn.id, "LIST") ||
                                        !r.fourcc(rgn.data, "rgn "))
                                      return;
                                    DlsRegion reg;
                                    each_chunk(
                                        r, rgn.data + 4, rgn.data + rgn.len,
                                        [&](const Chunk& rc) {
                                          if (!strcmp(rc.id, "rgnh") &&
                                              rc.len >= 14) {
                                            reg.key_lo = (u8)r.u16le(rc.data);
                                            reg.key_hi =
                                                (u8)r.u16le(rc.data + 2);
                                            reg.vel_lo =
                                                (u8)r.u16le(rc.data + 4);
                                            reg.vel_hi =
                                                (u8)r.u16le(rc.data + 6);
                                          } else if (!strcmp(rc.id, "wsmp")) {
                                            apply_wsmp(r, rc.data, rc.len,
                                                       &reg);
                                          } else if (!strcmp(rc.id, "wlnk") &&
                                                     rc.len >= 12) {
                                            reg.wave_index =
                                                r.u32le(rc.data + 8);
                                          } else if (chunk_is(r, rc, "lart") ||
                                                     chunk_is(r, rc, "lar2")) {
                                            each_chunk(
                                                r, rc.data + 4,
                                                rc.data + rc.len,
                                                [&](const Chunk& ac) {
                                                  if (!strcmp(ac.id, "art1") ||
                                                      !strcmp(ac.id, "art2"))
                                                    apply_articulation(
                                                        r, ac.data, ac.len,
                                                        &reg);
                                                });
                                          }
                                        });
                                    inst->regions.push_back(reg);
                                  });
                     } else if (chunk_is(r, ic, "lart") ||
                                chunk_is(r, ic, "lar2")) {
                       each_chunk(r, ic.data + 4, ic.data + ic.len,
                                  [&](const Chunk& ac) {
                                    if (!strcmp(ac.id, "art1") ||
                                        !strcmp(ac.id, "art2")) {
                                      apply_articulation(r, ac.data, ac.len,
                                                         &inst_art);
                                      have_inst_art = true;
                                    }
                                  });
                     } else if (chunk_is(r, ic, "INFO")) {
                       each_chunk(r, ic.data + 4, ic.data + ic.len,
                                  [&](const Chunk& nc) {
                                    if (!strcmp(nc.id, "INAM") && nc.len) {
                                      inst->name.assign(
                                          (const char*)r.p + nc.data,
                                          strnlen((const char*)r.p + nc.data,
                                                  nc.len));
                                    }
                                  });
                     }
                   });
        if (have_inst_art) {
          // Instrument articulation fills regions still at EG defaults.
          DlsRegion def;
          for (auto& reg : inst->regions) {
            if (reg.eg_attack == def.eg_attack &&
                reg.eg_decay == def.eg_decay &&
                reg.eg_sustain == def.eg_sustain &&
                reg.eg_release == def.eg_release) {
              reg.eg_attack = inst_art.eg_attack;
              reg.eg_decay = inst_art.eg_decay;
              reg.eg_sustain = inst_art.eg_sustain;
              reg.eg_release = inst_art.eg_release;
            }
          }
        }
        if (!inst->regions.empty()) coll->instruments.push_back(inst);
      });
    } else if (chunk_is(r, c, "INFO")) {
      each_chunk(r, c.data + 4, c.data + c.len, [&](const Chunk& nc) {
        if (!strcmp(nc.id, "INAM") && nc.len) {
          coll->name.assign((const char*)r.p + nc.data,
                            strnlen((const char*)r.p + nc.data, nc.len));
        }
      });
    }
  });
  if (!ok) {
    *err = "truncated DLS chunk";
    return false;
  }
  if (!have_wvpl || coll->waves.empty()) {
    *err = "DLS collection has no wave pool";
    return false;
  }
  if (coll->instruments.empty()) {
    *err = "DLS collection has no instruments";
    return false;
  }
  if (!pool_offsets.empty() && pool_offsets.size() != coll->waves.size()) {
    log_line("trt: DirectMusic DLS ptbl cue count differs from wave "
             "pool enumeration; using pool order");
  }
  for (auto& inst : coll->instruments) {
    for (auto& reg : inst->regions) {
      if (reg.wave_index < coll->waves.size() &&
          wave_has_default[reg.wave_index] && reg.unity_note == 60 &&
          !reg.loop_on) {
        const DlsRegion& d = wave_defaults[reg.wave_index];
        reg.unity_note = d.unity_note;
        reg.fine_cents = d.fine_cents;
        reg.loop_on = d.loop_on;
        reg.loop_start = d.loop_start;
        reg.loop_length = d.loop_length;
      }
    }
  }
  *out = coll;
  return true;
}

// ---- Software synth renderer ----
// Renders [start_tick, end_tick) through an instrument map
// (patch_key -> instrument) to stereo float PCM at k_sample_rate.
// False + named reason when a note needs an instrument that is not
// downloaded/loaded -- never silent success.
struct RenderOpts {
  double tempo_scale = 1.0;
  float master_gain = 1.0f;
  bool mono = false;
  bool exact_length = false;  // loop render: no release tail
};
struct Voice {
  const DlsWave* wave = nullptr;
  const DlsRegion* reg = nullptr;
  double pos = 0;
  double step = 1;
  float gain_l = 0, gain_r = 0;
  float env = 0;
  int stage = 0;  // 0 attack 1 decay 2 sustain 3 release 4 done
  float attack_inc = 0, decay_coef = 0, release_coef = 0;
  int channel = 0, note = 0;
  bool pedal_held = false;
  u64 age = 0;
};

bool render_segment(const SmfData& smf, u32 start_tick, u32 end_tick,
                    const std::map<u32, std::shared_ptr<DlsInstrument>>&
                        instruments,
                    const RenderOpts& opts, std::vector<float>* out_pcm,
                    std::string* err) {
  if (end_tick <= start_tick) end_tick = start_tick + 1;
  double start_sec = smf.tick_to_sec(start_tick, opts.tempo_scale);
  double end_sec = smf.tick_to_sec(end_tick, opts.tempo_scale);
  double dur = end_sec - start_sec;
  if (dur > 1800.0) {
    *err = "segment longer than 30 minutes unsupported";
    return false;
  }
  size_t total_frames = (size_t)std::llround(dur * k_sample_rate);
  size_t tail_frames = opts.exact_length ? 0 : k_sample_rate * 3;
  out_pcm->assign((total_frames + tail_frames) * 2, 0.0f);

  struct Chan {
    u32 bank_msb = 0, bank_lsb = 0, program = 0;
    float volume = 100.0f / 127.0f, expression = 1.0f, pan = 0.0f;
    float bend_semitones = 0;
    float bend_range = 2.0f;
    bool pedal = false;
    int rpn_msb = -1, rpn_lsb = -1;
  };
  Chan chans[16];
  std::vector<Voice> voices;
  u64 voice_age = 0;
  size_t ev_idx = 0;
  auto find_instrument = [&](int ch, int note)
      -> std::shared_ptr<DlsInstrument> {
    const Chan& c = chans[ch];
    if (ch == 9) {
      auto it = instruments.find((0x8000u << 8) | (u32)note);
      if (it != instruments.end()) return it->second;
      it = instruments.find((0x8000u << 8) | c.program);
      if (it != instruments.end()) return it->second;
      return nullptr;
    }
    u32 bank = (c.bank_msb << 7) | c.bank_lsb;
    auto it = instruments.find((bank << 8) | c.program);
    if (it != instruments.end()) return it->second;
    if (bank != 0) {
      it = instruments.find(c.program);
      if (it != instruments.end()) return it->second;
    }
    return nullptr;
  };

  size_t rendered = 0;
  for (size_t frame = 0; frame < total_frames + tail_frames; ++frame) {
    double now_sec = start_sec + (double)frame / k_sample_rate;
    while (ev_idx < smf.events.size()) {
      const SmfEvent& e = smf.events[ev_idx];
      if (e.tick >= end_tick) break;
      bool before_start = e.tick < start_tick;
      double ev_sec = smf.tick_to_sec(e.tick, opts.tempo_scale);
      if (!before_start && ev_sec > now_sec) break;
      ++ev_idx;
      if (e.status == 0xFF) continue;
      int ch = e.status & 0x0F;
      int kind = e.status & 0xF0;
      Chan& c = chans[ch];
      if (kind == 0xC0) {
        c.program = e.d1;
      } else if (kind == 0xB0) {
        switch (e.d1) {
          case 0: c.bank_msb = e.d2; break;
          case 32: c.bank_lsb = e.d2; break;
          case 7: c.volume = e.d2 / 127.0f; break;
          case 11: c.expression = e.d2 / 127.0f; break;
          case 10: c.pan = (e.d2 - 64) / 64.0f; break;
          case 64:
            c.pedal = e.d2 >= 64;
            if (!c.pedal)
              for (auto& v : voices)
                if (v.channel == ch && v.pedal_held) {
                  v.pedal_held = false;
                  if (v.stage < 3) v.stage = 3;
                }
            break;
          case 101: c.rpn_msb = e.d2; break;
          case 100: c.rpn_lsb = e.d2; break;
          case 6:
            if (c.rpn_msb == 0 && c.rpn_lsb == 0) c.bend_range = (float)e.d2;
            break;
          case 38:
            if (c.rpn_msb == 0 && c.rpn_lsb == 0)
              c.bend_range += e.d2 / 100.0f;
            break;
          case 121:
            c.volume = 100.0f / 127.0f;
            c.expression = 1.0f;
            c.pan = 0;
            c.bend_semitones = 0;
            c.pedal = false;
            break;
          case 123:
            for (auto& v : voices)
              if (v.channel == ch && v.stage < 3) v.stage = 3;
            break;
          default: break;
        }
      } else if (kind == 0xE0) {
        int bend = ((int)e.d2 << 7) | e.d1;
        c.bend_semitones = (bend - 8192) / 8192.0f * c.bend_range;
        for (auto& v : voices) {
          if (v.channel != ch || v.stage >= 4) continue;
          double semis = (double)v.note - v.reg->unity_note +
                         v.reg->fine_cents / 100.0 + c.bend_semitones;
          v.step = (double)v.wave->rate / k_sample_rate *
                   std::pow(2.0, semis / 12.0);
        }
      } else if (kind == 0x90 && e.d2 && !before_start &&
                 frame < total_frames) {
        auto inst = find_instrument(ch, e.d1);
        if (!inst) {
          char buf[160];
          snprintf(buf, sizeof(buf),
                   "no DLS instrument downloaded for channel %d bank %u "
                   "program %u (no GM set in this runtime)",
                   ch + 1, (c.bank_msb << 7) | c.bank_lsb, c.program);
          *err = buf;
          return false;
        }
        const DlsRegion* reg = nullptr;
        for (auto& rg : inst->regions) {
          if (e.d1 >= rg.key_lo && e.d1 <= rg.key_hi && e.d2 >= rg.vel_lo &&
              e.d2 <= rg.vel_hi) {
            reg = &rg;
            break;
          }
        }
        if (!reg || reg->wave_index >= inst->owner->waves.size() ||
            inst->owner->waves[reg->wave_index].frames() == 0) {
          char buf[160];
          snprintf(buf, sizeof(buf),
                   "DLS instrument bank %u program %u has no usable "
                   "region/wave for note %d velocity %d",
                   inst->bank, inst->program, e.d1, e.d2);
          *err = buf;
          return false;
        }
        if (voices.size() >= 64) {
          size_t oldest = 0;
          for (size_t i = 1; i < voices.size(); ++i)
            if (voices[i].age < voices[oldest].age) oldest = i;
          voices.erase(voices.begin() + (long)oldest);
        }
        Voice v;
        v.wave = &inst->owner->waves[reg->wave_index];
        v.reg = reg;
        v.channel = ch;
        v.note = e.d1;
        v.age = voice_age++;
        double semis = (double)e.d1 - reg->unity_note +
                       reg->fine_cents / 100.0 + c.bend_semitones;
        v.step = (double)v.wave->rate / k_sample_rate *
                 std::pow(2.0, semis / 12.0);
        float vel_gain = (e.d2 / 127.0f) * (e.d2 / 127.0f);
        float gain = vel_gain * c.volume * c.expression *
                     reg->attenuation_gain * opts.master_gain;
        float pan = std::max(-1.0f, std::min(1.0f, c.pan + reg->pan));
        float ang = (pan + 1.0f) * 0.7853981f;
        v.gain_l = gain * std::cos(ang);
        v.gain_r = gain * std::sin(ang);
        v.attack_inc = 1.0f / std::max(1.0f, reg->eg_attack * k_sample_rate);
        auto coef = [](float sec) {
          return (float)std::exp(-4.6 / std::max(1.0f, sec * k_sample_rate));
        };
        v.decay_coef = coef(reg->eg_decay);
        v.release_coef = coef(reg->eg_release);
        voices.push_back(v);
      } else if ((kind == 0x80 || (kind == 0x90 && !e.d2)) &&
                 !before_start) {
        for (auto& v : voices) {
          if (v.channel == ch && v.note == e.d1 && v.stage < 3) {
            if (c.pedal)
              v.pedal_held = true;
            else
              v.stage = 3;
          }
        }
      }
    }
    if (frame >= total_frames && voices.empty()) break;
    float mix_l = 0, mix_r = 0;
    for (size_t i = 0; i < voices.size();) {
      Voice& v = voices[i];
      switch (v.stage) {
        case 0:
          v.env += v.attack_inc;
          if (v.env >= 1.0f) {
            v.env = 1.0f;
            v.stage = 1;
          }
          break;
        case 1:
          v.env = v.reg->eg_sustain +
                  (v.env - v.reg->eg_sustain) * v.decay_coef;
          if (std::fabs(v.env - v.reg->eg_sustain) < 0.001f) v.stage = 2;
          break;
        case 2: v.env = v.reg->eg_sustain; break;
        case 3:
          v.env *= v.release_coef;
          if (v.env < 0.0005f) v.stage = 4;
          break;
        default: break;
      }
      if (v.stage >= 4) {
        voices.erase(voices.begin() + (long)i);
        continue;
      }
      const DlsWave& w = *v.wave;
      u32 wframes = w.frames();
      if (v.pos >= wframes) {
        voices.erase(voices.begin() + (long)i);
        continue;
      }
      size_t i0 = (size_t)v.pos;
      float frac = (float)(v.pos - (double)i0);
      float sl, sr;
      size_t i1 = std::min<size_t>(i0 + 1, wframes - 1);
      if (w.channels == 2) {
        float l0 = w.samples[i0 * 2], r0 = w.samples[i0 * 2 + 1];
        sl = l0 + (w.samples[i1 * 2] - l0) * frac;
        sr = r0 + (w.samples[i1 * 2 + 1] - r0) * frac;
      } else {
        float s0 = w.samples[i0];
        sl = sr = s0 + (w.samples[i1] - s0) * frac;
      }
      mix_l += sl * v.env * v.gain_l;
      mix_r += sr * v.env * v.gain_r;
      v.pos += v.step;
      if (v.reg->loop_on && v.reg->loop_length > 0) {
        double loop_end = (double)v.reg->loop_start + v.reg->loop_length;
        if (v.pos >= loop_end && loop_end <= wframes) {
          v.pos = v.reg->loop_start +
                  std::fmod(v.pos - v.reg->loop_start,
                            (double)v.reg->loop_length);
        }
      }
      ++i;
    }
    if (opts.mono) {
      float m = (mix_l + mix_r) * 0.5f;
      mix_l = mix_r = m;
    }
    (*out_pcm)[frame * 2] = mix_l;
    (*out_pcm)[frame * 2 + 1] = mix_r;
    rendered = frame + 1;
  }
  out_pcm->resize(rendered * 2);
  return true;
}

// PCM submission to the host sink; false when no sink is registered
// (playback would be silent, so callers fail named instead).
bool submit_pcm(u64 voice_id, const i16* pcm, u32 frames) {
  if (!frames) return true;
  if (trt_audio_submit_voice(voice_id, pcm, frames * 4, k_sample_rate, 2, 2,
                             0, 1.0f))
    return true;
  void (*legacy)(const void*, u32, u32, u32, u32, void*) = nullptr;
  void* user = nullptr;
  trt_audio_get_hooks(&legacy, &user);
  if (legacy) {
    legacy(pcm, frames * 4, k_sample_rate, 2, 2, user);
    return true;
  }
  return false;
}

// ---- COM objects ----
enum class Kind {
  Core,
  Performance,
  Loader,
  Composer,
  ClassFactory,
  Segment,
  SegmentState,
  Collection,
  Instrument,
  DownloadedInstrument,
  Port,
  AudioPath,
};

struct DmObj;
struct Iface {
  const void* const* vtbl;
  DmObj* owner;
};

// One playing instance; shared between the SegmentState object, the
// performance's playing list and the playback thread.
struct PlayState {
  std::shared_ptr<std::vector<i16>> pcm;
  std::shared_ptr<std::vector<i16>> loop_pcm;
  u32 repeats = 0;  // 0xFFFFFFFF = infinite
  u64 voice_id = 0;
  std::atomic<bool> stop{false};
  std::atomic<bool> finished{false};
  std::atomic<u64> frames_submitted{0};
  u64 start_ms = 0;
  i64 start_music = 0;
  double duration_sec = 0;
  double loop_duration_sec = 0;
  DmObj* segment = nullptr;
  DmObj* audiopath = nullptr;
  std::thread thread;
  double elapsed_sec() const {
    u64 now = trt_GetTickCount64();
    return now > start_ms ? (now - start_ms) / 1000.0 : 0;
  }
  bool playing() const { return !stop.load() && !finished.load(); }
};

struct DmObj {
  const void* const* vtbl;
  std::atomic<long> ref{1};
  Kind kind;
  Iface object_iface{nullptr, nullptr};
  Iface persist_iface{nullptr, nullptr};
  std::string desc_name;
  std::string desc_file;
  u8 desc_guid[16] = {};
  bool desc_guid_valid = false;
  // Performance.
  bool initialized = false;
  u32 prepare_ms = 0;
  u32 bumper_ms = 0;
  void* notification_handle = nullptr;
  DmObj* core = nullptr;
  DmObj* default_path = nullptr;
  std::map<u32, std::shared_ptr<DlsInstrument>> instruments;
  std::vector<std::shared_ptr<PlayState>> playing;
  std::recursive_mutex playing_mu;
  float master_tempo = 1.0f;
  i32 master_volume_cb = 0;
  bool auto_download = true;
  u64 init_ms = 0;
  // Loader.
  std::string search_dir;
  bool cache_enabled = true;
  // Segment.
  std::shared_ptr<SmfData> smf;
  i64 seg_length = 0;
  i64 seg_start_point = 0;
  i64 loop_start = 0, loop_end = 0;
  u32 repeats = 0;
  u32 resolution = 0;
  bool standard_midi = false;
  bool downloaded = false;
  // SegmentState.
  std::shared_ptr<PlayState> play;
  DmObj* state_segment = nullptr;
  // Collection / instrument.
  std::shared_ptr<CollectionData> collection;
  std::shared_ptr<DlsInstrument> instrument;
  // Port.
  u32 port_groups = 1;
  bool port_active = false;
  i32 channel_priority[16] = {};
  void* read_notify = nullptr;
  std::map<u32, std::shared_ptr<DlsInstrument>> port_instruments;
  // AudioPath.
  u32 path_type = 8;
  i32 path_volume_cb = 0;
  bool path_active = true;
  // ClassFactory.
  u8 factory_clsid[16] = {};
};

extern const void* const k_core_vtbl[];
extern const void* const k_performance_vtbl[];
extern const void* const k_loader_vtbl[];
extern const void* const k_composer_vtbl[];
extern const void* const k_classfactory_vtbl[];
extern const void* const k_segment_vtbl[];
extern const void* const k_segment_state_vtbl[];
extern const void* const k_collection_vtbl[];
extern const void* const k_instrument_vtbl[];
extern const void* const k_downloaded_vtbl[];
extern const void* const k_port_vtbl[];
extern const void* const k_audiopath_vtbl[];
extern const void* const k_object_vtbl[];
extern const void* const k_persist_vtbl[];

// Live-object registry: guest pointers handed back to us are validated
// here before any dereference, so a foreign/stale pointer fails named.
std::mutex g_registry_mu;
std::set<DmObj*> g_registry;
DmObj* new_obj(Kind kind, const void* const* vtbl) {
  DmObj* o = new DmObj();
  o->vtbl = vtbl;
  o->kind = kind;
  o->object_iface = Iface{k_object_vtbl, o};
  o->persist_iface = Iface{k_persist_vtbl, o};
  std::lock_guard<std::mutex> lock(g_registry_mu);
  g_registry.insert(o);
  return o;
}
DmObj* validate(void* p, Kind kind) {
  if (!p) return nullptr;
  std::lock_guard<std::mutex> lock(g_registry_mu);
  auto it = g_registry.find((DmObj*)p);
  if (it == g_registry.end() || (*it)->kind != kind) return nullptr;
  return *it;
}
DmObj* validate_any(void* p) {
  if (!p) return nullptr;
  std::lock_guard<std::mutex> lock(g_registry_mu);
  auto it = g_registry.find((DmObj*)p);
  if (it != g_registry.end()) return *it;
  for (DmObj* o : g_registry) {
    if (p == &o->object_iface || p == &o->persist_iface) return o;
  }
  return nullptr;
}

// Loader cache of loaded collections: band tracks on Windows resolve
// their DLS collection through the loader, so a collection the title
// loaded is available to segment Download/Play even when the title
// never calls DownloadInstrument explicitly.
std::mutex g_coll_cache_mu;
std::vector<std::weak_ptr<CollectionData>> g_coll_cache;
void cache_collection(const std::shared_ptr<CollectionData>& c) {
  std::lock_guard<std::mutex> lock(g_coll_cache_mu);
  for (auto& w : g_coll_cache)
    if (w.lock() == c) return;
  g_coll_cache.push_back(c);
}
void merge_cached_instruments(
    std::map<u32, std::shared_ptr<DlsInstrument>>* into) {
  std::lock_guard<std::mutex> lock(g_coll_cache_mu);
  for (auto& w : g_coll_cache) {
    auto c = w.lock();
    if (!c) continue;
    for (auto& inst : c->instruments) into->emplace(inst->patch_key(), inst);
  }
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
    case Kind::Segment:
      return guid_eq(iid, k_iid_segment) || guid_eq(iid, k_iid_segment2) ||
             guid_eq(iid, k_iid_segment8) || guid_eq(iid, k_iid_object) ||
             guid_eq(iid, k_iid_persist_stream);
    case Kind::SegmentState:
      return guid_eq(iid, k_iid_segment_state) ||
             guid_eq(iid, k_iid_segment_state8);
    case Kind::Collection:
      return guid_eq(iid, k_iid_collection) || guid_eq(iid, k_iid_object) ||
             guid_eq(iid, k_iid_persist_stream);
    case Kind::Instrument:
      return guid_eq(iid, k_iid_instrument);
    case Kind::DownloadedInstrument:
      return guid_eq(iid, k_iid_downloaded_instrument);
    case Kind::Port:
      return guid_eq(iid, k_iid_port);
    case Kind::AudioPath:
      return guid_eq(iid, k_iid_audiopath);
  }
  return false;
}

int TRT_GUEST_ABI com_qi(DmObj* self, const void* iid, void** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  if (!iid) return E_INVALIDARG_;
  if (!iid_supported(self->kind, iid)) return E_NOINTERFACE_;
  self->ref.fetch_add(1);
  if (guid_eq(iid, k_iid_object))
    *out = &self->object_iface;
  else if (guid_eq(iid, k_iid_persist_stream))
    *out = &self->persist_iface;
  else
    *out = self;
  return S_OK_;
}
u32 TRT_GUEST_ABI com_addref(DmObj* self) {
  return (u32)self->ref.fetch_add(1) + 1;
}
u32 TRT_GUEST_ABI com_release(DmObj* self) {
  long n = self->ref.fetch_sub(1) - 1;
  if (n == 0) {
    {
      std::lock_guard<std::mutex> lock(g_registry_mu);
      g_registry.erase(self);
    }
    if (self->core) com_release(self->core);
    if (self->default_path) com_release(self->default_path);
    if (self->state_segment) com_release(self->state_segment);
    if (self->play) {
      self->play->stop.store(true);
      if (self->play->thread.joinable()) self->play->thread.detach();
    }
    {
      std::lock_guard<std::recursive_mutex> lock(self->playing_mu);
      for (auto& ps : self->playing) ps->stop.store(true);
    }
    delete self;
  }
  return (u32)(n < 0 ? 0 : n);
}
int TRT_GUEST_ABI iface_qi(Iface* self, const void* iid, void** out) {
  return com_qi(self->owner, iid, out);
}
u32 TRT_GUEST_ABI iface_addref(Iface* self) {
  return com_addref(self->owner);
}
u32 TRT_GUEST_ABI iface_release(Iface* self) {
  return com_release(self->owner);
}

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
  } else if (guid_eq(clsid, k_clsid_segment)) {
    kind = Kind::Segment; vtbl = k_segment_vtbl;
  } else if (guid_eq(clsid, k_clsid_collection)) {
    kind = Kind::Collection; vtbl = k_collection_vtbl;
  } else {
    for (named_class& cls : g_named_classes)
      if (guid_eq(clsid, cls.clsid)) return named_class_fail(&cls, out);
    log_line("trt: DirectMusic CoCreateInstance(unknown CLSID) -> "
             "REGDB_E_CLASSNOTREG");
    return REGDB_E_CLASSNOTREG_;
  }
  if (!iid_supported(kind, iid)) return E_NOINTERFACE_;
  DmObj* o = new_obj(kind, vtbl);
  void* iface = o;
  if (guid_eq(iid, k_iid_object)) iface = &o->object_iface;
  if (guid_eq(iid, k_iid_persist_stream)) iface = &o->persist_iface;
  *out = iface;
  return S_OK_;
}

int shell_factory(const void* iid, void** out, void* user) {
  return create_for(user, iid, out);
}
int named_factory(const void* /*iid*/, void** out, void* user) {
  return named_class_fail(static_cast<named_class*>(user), out);
}

i64 ticks_to_music(const SmfData& smf, u32 tick) {
  return (i64)((double)tick * k_music_ppq / smf.ppq);
}
u32 music_to_ticks(const SmfData& smf, i64 music) {
  if (music <= 0) return 0;
  return (u32)((double)music * smf.ppq / k_music_ppq);
}

// ---- IDirectMusic8 core + the one software-synth port ----
// DMUS_PORTCAPS layout: dwSize, dwFlags, guidPort, dwClass, dwType,
// dwMemorySize, dwMaxChannelGroups, dwMaxVoices, dwMaxAudioChannels,
// dwEffectFlags, wszDescription[128].
void fill_port_caps(void* caps) {
  u8* p = (u8*)caps;
  u32 size = *(u32*)p;
  if (size > 0x134) size = 0x134;
  memset(p + 4, 0, size - 4);
  *(u32*)(p + 4) = 0x1 | 0x4;  // DMUS_PC_DLS | DMUS_PC_SOFTWARESYNTH
  memcpy(p + 8, k_guid_synth_default, 16);
  *(u32*)(p + 24) = 1;  // DMUS_PC_OUTPUTCLASS
  *(u32*)(p + 28) = 1;  // DMUS_PORT_USER_MODE_SYNTH
  *(u32*)(p + 32) = 0x7FFFFFFF;  // DMUS_PC_SYSTEMMEMORY
  *(u32*)(p + 36) = 1;           // channel groups (16 channels)
  *(u32*)(p + 40) = 64;          // voices (renderer cap)
  *(u32*)(p + 44) = 2;           // audio channels
  *(u32*)(p + 48) = 0;           // no effects
  if (size >= 56)
    ascii_to_wide("Tiramisu DLS Software Synthesizer", (u16*)(p + 52),
                  std::min<size_t>(128, (size - 52) / 2));
}
int TRT_GUEST_ABI core_enum_port(DmObj*, u32 index, void* caps) {
  if (!caps) return E_POINTER_;
  if (*(u32*)caps < 52) return E_INVALIDARG_;
  if (index > 0) return S_FALSE_;
  fill_port_caps(caps);
  return S_OK_;
}
int TRT_GUEST_ABI core_create_music_buffer(DmObj*, void*, void** out,
                                           void*) {
  if (out) *out = nullptr;
  return score_unsupported("IDirectMusic8::CreateMusicBuffer");
}
int TRT_GUEST_ABI core_create_port(DmObj*, const void* guid, void* params,
                                   void** out, void* /*outer*/) {
  if (out) *out = nullptr;
  if (!out) return E_POINTER_;
  if (guid && !guid_is_null(guid) && !guid_eq(guid, k_guid_synth_default)) {
    return score_unsupported(
        "IDirectMusic8::CreatePort (only the Tiramisu DLS software "
        "synth port exists here)");
  }
  DmObj* port = new_obj(Kind::Port, k_port_vtbl);
  if (params) {
    // DMUS_PORTPARAMS8: dwSize, dwValidParams, dwVoices,
    // dwChannelGroups, dwAudioChannels, dwSampleRate, dwEffectFlags,
    // fShare, dwFeatures. Clamp/report what we actually grant.
    u8* p = (u8*)params;
    if (*(u32*)p >= 36) {
      u32 valid = *(u32*)(p + 4);
      if ((valid & 0x02) && *(u32*)(p + 12) > 1) {
        *(u32*)(p + 12) = 1;  // one channel group, truthfully
      }
      if ((valid & 0x01) && *(u32*)(p + 8) > 64) *(u32*)(p + 8) = 64;
      if ((valid & 0x04) && *(u32*)(p + 16) > 2) *(u32*)(p + 16) = 2;
      if (valid & 0x08) *(u32*)(p + 20) = k_sample_rate;
      if (valid & 0x20) *(u32*)(p + 24) = 0;  // no effects granted
    }
  }
  *out = port;
  return S_OK_;
}
int TRT_GUEST_ABI core_enum_master_clock(DmObj*, u32 index, void* info) {
  if (!info) return E_POINTER_;
  if (index > 0) return S_FALSE_;
  // DMUS_CLOCKINFO: dwSize, tcsType, guidClock, wszDescription[128].
  u8* p = (u8*)info;
  u32 size = *(u32*)p;
  if (size < 24) return E_INVALIDARG_;
  memset(p + 4, 0, std::min<u32>(size, 280) - 4);
  *(u32*)(p + 4) = 0;  // DMUS_CLOCK_SYSTEM
  memcpy(p + 8, k_guid_synth_default, 16);
  if (size >= 26)
    ascii_to_wide("Tiramisu system clock", (u16*)(p + 24),
                  std::min<size_t>(128, (size - 24) / 2));
  return S_OK_;
}
int TRT_GUEST_ABI core_get_master_clock(DmObj*, void* guid, void** out) {
  if (guid) memcpy(guid, k_guid_synth_default, 16);
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusic8::GetMasterClock (IReferenceClock object not "
      "implemented; GetTime on the performance is real)");
}
int TRT_GUEST_ABI core_set_master_clock(DmObj*, const void* guid) {
  if (guid && (guid_is_null(guid) || guid_eq(guid, k_guid_synth_default)))
    return S_OK_;  // already the system clock
  return score_unsupported("IDirectMusic8::SetMasterClock (foreign clock)");
}
int TRT_GUEST_ABI core_activate(DmObj*, int /*active*/) { return S_OK_; }
int TRT_GUEST_ABI core_get_default_port(DmObj*, void* guid) {
  if (!guid) return E_POINTER_;
  memcpy(guid, k_guid_synth_default, 16);
  return S_OK_;
}
int TRT_GUEST_ABI core_set_direct_sound(DmObj*, void*, void*) {
  return score_unsupported(
      "IDirectMusic8::SetDirectSound (output is the host sink, not a "
      "guest DirectSound device)");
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

// ---- IDirectMusicPort8 ----
// Slot order: Wine dmusicc.h IDirectMusicPort.
int TRT_GUEST_ABI port_play_buffer(DmObj*, void*) {
  return score_unsupported(
      "IDirectMusicPort8::PlayBuffer (music buffers not implemented; "
      "segment playback is)");
}
int TRT_GUEST_ABI port_set_read_notify(DmObj* self, void* handle) {
  self->read_notify = handle;
  return S_OK_;
}
int TRT_GUEST_ABI port_get_read_notify(DmObj* self, void** handle) {
  if (!handle) return E_POINTER_;
  *handle = self->read_notify;
  return S_OK_;
}
int TRT_GUEST_ABI port_read(DmObj*, void*) {
  return score_unsupported(
      "IDirectMusicPort8::Read (output-only synth port)");
}
int download_instrument_into(
    std::map<u32, std::shared_ptr<DlsInstrument>>* into, void* instrument,
    u32 pchannel, void** pp_downloaded, const char* who);
int TRT_GUEST_ABI port_download_instrument(DmObj* self, void* instrument,
                                           u32 pchannel, void** downloaded,
                                           void*, u32, void**, void*,
                                           void*) {
  return download_instrument_into(&self->port_instruments, instrument,
                                  pchannel, downloaded,
                                  "IDirectMusicPort8::DownloadInstrument");
}
int TRT_GUEST_ABI port_unload_instrument(DmObj* self, void* downloaded) {
  DmObj* d = validate(downloaded, Kind::DownloadedInstrument);
  if (!d || !d->instrument) return E_INVALIDARG_;
  self->port_instruments.erase(d->instrument->patch_key());
  return S_OK_;
}
int TRT_GUEST_ABI port_get_latency_clock(DmObj*, void** out) {
  if (out) *out = nullptr;
  return score_unsupported("IDirectMusicPort8::GetLatencyClock");
}
int TRT_GUEST_ABI port_get_running_stats(DmObj*, void*) {
  return score_unsupported("IDirectMusicPort8::GetRunningStats");
}
int TRT_GUEST_ABI port_compact(DmObj*) { return S_OK_; }
int TRT_GUEST_ABI port_get_caps(DmObj*, void* caps) {
  if (!caps) return E_POINTER_;
  if (*(u32*)caps < 52) return E_INVALIDARG_;
  fill_port_caps(caps);
  return S_OK_;
}
int TRT_GUEST_ABI port_device_io_control(DmObj*, void*, u32, void*, u32,
                                         void*, u32, u32*, void*) {
  return score_unsupported("IDirectMusicPort8::DeviceIoControl");
}
int TRT_GUEST_ABI port_set_num_groups(DmObj* self, u32 groups) {
  if (groups < 1 || groups > 1)
    return score_unsupported(
        "IDirectMusicPort8::SetNumChannelGroups (>1 group)");
  self->port_groups = groups;
  return S_OK_;
}
int TRT_GUEST_ABI port_get_num_groups(DmObj* self, u32* groups) {
  if (!groups) return E_POINTER_;
  *groups = self->port_groups;
  return S_OK_;
}
int TRT_GUEST_ABI port_activate(DmObj* self, int active) {
  self->port_active = active != 0;
  return S_OK_;
}
int TRT_GUEST_ABI port_set_channel_priority(DmObj* self, u32 group,
                                            u32 channel, u32 priority) {
  if (group != 0 || channel >= 16) return E_INVALIDARG_;
  self->channel_priority[channel] = (i32)priority;
  return S_OK_;
}
int TRT_GUEST_ABI port_get_channel_priority(DmObj* self, u32 group,
                                            u32 channel, u32* priority) {
  if (!priority) return E_POINTER_;
  if (group != 0 || channel >= 16) return E_INVALIDARG_;
  *priority = (u32)self->channel_priority[channel];
  return S_OK_;
}
int TRT_GUEST_ABI port_set_direct_sound(DmObj*, void*, void*) {
  return score_unsupported("IDirectMusicPort8::SetDirectSound");
}
int TRT_GUEST_ABI port_get_format(DmObj*, void* format, u32* size) {
  // WAVEFORMATEX for the synth output.
  if (size && *size < 18) {
    *size = 18;
    return E_INVALIDARG_;
  }
  if (!format) return E_POINTER_;
  u8* p = (u8*)format;
  *(u16*)(p + 0) = 1;                 // PCM
  *(u16*)(p + 2) = 2;                 // stereo
  *(u32*)(p + 4) = k_sample_rate;
  *(u32*)(p + 8) = k_sample_rate * 4;
  *(u16*)(p + 12) = 4;
  *(u16*)(p + 14) = 16;
  *(u16*)(p + 16) = 0;
  if (size) *size = 18;
  return S_OK_;
}
int TRT_GUEST_ABI port_close(DmObj* self) {
  self->port_active = false;
  return S_OK_;
}
const void* const k_port_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release, (const void*)&port_play_buffer,
    (const void*)&port_set_read_notify, (const void*)&port_get_read_notify,
    (const void*)&port_read, (const void*)&port_download_instrument,
    (const void*)&port_unload_instrument,
    (const void*)&port_get_latency_clock,
    (const void*)&port_get_running_stats, (const void*)&port_compact,
    (const void*)&port_get_caps, (const void*)&port_device_io_control,
    (const void*)&port_set_num_groups, (const void*)&port_get_num_groups,
    (const void*)&port_activate, (const void*)&port_set_channel_priority,
    (const void*)&port_get_channel_priority,
    (const void*)&port_set_direct_sound, (const void*)&port_get_format,
    (const void*)&port_close,
};

// ---- IDirectMusicAudioPath (dynamic mono/stereo only) ----
// Slot order: Wine dmusici.h IDirectMusicAudioPath.
int TRT_GUEST_ABI path_activate(DmObj* self, int active) {
  self->path_active = active != 0;
  return S_OK_;
}
int TRT_GUEST_ABI path_set_volume(DmObj* self, i32 volume_cb, u32 /*ms*/) {
  if (volume_cb < -20000) volume_cb = -20000;
  if (volume_cb > 2000) volume_cb = 2000;
  self->path_volume_cb = volume_cb;
  return S_OK_;
}
int TRT_GUEST_ABI path_convert_pchannel(DmObj*, u32 pchannel, u32* out) {
  if (!out) return E_POINTER_;
  *out = pchannel;
  return S_OK_;
}
int TRT_GUEST_ABI path_get_object_in_path(DmObj*, u32, u32, u32, const void*,
                                          u32, const void*, void** out) {
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusicAudioPath::GetObjectInPath (no buffer/effect "
      "objects in the dynamic path)");
}
const void* const k_audiopath_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release, (const void*)&path_activate,
    (const void*)&path_set_volume, (const void*)&path_convert_pchannel,
    (const void*)&path_get_object_in_path,
};

// ---- IDirectMusicObject / IPersistStream (segment + collection) ----
// DMUS_OBJECTDESC offsets (both guest bitnesses agree up to the
// pointers): dwSize 0, dwValidData 4, guidObject 8, guidClass 24,
// ftDate 40, vVersion 48, wszName[64] 56, wszCategory[64] 184,
// wszFileName[260] 312, llMemLength 832, pbMemData 840, pStream 848.
constexpr size_t k_desc_name_off = 56;
constexpr size_t k_desc_filename_off = 312;
constexpr size_t k_desc_memlen_off = 832;
constexpr size_t k_desc_memdata_off = 840;
enum : u32 {
  k_obj_object = 0x1,
  k_obj_class = 0x2,
  k_obj_name = 0x4,
  k_obj_category = 0x8,
  k_obj_filename = 0x10,
  k_obj_fullpath = 0x20,
  k_obj_url = 0x40,
  k_obj_version = 0x80,
  k_obj_date = 0x100,
  k_obj_memory = 0x200,
  k_obj_stream = 0x400,
};
void fill_descriptor(DmObj* self, void* desc) {
  u8* p = (u8*)desc;
  u32 size = *(u32*)p;
  u32 valid = k_obj_class;
  const u8* cls = self->kind == Kind::Segment ? k_clsid_segment
                                              : k_clsid_collection;
  if (size >= 40) memcpy(p + 24, cls, 16);
  if (self->desc_guid_valid && size >= 24) {
    memcpy(p + 8, self->desc_guid, 16);
    valid |= k_obj_object;
  }
  if (!self->desc_name.empty() && size >= k_desc_name_off + 2) {
    ascii_to_wide(self->desc_name, (u16*)(p + k_desc_name_off),
                  std::min<size_t>(64, (size - k_desc_name_off) / 2));
    valid |= k_obj_name;
  }
  if (!self->desc_file.empty() && size >= k_desc_filename_off + 2) {
    ascii_to_wide(self->desc_file, (u16*)(p + k_desc_filename_off),
                  std::min<size_t>(260, (size - k_desc_filename_off) / 2));
    valid |= k_obj_filename | k_obj_fullpath;
  }
  *(u32*)(p + 4) = valid;
}
int TRT_GUEST_ABI object_get_descriptor(Iface* self, void* desc) {
  if (!desc) return E_POINTER_;
  if (*(u32*)desc < 8) return E_INVALIDARG_;
  fill_descriptor(self->owner, desc);
  return S_OK_;
}
int TRT_GUEST_ABI object_set_descriptor(Iface* self, void* desc) {
  if (!desc) return E_POINTER_;
  DmObj* o = self->owner;
  u8* p = (u8*)desc;
  u32 valid = *(u32*)(p + 4);
  if (valid & k_obj_object) {
    memcpy(o->desc_guid, p + 8, 16);
    o->desc_guid_valid = true;
  }
  if (valid & k_obj_name)
    o->desc_name = wide_to_ascii((u16*)(p + k_desc_name_off), 64);
  if (valid & k_obj_filename)
    o->desc_file = wide_to_ascii((u16*)(p + k_desc_filename_off), 260);
  return S_OK_;
}
int TRT_GUEST_ABI object_parse_descriptor(Iface* self, void* desc) {
  if (!desc) return E_POINTER_;
  fill_descriptor(self->owner, desc);
  return S_OK_;
}
const void* const k_object_vtbl[] = {
    (const void*)&iface_qi, (const void*)&iface_addref,
    (const void*)&iface_release, (const void*)&object_get_descriptor,
    (const void*)&object_set_descriptor,
    (const void*)&object_parse_descriptor,
};

int TRT_GUEST_ABI persist_get_class_id(Iface* self, void* clsid) {
  if (!clsid) return E_POINTER_;
  memcpy(clsid,
         self->owner->kind == Kind::Segment ? k_clsid_segment
                                            : k_clsid_collection,
         16);
  return S_OK_;
}
int TRT_GUEST_ABI persist_is_dirty(Iface*) { return S_FALSE_; }
int TRT_GUEST_ABI persist_load(Iface*, void*) {
  return score_unsupported(
      "IPersistStream::Load (load through IDirectMusicLoader8 "
      "GetObject/LoadObjectFromFile instead)");
}
int TRT_GUEST_ABI persist_save(Iface*, void*, int) {
  return score_unsupported("IPersistStream::Save");
}
int TRT_GUEST_ABI persist_get_size_max(Iface*, void* size) {
  if (size) *(u64*)size = 0;
  return score_unsupported("IPersistStream::GetSizeMax");
}
const void* const k_persist_vtbl[] = {
    (const void*)&iface_qi, (const void*)&iface_addref,
    (const void*)&iface_release, (const void*)&persist_get_class_id,
    (const void*)&persist_is_dirty, (const void*)&persist_load,
    (const void*)&persist_save, (const void*)&persist_get_size_max,
};

// ---- IDirectMusicCollection / Instrument / DownloadedInstrument ----
DmObj* make_instrument_obj(const std::shared_ptr<DlsInstrument>& inst) {
  DmObj* o = new_obj(Kind::Instrument, k_instrument_vtbl);
  o->instrument = inst;
  o->desc_name = inst->name;
  return o;
}
int TRT_GUEST_ABI collection_get_instrument(DmObj* self, u32 patch,
                                            void** out) {
  if (out) *out = nullptr;
  if (!out) return E_POINTER_;
  if (!self->collection)
    return score_unsupported(
        "IDirectMusicCollection::GetInstrument (empty collection; load "
        "a .dls through the loader)");
  for (auto& inst : self->collection->instruments) {
    if (inst->patch_key() == patch) {
      *out = make_instrument_obj(inst);
      return S_OK_;
    }
  }
  log_line("trt: DirectMusic GetInstrument patch " +
           std::to_string(patch) + " not in collection -> E_FAIL");
  return E_FAIL_;
}
int TRT_GUEST_ABI collection_enum_instrument(DmObj* self, u32 index,
                                             u32* patch, u16* name,
                                             u32 name_len) {
  if (!self->collection || index >= self->collection->instruments.size())
    return S_FALSE_;
  auto& inst = self->collection->instruments[index];
  if (patch) *patch = inst->patch_key();
  if (name && name_len) ascii_to_wide(inst->name, name, name_len);
  return S_OK_;
}
const void* const k_collection_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release, (const void*)&collection_get_instrument,
    (const void*)&collection_enum_instrument,
};

int TRT_GUEST_ABI instrument_get_patch(DmObj* self, u32* patch) {
  if (!patch) return E_POINTER_;
  *patch = self->instrument ? self->instrument->patch_key() : 0;
  return S_OK_;
}
int TRT_GUEST_ABI instrument_set_patch(DmObj* self, u32 patch) {
  if (!self->instrument) return E_FAIL_;
  // Patch remap: copy the instrument so the collection is untouched.
  auto copy = std::make_shared<DlsInstrument>(*self->instrument);
  copy->bank = (patch >> 8) & 0xFFFF;
  copy->program = patch & 0xFF;
  self->instrument = copy;
  return S_OK_;
}
const void* const k_instrument_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release, (const void*)&instrument_get_patch,
    (const void*)&instrument_set_patch,
};

// IDirectMusicDownloadedInstrument has no methods beyond IUnknown.
const void* const k_downloaded_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release,
};

int download_instrument_into(
    std::map<u32, std::shared_ptr<DlsInstrument>>* into, void* instrument,
    u32 /*pchannel*/, void** pp_downloaded, const char* who) {
  if (pp_downloaded) *pp_downloaded = nullptr;
  DmObj* inst_obj = validate(instrument, Kind::Instrument);
  DmObj* coll_obj = validate(instrument, Kind::Collection);
  if (coll_obj && coll_obj->collection) {
    // Extra (harmless) route: downloading a whole collection registers
    // every instrument it carries.
    for (auto& inst : coll_obj->collection->instruments)
      (*into)[inst->patch_key()] = inst;
    if (pp_downloaded) {
      DmObj* d = new_obj(Kind::DownloadedInstrument, k_downloaded_vtbl);
      *pp_downloaded = d;
    }
    return S_OK_;
  }
  if (!inst_obj || !inst_obj->instrument) {
    log_line(std::string("trt: DirectMusic ") + who +
             " with a foreign/empty instrument -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  (*into)[inst_obj->instrument->patch_key()] = inst_obj->instrument;
  if (pp_downloaded) {
    DmObj* d = new_obj(Kind::DownloadedInstrument, k_downloaded_vtbl);
    d->instrument = inst_obj->instrument;
    *pp_downloaded = d;
  }
  return S_OK_;
}

// ---- IDirectMusicSegment8 ----
// Slot order: Wine dmusici.h IDirectMusicSegment, then the Segment8
// additions (Download, Unload, Compose, SetTrackConfig,
// GetAudioPathConfig).
int seg_download_to(DmObj* seg, DmObj* perf, const char* who);
int validate_segment_download(
    DmObj* seg,
    const std::map<u32, std::shared_ptr<DlsInstrument>>& instruments,
    const char* who);
int TRT_GUEST_ABI seg_get_length(DmObj* self, i64* length) {
  if (!length) return E_POINTER_;
  *length = self->seg_length;
  return S_OK_;
}
int TRT_GUEST_ABI seg_set_length(DmObj* self, i64 length) {
  if (length < 0) return E_INVALIDARG_;
  self->seg_length = length;
  return S_OK_;
}
int TRT_GUEST_ABI seg_get_repeats(DmObj* self, u32* repeats) {
  if (!repeats) return E_POINTER_;
  *repeats = self->repeats;
  return S_OK_;
}
int TRT_GUEST_ABI seg_set_repeats(DmObj* self, u32 repeats) {
  self->repeats = repeats;
  return S_OK_;
}
int TRT_GUEST_ABI seg_get_default_resolution(DmObj* self, u32* res) {
  if (!res) return E_POINTER_;
  *res = self->resolution;
  return S_OK_;
}
int TRT_GUEST_ABI seg_set_default_resolution(DmObj* self, u32 res) {
  self->resolution = res;
  return S_OK_;
}
int TRT_GUEST_ABI seg_get_track(DmObj*, const void*, u32, u32, void** out) {
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusicSegment8::GetTrack (SMF tracks are not exposed as "
      "track objects)");
}
int TRT_GUEST_ABI seg_get_track_group(DmObj*, void*, u32* group) {
  if (group) *group = 0;
  return score_unsupported("IDirectMusicSegment8::GetTrackGroup");
}
int TRT_GUEST_ABI seg_insert_track(DmObj*, void*, u32) {
  return score_unsupported("IDirectMusicSegment8::InsertTrack");
}
int TRT_GUEST_ABI seg_remove_track(DmObj*, void*) {
  return score_unsupported("IDirectMusicSegment8::RemoveTrack");
}
int TRT_GUEST_ABI seg_clone(DmObj* self, i64 start, i64 end, void** out) {
  if (out) *out = nullptr;
  if (!out) return E_POINTER_;
  if (!self->smf)
    return score_unsupported("IDirectMusicSegment8::Clone (empty segment)");
  if (start != 0 || (end != 0 && end != self->seg_length))
    return score_unsupported(
        "IDirectMusicSegment8::Clone (partial-range clone)");
  DmObj* copy = new_obj(Kind::Segment, k_segment_vtbl);
  copy->smf = self->smf;
  copy->seg_length = self->seg_length;
  copy->seg_start_point = self->seg_start_point;
  copy->loop_start = self->loop_start;
  copy->loop_end = self->loop_end;
  copy->repeats = self->repeats;
  copy->resolution = self->resolution;
  copy->standard_midi = self->standard_midi;
  copy->desc_name = self->desc_name;
  copy->desc_file = self->desc_file;
  *out = copy;
  return S_OK_;
}
int TRT_GUEST_ABI seg_get_graph(DmObj*, void** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  return S_OK_;  // no toolgraph was ever set
}
int TRT_GUEST_ABI seg_set_graph(DmObj*, void* graph) {
  if (!graph) return S_OK_;
  return score_unsupported("IDirectMusicSegment8::SetGraph");
}
int TRT_GUEST_ABI seg_add_notification_type(DmObj*, const void*) {
  return S_OK_;  // accepted; notifications are not delivered
}
int TRT_GUEST_ABI seg_remove_notification_type(DmObj*, const void*) {
  return S_OK_;
}
int TRT_GUEST_ABI seg_get_param(DmObj*, const void*, u32, u32, i64, i64*,
                                void*) {
  return score_unsupported("IDirectMusicSegment8::GetParam");
}
int TRT_GUEST_ABI seg_set_param(DmObj* self, const void* type, u32, u32,
                                i64, void* param) {
  if (guid_eq(type, k_guid_standard_midi)) {
    self->standard_midi = true;
    return S_OK_;  // SMF bank/program semantics are already standard
  }
  if (guid_eq(type, k_guid_download)) {
    DmObj* perf = validate(param, Kind::Performance);
    if (!perf) return E_INVALIDARG_;
    return seg_download_to(self, perf, "GUID_Download");
  }
  if (guid_eq(type, k_guid_unload)) {
    self->downloaded = false;
    return S_OK_;
  }
  return score_unsupported(
      "IDirectMusicSegment8::SetParam (unknown parameter GUID)");
}
int TRT_GUEST_ABI seg_init_play(DmObj*, void** state, void*, u32) {
  if (state) *state = nullptr;
  return score_unsupported(
      "IDirectMusicSegment8::InitPlay (use PlaySegment/PlaySegmentEx)");
}
int TRT_GUEST_ABI seg_get_start_point(DmObj* self, i64* start) {
  if (!start) return E_POINTER_;
  *start = self->seg_start_point;
  return S_OK_;
}
int TRT_GUEST_ABI seg_set_start_point(DmObj* self, i64 start) {
  if (start < 0) return E_INVALIDARG_;
  self->seg_start_point = start;
  return S_OK_;
}
int TRT_GUEST_ABI seg_get_loop_points(DmObj* self, i64* start, i64* end) {
  if (start) *start = self->loop_start;
  if (end) *end = self->loop_end;
  return S_OK_;
}
int TRT_GUEST_ABI seg_set_loop_points(DmObj* self, i64 start, i64 end) {
  if (start < 0 || end < start) return E_INVALIDARG_;
  self->loop_start = start;
  self->loop_end = end;
  return S_OK_;
}
int TRT_GUEST_ABI seg_set_pchannels_used(DmObj*, u32, u32*) {
  return S_OK_;  // channel mapping is identity here; nothing to store
}
int TRT_GUEST_ABI seg_download(DmObj* self, void* audio_path_or_perf) {
  DmObj* perf = validate(audio_path_or_perf, Kind::Performance);
  if (perf) return seg_download_to(self, perf, "Download");
  if (validate(audio_path_or_perf, Kind::AudioPath)) {
    // Downloading to an audiopath: instruments land in the loader
    // cache the performance merges at play time. Truthful only if a
    // collection is actually loaded.
    std::map<u32, std::shared_ptr<DlsInstrument>> avail;
    merge_cached_instruments(&avail);
    int hr = validate_segment_download(self, avail, "Download");
    if (hr == S_OK_) self->downloaded = true;
    return hr;
  }
  return E_INVALIDARG_;
}
int TRT_GUEST_ABI seg_unload(DmObj* self, void*) {
  self->downloaded = false;
  return S_OK_;
}
int TRT_GUEST_ABI seg_compose(DmObj*, i64, void*, void*, void** out) {
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusicSegment8::Compose (style composition)");
}
int TRT_GUEST_ABI seg_set_track_config(DmObj*, const void*, u32, u32, u32,
                                       u32) {
  return score_unsupported("IDirectMusicSegment8::SetTrackConfig");
}
int TRT_GUEST_ABI seg_get_audiopath_config(DmObj*, void** out) {
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusicSegment8::GetAudioPathConfig (SMF segment embeds "
      "none)");
}
const void* const k_segment_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release, (const void*)&seg_get_length,
    (const void*)&seg_set_length, (const void*)&seg_get_repeats,
    (const void*)&seg_set_repeats,
    (const void*)&seg_get_default_resolution,
    (const void*)&seg_set_default_resolution, (const void*)&seg_get_track,
    (const void*)&seg_get_track_group, (const void*)&seg_insert_track,
    (const void*)&seg_remove_track, (const void*)&seg_clone,
    (const void*)&seg_get_graph, (const void*)&seg_set_graph,
    (const void*)&seg_add_notification_type,
    (const void*)&seg_remove_notification_type,
    (const void*)&seg_get_param, (const void*)&seg_set_param,
    (const void*)&seg_init_play, (const void*)&seg_get_start_point,
    (const void*)&seg_set_start_point, (const void*)&seg_get_loop_points,
    (const void*)&seg_set_loop_points,
    (const void*)&seg_set_pchannels_used, (const void*)&seg_download,
    (const void*)&seg_unload, (const void*)&seg_compose,
    (const void*)&seg_set_track_config,
    (const void*)&seg_get_audiopath_config,
};

// Download = merge every loaded collection's instruments into the
// performance and verify the segment's programs are covered. The
// verification render is the same one PlaySegment runs, so a Download
// that succeeds really can play; one that cannot fails named here.
int validate_segment_download(
    DmObj* seg,
    const std::map<u32, std::shared_ptr<DlsInstrument>>& instruments,
    const char* who) {
  if (!seg->smf) {
    return score_unsupported(
        "IDirectMusicSegment8::Download (empty segment; load an SMF "
        "through the loader)");
  }
  if (!seg->smf->has_notes) return S_OK_;
  if (instruments.empty()) {
    log_line(std::string("trt: DirectMusic ") + who +
             " -> E_NOTIMPL (no DLS collection loaded/downloaded and "
             "no GM set in this runtime; the segment would be silent)");
    return E_NOTIMPL_;
  }
  struct Chan { u32 bank_msb = 0, bank_lsb = 0, program = 0; };
  Chan chans[16];
  for (const SmfEvent& e : seg->smf->events) {
    if (e.status == 0xFF) continue;
    int ch = e.status & 0x0F;
    int kind = e.status & 0xF0;
    Chan& c = chans[ch];
    if (kind == 0xC0) {
      c.program = e.d1;
    } else if (kind == 0xB0 && e.d1 == 0) {
      c.bank_msb = e.d2;
    } else if (kind == 0xB0 && e.d1 == 32) {
      c.bank_lsb = e.d2;
    } else if (kind == 0x90 && e.d2) {
      std::shared_ptr<DlsInstrument> inst;
      if (ch == 9) {
        auto it = instruments.find((0x8000u << 8) | e.d1);
        if (it == instruments.end())
          it = instruments.find((0x8000u << 8) | c.program);
        if (it != instruments.end()) inst = it->second;
      } else {
        u32 bank = (c.bank_msb << 7) | c.bank_lsb;
        auto it = instruments.find((bank << 8) | c.program);
        if (it == instruments.end() && bank != 0)
          it = instruments.find(c.program);
        if (it != instruments.end()) inst = it->second;
      }
      bool usable = false;
      if (inst) {
        for (const DlsRegion& rg : inst->regions) {
          if (e.d1 >= rg.key_lo && e.d1 <= rg.key_hi && e.d2 >= rg.vel_lo &&
              e.d2 <= rg.vel_hi && rg.wave_index < inst->owner->waves.size() &&
              inst->owner->waves[rg.wave_index].frames() > 0) {
            usable = true;
            break;
          }
        }
      }
      if (!usable) {
        log_line(std::string("trt: DirectMusic ") + who +
                 " -> E_FAIL (no usable DLS instrument/region for "
                 "channel " +
                 std::to_string(ch + 1) + " program " +
                 std::to_string(c.program) + " note " +
                 std::to_string(e.d1) +
                 "; no GM set in this runtime)");
        return E_FAIL_;
      }
    }
  }
  return S_OK_;
}
int seg_download_to(DmObj* seg, DmObj* perf, const char* who) {
  merge_cached_instruments(&perf->instruments);
  int hr = validate_segment_download(seg, perf->instruments, who);
  if (hr == S_OK_) seg->downloaded = true;
  return hr;
}

// ---- IDirectMusicSegmentState8 ----
// Slot order: Wine dmusici.h IDirectMusicSegmentState, then
// GetObjectInPath (SegmentState8).
int TRT_GUEST_ABI state_get_repeats(DmObj* self, u32* repeats) {
  if (!repeats) return E_POINTER_;
  *repeats = self->play ? self->play->repeats : 0;
  return S_OK_;
}
int TRT_GUEST_ABI state_get_segment(DmObj* self, void** out) {
  if (!out) return E_POINTER_;
  *out = self->state_segment;
  if (self->state_segment) com_addref(self->state_segment);
  return self->state_segment ? S_OK_ : E_FAIL_;
}
int TRT_GUEST_ABI state_get_start_point(DmObj* self, i64* start) {
  if (!start) return E_POINTER_;
  *start = self->state_segment ? self->state_segment->seg_start_point : 0;
  return S_OK_;
}
int TRT_GUEST_ABI state_get_start_time(DmObj* self, i64* start) {
  if (!start) return E_POINTER_;
  *start = self->play ? self->play->start_music : 0;
  return S_OK_;
}
int TRT_GUEST_ABI state_get_seek(DmObj* self, i64* seek) {
  if (!seek) return E_POINTER_;
  *seek = 0;
  if (!self->play || !self->state_segment || !self->state_segment->smf)
    return S_OK_;
  // Position inside the segment from elapsed wall time through the
  // tempo map (inverse lookup by bisection on tick_to_sec).
  const SmfData& smf = *self->state_segment->smf;
  double elapsed = self->play->elapsed_sec();
  double total = self->play->duration_sec;
  double pos_sec = elapsed;
  if (self->play->loop_pcm && elapsed > total &&
      self->play->loop_duration_sec > 0) {
    double into = elapsed - total;
    pos_sec = total - self->play->loop_duration_sec +
              std::fmod(into, self->play->loop_duration_sec);
  } else if (pos_sec > total) {
    pos_sec = total;
  }
  u32 lo = 0, hi = smf.length_ticks;
  double scale = 1.0;
  while (lo < hi) {
    u32 mid = lo + (hi - lo) / 2;
    if (smf.tick_to_sec(mid, scale) < pos_sec)
      lo = mid + 1;
    else
      hi = mid;
  }
  *seek = ticks_to_music(smf, lo);
  return S_OK_;
}
int TRT_GUEST_ABI state_get_track_in_use(DmObj*, void*, u32) {
  return S_FALSE_;  // no track objects are exposed
}
int TRT_GUEST_ABI state_get_object_in_path(DmObj*, u32, u32, u32,
                                           const void*, u32, const void*,
                                           void** out) {
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusicSegmentState8::GetObjectInPath");
}
const void* const k_segment_state_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release, (const void*)&state_get_repeats,
    (const void*)&state_get_segment, (const void*)&state_get_start_point,
    (const void*)&state_get_start_time, (const void*)&state_get_seek,
    (const void*)&state_get_track_in_use,
    (const void*)&state_get_object_in_path,
};

// ---- IDirectMusicPerformance8 ----
std::atomic<u64> g_voice_counter{0x444D000000000000ull};

void playback_thread(std::shared_ptr<PlayState> ps) {
  const size_t chunk_frames = k_sample_rate / 10;  // 100ms
  auto submit_buffer = [&](const std::vector<i16>& pcm) {
    size_t frames = pcm.size() / 2;
    size_t pos = 0;
    u64 chunk_start_ms = trt_GetTickCount64();
    size_t chunks = 0;
    while (pos < frames && !ps->stop.load()) {
      size_t n = std::min(chunk_frames, frames - pos);
      if (!submit_pcm(ps->voice_id, pcm.data() + pos * 2, (u32)n)) {
        ps->stop.store(true);
        break;
      }
      ps->frames_submitted.fetch_add(n);
      pos += n;
      ++chunks;
      if (pos < frames) {
        // Pace slightly ahead of real time so the host FIFO never
        // starves, but Stop stays responsive within ~100ms. The sink
        // has no voice-cancel, so at most ~100ms is ever queued.
        u64 target = chunk_start_ms + chunks * 90;
        while (!ps->stop.load() && trt_GetTickCount64() < target)
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
  };
  if (ps->pcm) submit_buffer(*ps->pcm);
  u32 done_repeats = 0;
  while (!ps->stop.load() && ps->loop_pcm &&
         (ps->repeats == 0xFFFFFFFFu || done_repeats < ps->repeats)) {
    submit_buffer(*ps->loop_pcm);
    ++done_repeats;
  }
  ps->finished.store(true);
}

std::vector<i16> float_to_i16(const std::vector<float>& in) {
  std::vector<i16> out(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    float v = std::max(-1.0f, std::min(1.0f, in[i]));
    out[i] = (i16)std::lround(v * 32767.0f);
  }
  return out;
}

int perf_play_common(DmObj* self, void* segment, u32 flags, i64 start_time,
                     void** pp_state, DmObj* audiopath) {
  if (pp_state) *pp_state = nullptr;
  if (!segment) return E_INVALIDARG_;
  DmObj* seg = validate(segment, Kind::Segment);
  if (!seg) {
    log_line("trt: DirectMusic PlaySegment with a foreign segment "
             "pointer -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  if (!seg->smf) {
    return score_unsupported(
        "IDirectMusicPerformance8::PlaySegment (empty segment; load "
        "an SMF through the loader)");
  }
  // DMUS_SEGF_REFTIME 0x40 / GRID 0x800 / BEAT 0x1000 / MEASURE 0x2000
  // with a nonzero start request scheduled alignment we do not do.
  if (start_time != 0 && (flags & 0x3840u)) {
    return score_unsupported(
        "IDirectMusicPerformance8::PlaySegment (scheduled "
        "grid/beat/measure/reftime start)");
  }
  if (audiopath && !audiopath->path_active) {
    return score_unsupported(
        "IDirectMusicPerformance8::PlaySegment (inactive audiopath)");
  }
  std::map<u32, std::shared_ptr<DlsInstrument>> instruments =
      self->instruments;
  if (self->auto_download) merge_cached_instruments(&instruments);
  RenderOpts opts;
  opts.tempo_scale = self->master_tempo > 0 ? self->master_tempo : 1.0;
  float gain = (float)std::pow(10.0, self->master_volume_cb / 2000.0);
  if (audiopath)
    gain *= (float)std::pow(10.0, audiopath->path_volume_cb / 2000.0);
  opts.master_gain = gain;
  opts.mono = audiopath && audiopath->path_type == 7;
  const SmfData& smf = *seg->smf;
  u32 start_tick = music_to_ticks(smf, seg->seg_start_point);
  u32 end_tick = seg->seg_length > 0
                     ? music_to_ticks(smf, seg->seg_length)
                     : smf.length_ticks;
  if (end_tick <= start_tick) end_tick = smf.length_ticks;
  if (end_tick <= start_tick) end_tick = start_tick + smf.ppq;
  bool looping = seg->repeats > 0 && seg->loop_end > seg->loop_start;
  std::vector<float> pcm_f;
  std::string err;
  u32 intro_end = looping ? music_to_ticks(smf, seg->loop_end) : end_tick;
  if (!render_segment(smf, start_tick, intro_end, instruments, opts,
                      &pcm_f, &err)) {
    log_line("trt: DirectMusic PlaySegment -> E_FAIL (" + err +
             "; not playing silent)");
    return E_FAIL_;
  }
  auto ps = std::make_shared<PlayState>();
  ps->pcm = std::make_shared<std::vector<i16>>(float_to_i16(pcm_f));
  ps->duration_sec = smf.tick_to_sec(intro_end, opts.tempo_scale) -
                     smf.tick_to_sec(start_tick, opts.tempo_scale);
  ps->repeats = seg->repeats;
  ps->segment = seg;
  ps->audiopath = audiopath;
  ps->voice_id = g_voice_counter.fetch_add(1);
  if (looping) {
    RenderOpts loop_opts = opts;
    loop_opts.exact_length = true;
    std::vector<float> loop_f;
    u32 loop_start_tick = music_to_ticks(smf, seg->loop_start);
    if (!render_segment(smf, loop_start_tick, intro_end, instruments,
                        loop_opts, &loop_f, &err)) {
      log_line("trt: DirectMusic PlaySegment loop render -> E_FAIL (" +
               err + ")");
      return E_FAIL_;
    }
    ps->loop_pcm =
        std::make_shared<std::vector<i16>>(float_to_i16(loop_f));
    ps->loop_duration_sec =
        smf.tick_to_sec(intro_end, opts.tempo_scale) -
        smf.tick_to_sec(loop_start_tick, opts.tempo_scale);
  } else if (seg->repeats > 0) {
    // Repeat the whole segment.
    ps->loop_pcm = ps->pcm;
    ps->loop_duration_sec = ps->duration_sec;
  }
  // Probe the sink with the first chunk before claiming playback: if
  // no host sink is registered the music would be silent, so fail
  // named instead. The probe chunk is real audio, submitted once;
  // the thread continues from there.
  size_t first_frames =
      std::min<size_t>(k_sample_rate / 10, ps->pcm->size() / 2);
  ps->start_ms = trt_GetTickCount64();
  {
    std::lock_guard<std::recursive_mutex> lock(self->playing_mu);
    // Music time of the start, from the primary playing segment or
    // the performance clock (120 BPM default = 1536 units/sec).
    i64 music_now = 0;
    bool have_primary = false;
    for (auto& other : self->playing) {
      if (other->playing()) {
        music_now = other->start_music +
                    (i64)(other->elapsed_sec() * k_music_ppq * 2);
        have_primary = true;
        break;
      }
    }
    if (!have_primary && self->init_ms)
      music_now =
          (i64)((trt_GetTickCount64() - self->init_ms) / 1000.0 *
                k_music_ppq * 2);
    ps->start_music = music_now;
  }
  if (first_frames &&
      !submit_pcm(ps->voice_id, ps->pcm->data(), (u32)first_frames)) {
    log_line("trt: DirectMusic PlaySegment -> E_FAIL (no host audio "
             "sink registered; not playing silent)");
    return E_FAIL_;
  }
  ps->frames_submitted.store(first_frames);
  // The thread submits the remainder; trim the probe chunk by
  // advancing a copy-on-write view: simplest is to erase it (render
  // buffers are ours).
  if (first_frames) {
    if (ps->loop_pcm == ps->pcm)
      ps->loop_pcm = std::make_shared<std::vector<i16>>(*ps->pcm);
    ps->pcm->erase(ps->pcm->begin(),
                   ps->pcm->begin() + (long)first_frames * 2);
  }
  {
    std::lock_guard<std::recursive_mutex> lock(self->playing_mu);
    self->playing.erase(
        std::remove_if(self->playing.begin(), self->playing.end(),
                       [](const std::shared_ptr<PlayState>& p) {
                         return !p->playing();
                       }),
        self->playing.end());
    self->playing.push_back(ps);
  }
  ps->thread = std::thread(playback_thread, ps);
  if (pp_state) {
    DmObj* state = new_obj(Kind::SegmentState, k_segment_state_vtbl);
    state->play = ps;
    state->state_segment = seg;
    com_addref(seg);
    *pp_state = state;
  } else {
    ps->thread.detach();
  }
  return S_OK_;
}

int TRT_GUEST_ABI perf_init(DmObj* self, void** pp_directmusic,
                            void** pp_directsound, void* /*hwnd*/) {
  if (self->initialized) {
    log_line("trt: DirectMusic IDirectMusicPerformance8::Init called "
             "twice -> E_FAIL");
    return E_FAIL_;
  }
  DmObj* core = new_obj(Kind::Core, k_core_vtbl);
  if (pp_directmusic && *pp_directmusic) {
    com_release(core);
    core = nullptr;
  } else if (pp_directmusic) {
    *pp_directmusic = core;
    core->ref.fetch_add(1);
  }
  self->core = core;
  if (pp_directsound && !*pp_directsound) *pp_directsound = nullptr;
  self->initialized = true;
  self->init_ms = trt_GetTickCount64();
  return S_OK_;
}
int TRT_GUEST_ABI perf_play_segment(DmObj* self, void* segment, u32 flags,
                                    i64 start_time, void** pp_state) {
  return perf_play_common(self, segment, flags, start_time, pp_state,
                          self->default_path);
}
void perf_stop_matching(DmObj* self, DmObj* seg, DmObj* state,
                        DmObj* path) {
  std::lock_guard<std::recursive_mutex> lock(self->playing_mu);
  for (auto& ps : self->playing) {
    if (seg && ps->segment != seg) continue;
    if (state && state->play != ps) continue;
    if (path && ps->audiopath != path) continue;
    ps->stop.store(true);
  }
}
int TRT_GUEST_ABI perf_stop(DmObj* self, void* segment, void* state, i64,
                            u32) {
  DmObj* seg = segment ? validate(segment, Kind::Segment) : nullptr;
  DmObj* st = state ? validate(state, Kind::SegmentState) : nullptr;
  if (segment && !seg) return E_INVALIDARG_;
  if (state && !st) return E_INVALIDARG_;
  perf_stop_matching(self, seg, st, nullptr);
  return S_OK_;
}
int TRT_GUEST_ABI perf_get_segment_state(DmObj* self, void** out, i64) {
  if (out) *out = nullptr;
  if (!out) return E_POINTER_;
  std::lock_guard<std::recursive_mutex> lock(self->playing_mu);
  for (auto& ps : self->playing) {
    if (!ps->playing()) continue;
    DmObj* state = new_obj(Kind::SegmentState, k_segment_state_vtbl);
    state->play = ps;
    state->state_segment = validate_any(ps->segment);
    if (state->state_segment) com_addref(state->state_segment);
    *out = state;
    return S_OK_;
  }
  log_line("trt: DirectMusic GetSegmentState -> E_FAIL (nothing "
           "playing)");
  return E_FAIL_;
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
// Music<->reference conversion at the current tempo: the primary
// playing segment's tempo at its position, else 120 BPM, scaled by
// master tempo. Reference time is 100ns units.
double perf_units_per_sec(DmObj* self) {
  std::lock_guard<std::recursive_mutex> lock(self->playing_mu);
  for (auto& ps : self->playing) {
    if (!ps->playing()) continue;
    DmObj* seg = validate_any(ps->segment);
    if (seg && seg->smf) {
      u32 us = seg->smf->tempo_us_at(seg->smf->length_ticks / 2);
      double quarters_per_sec = 1e6 / us * self->master_tempo;
      return quarters_per_sec * k_music_ppq;
    }
  }
  return 2.0 * k_music_ppq * self->master_tempo;
}
int TRT_GUEST_ABI perf_music_to_reference(DmObj* self, i64 music,
                                          i64* out) {
  if (!out) return E_POINTER_;
  double ups = perf_units_per_sec(self);
  *out = (i64)(trt_GetTickCount64() * 10000ull) +
         (i64)((double)music / ups * 1e7);
  return S_OK_;
}
int TRT_GUEST_ABI perf_reference_to_music(DmObj* self, i64 reference,
                                          i64* out) {
  if (!out) return E_POINTER_;
  double ups = perf_units_per_sec(self);
  i64 now = (i64)(trt_GetTickCount64() * 10000ull);
  *out = (i64)((double)(reference - now) / 1e7 * ups);
  return S_OK_;
}
int TRT_GUEST_ABI perf_is_playing(DmObj* self, void* segment, void* state) {
  DmObj* seg = segment ? validate(segment, Kind::Segment) : nullptr;
  DmObj* st = state ? validate(state, Kind::SegmentState) : nullptr;
  if (segment && !seg) return E_INVALIDARG_;
  if (state && !st) return E_INVALIDARG_;
  std::lock_guard<std::recursive_mutex> lock(self->playing_mu);
  for (auto& ps : self->playing) {
    if (!ps->playing()) continue;
    if (seg && ps->segment != seg) continue;
    if (st && st->play != ps) continue;
    return S_OK_;
  }
  return S_FALSE_;
}
int TRT_GUEST_ABI perf_get_time(DmObj* self, i64* reference, i64* music) {
  if (reference) *reference = (i64)(trt_GetTickCount64() * 10000ull);
  if (music) {
    *music = 0;
    std::lock_guard<std::recursive_mutex> lock(self->playing_mu);
    bool found = false;
    for (auto& ps : self->playing) {
      if (!ps->playing()) continue;
      *music = ps->start_music +
               (i64)(ps->elapsed_sec() * perf_units_per_sec(self));
      found = true;
      break;
    }
    if (!found && self->init_ms) {
      *music = (i64)((trt_GetTickCount64() - self->init_ms) / 1000.0 *
                     perf_units_per_sec(self));
    }
  }
  return (reference || music) ? S_OK_ : E_INVALIDARG_;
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
  *out = nullptr;
  return S_OK_;
}
int TRT_GUEST_ABI perf_set_graph(DmObj*, void* graph) {
  if (!graph) return S_OK_;
  return score_unsupported("IDirectMusicPerformance8::SetGraph");
}
int TRT_GUEST_ABI perf_set_notification_handle(DmObj* self, void* handle,
                                               i64) {
  self->notification_handle = handle;
  return S_OK_;
}
int TRT_GUEST_ABI perf_get_notification_pmsg(DmObj*, void** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  return S_FALSE_;  // none pending, truthfully
}
int TRT_GUEST_ABI perf_add_notification_type(DmObj*, const void*) {
  return S_OK_;
}
int TRT_GUEST_ABI perf_remove_notification_type(DmObj*, const void*) {
  return S_OK_;
}
int TRT_GUEST_ABI perf_add_port(DmObj* self, void* port) {
  if (!port) return S_OK_;  // default port: already the synth
  DmObj* p = validate(port, Kind::Port);
  if (!p) return E_INVALIDARG_;
  for (auto& kv : p->port_instruments) self->instruments[kv.first] = kv.second;
  return S_OK_;
}
int TRT_GUEST_ABI perf_remove_port(DmObj*, void* port) {
  if (!port) return S_OK_;
  if (!validate(port, Kind::Port)) return E_INVALIDARG_;
  return S_OK_;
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
int TRT_GUEST_ABI perf_download_instrument(DmObj* self, void* instrument,
                                           u32 pchannel, void** downloaded,
                                           void*, u32, void**, void*,
                                           void*) {
  return download_instrument_into(
      &self->instruments, instrument, pchannel, downloaded,
      "IDirectMusicPerformance8::DownloadInstrument");
}
int TRT_GUEST_ABI perf_invalidate(DmObj*, i64, u32) { return S_OK_; }
int TRT_GUEST_ABI perf_get_param(DmObj*, const void*, u32, u32, i64, i64*,
                                 void*) {
  return score_unsupported("IDirectMusicPerformance8::GetParam");
}
int TRT_GUEST_ABI perf_set_param(DmObj*, const void*, u32, u32, i64,
                                 void*) {
  return score_unsupported("IDirectMusicPerformance8::SetParam");
}
int TRT_GUEST_ABI perf_get_global_param(DmObj* self, const void* type,
                                        void* data, u32 size) {
  if (!data) return E_POINTER_;
  if (guid_eq(type, k_guid_perf_master_tempo)) {
    if (size < 4) return E_INVALIDARG_;
    *(float*)data = self->master_tempo;
    return S_OK_;
  }
  if (guid_eq(type, k_guid_perf_master_volume)) {
    if (size < 4) return E_INVALIDARG_;
    *(i32*)data = self->master_volume_cb;
    return S_OK_;
  }
  if (guid_eq(type, k_guid_perf_auto_download)) {
    if (size < 4) return E_INVALIDARG_;
    *(i32*)data = self->auto_download ? 1 : 0;
    return S_OK_;
  }
  return score_unsupported(
      "IDirectMusicPerformance8::GetGlobalParam (unknown GUID)");
}
int TRT_GUEST_ABI perf_set_global_param(DmObj* self, const void* type,
                                        void* data, u32 size) {
  if (!data) return E_POINTER_;
  if (guid_eq(type, k_guid_perf_master_tempo)) {
    if (size < 4) return E_INVALIDARG_;
    float v = *(float*)data;
    if (!(v > 0.01f && v < 100.0f)) return E_INVALIDARG_;
    self->master_tempo = v;
    return S_OK_;
  }
  if (guid_eq(type, k_guid_perf_master_volume)) {
    if (size < 4) return E_INVALIDARG_;
    i32 v = *(i32*)data;
    if (v < -20000) v = -20000;
    if (v > 2000) v = 2000;
    self->master_volume_cb = v;
    return S_OK_;
  }
  if (guid_eq(type, k_guid_perf_auto_download)) {
    if (size < 4) return E_INVALIDARG_;
    self->auto_download = *(i32*)data != 0;
    return S_OK_;
  }
  return score_unsupported(
      "IDirectMusicPerformance8::SetGlobalParam (unknown GUID)");
}
int TRT_GUEST_ABI perf_get_latency_time(DmObj*, i64* out) {
  if (!out) return E_POINTER_;
  // ~100ms of PCM is queued ahead of the host mixer.
  *out = (i64)(trt_GetTickCount64() * 10000ull) + 1000000;
  return S_OK_;
}
int TRT_GUEST_ABI perf_get_queue_time(DmObj*, i64* out) {
  if (!out) return E_POINTER_;
  *out = (i64)(trt_GetTickCount64() * 10000ull) + 900000;
  return S_OK_;
}
int TRT_GUEST_ABI perf_adjust_time(DmObj*, i64) {
  return score_unsupported("IDirectMusicPerformance8::AdjustTime");
}
int TRT_GUEST_ABI perf_close_down(DmObj* self) {
  {
    std::lock_guard<std::recursive_mutex> lock(self->playing_mu);
    for (auto& ps : self->playing) ps->stop.store(true);
    self->playing.clear();
  }
  if (self->core) {
    com_release(self->core);
    self->core = nullptr;
  }
  if (self->default_path) {
    com_release(self->default_path);
    self->default_path = nullptr;
  }
  self->initialized = false;
  return S_OK_;
}
int TRT_GUEST_ABI perf_get_resolved_time(DmObj* self, i64 time, i64* out,
                                         u32) {
  if (!out) return E_POINTER_;
  i64 music = 0;
  perf_get_time(self, nullptr, &music);
  *out = time > music ? time : music;
  return S_OK_;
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
DmObj* make_audiopath(u32 type) {
  DmObj* p = new_obj(Kind::AudioPath, k_audiopath_vtbl);
  p->path_type = type;
  return p;
}
bool audiopath_type_supported(u32 type) {
  // DMUS_APATH_DYNAMIC_MONO 7, DMUS_APATH_DYNAMIC_STEREO 8.
  return type == 7 || type == 8;
}
int TRT_GUEST_ABI perf_init_audio(DmObj* self, void** pp_directmusic,
                                  void** pp_directsound, void* hwnd,
                                  u32 default_path_type, u32, u32, void*) {
  if (default_path_type != 0 && !audiopath_type_supported(default_path_type)) {
    if (pp_directmusic && !*pp_directmusic) *pp_directmusic = nullptr;
    if (pp_directsound && !*pp_directsound) *pp_directsound = nullptr;
    return score_unsupported(
        "IDirectMusicPerformance8::InitAudio (shared/reverb/3D "
        "audiopath; dynamic mono/stereo are real)");
  }
  int hr = perf_init(self, pp_directmusic, pp_directsound, hwnd);
  if (hr != S_OK_) return hr;
  if (default_path_type != 0) {
    self->default_path = make_audiopath(default_path_type);
  }
  return S_OK_;
}
int TRT_GUEST_ABI perf_play_segment_ex(DmObj* self, void* source,
                                       const u16* name, void* transition,
                                       u32 flags, i64 start_time,
                                       void** pp_state, void* from,
                                       void* audio_path) {
  if (pp_state) *pp_state = nullptr;
  if (!source) return E_INVALIDARG_;
  if (name && name[0]) {
    return score_unsupported(
        "IDirectMusicPerformance8::PlaySegmentEx (named segment in a "
        "song/container)");
  }
  if (transition) {
    return score_unsupported(
        "IDirectMusicPerformance8::PlaySegmentEx (transition segment)");
  }
  DmObj* path = self->default_path;
  if (audio_path) {
    path = validate(audio_path, Kind::AudioPath);
    if (!path) return E_INVALIDARG_;
  }
  int hr = perf_play_common(self, source, flags, start_time, pp_state, path);
  if (hr == S_OK_ && from) {
    DmObj* from_seg = validate(from, Kind::Segment);
    DmObj* from_state = validate(from, Kind::SegmentState);
    DmObj* from_path = validate(from, Kind::AudioPath);
    if (from_seg || from_state || from_path)
      perf_stop_matching(self, from_seg, from_state, from_path);
  }
  return hr;
}
int TRT_GUEST_ABI perf_stop_ex(DmObj* self, void* object, i64, u32) {
  if (!object) {
    perf_stop_matching(self, nullptr, nullptr, nullptr);
    return S_OK_;
  }
  DmObj* seg = validate(object, Kind::Segment);
  DmObj* st = validate(object, Kind::SegmentState);
  DmObj* path = validate(object, Kind::AudioPath);
  if (!seg && !st && !path) return E_INVALIDARG_;
  perf_stop_matching(self, seg, st, path);
  return S_OK_;
}
int TRT_GUEST_ABI perf_clone_pmsg(DmObj*, void*, void** out) {
  if (out) *out = nullptr;
  return score_unsupported("IDirectMusicPerformance8::ClonePMsg");
}
int TRT_GUEST_ABI perf_create_audio_path(DmObj*, void*, int, void** out) {
  if (out) *out = nullptr;
  return score_unsupported(
      "IDirectMusicPerformance8::CreateAudioPath (authored audiopath "
      "config; CreateStandardAudioPath dynamic mono/stereo is real)");
}
int TRT_GUEST_ABI perf_create_standard_audio_path(DmObj*, u32 type, u32,
                                                  int activate,
                                                  void** out) {
  if (out) *out = nullptr;
  if (!out) return E_POINTER_;
  if (!audiopath_type_supported(type)) {
    return score_unsupported(
        "IDirectMusicPerformance8::CreateStandardAudioPath "
        "(shared/reverb/3D path)");
  }
  DmObj* path = make_audiopath(type);
  path->path_active = activate != 0;
  *out = path;
  return S_OK_;
}
int TRT_GUEST_ABI perf_set_default_audio_path(DmObj* self, void* path) {
  if (!path) {
    if (self->default_path) com_release(self->default_path);
    self->default_path = nullptr;
    return S_OK_;
  }
  DmObj* p = validate(path, Kind::AudioPath);
  if (!p) return E_INVALIDARG_;
  if (self->default_path) com_release(self->default_path);
  self->default_path = p;
  com_addref(p);
  return S_OK_;
}
int TRT_GUEST_ABI perf_get_default_audio_path(DmObj* self, void** out) {
  if (!out) return E_POINTER_;
  *out = self->default_path;
  if (self->default_path) {
    com_addref(self->default_path);
    return S_OK_;
  }
  return score_unsupported(
      "IDirectMusicPerformance8::GetDefaultAudioPath (none set; "
      "InitAudio with a dynamic path creates one)");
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
struct CacheEntry {
  std::string name;       // lowercased object/file name
  std::string file;       // guest path, if file-backed
  u8 clsid[16] = {};
  bool has_clsid = false;
  u8 guid[16] = {};
  bool has_guid = false;
  DmObj* object = nullptr;  // owned reference when loaded
};
std::mutex g_loader_cache_mu;
std::vector<CacheEntry> g_loader_cache;

bool read_host_file(const std::string& host_path, std::vector<u8>* out) {
  FILE* f = fopen(host_path.c_str(), "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (size < 0 || size > 256 * 1024 * 1024) {
    fclose(f);
    return false;
  }
  out->resize((size_t)size);
  bool ok = size == 0 || fread(out->data(), 1, (size_t)size, f) == (size_t)size;
  fclose(f);
  return ok;
}
// Resolve a guest path through the VFS; fall back to a literal host
// path (titles/tests sometimes hand us one). Never reads outside what
// the guest named.
bool read_guest_file(const std::string& guest_path, std::vector<u8>* out) {
  std::vector<u16> wide(guest_path.size() + 1);
  for (size_t i = 0; i < guest_path.size(); ++i)
    wide[i] = (u16)(u8)guest_path[i];
  wide[guest_path.size()] = 0;
  char host[1024];
  if (trt_vfs_resolve_utf16_rw(wide.data(), 0, host, sizeof(host)) == 0) {
    if (read_host_file(host, out)) return true;
  }
  return read_host_file(guest_path, out);
}
std::string join_guest_path(const std::string& dir,
                            const std::string& file) {
  if (file.size() >= 2 && file[1] == ':') return file;
  if (!file.empty() && (file[0] == '\\' || file[0] == '/')) return file;
  if (dir.empty()) return file;
  std::string out = dir;
  if (out.back() != '\\' && out.back() != '/') out += '\\';
  return out + file;
}
std::string base_name(const std::string& path) {
  size_t pos = path.find_last_of("\\/");
  return pos == std::string::npos ? path : path.substr(pos + 1);
}

// Build a segment/collection object from bytes. Class decides the
// parser; content sniffing catches mislabeled files with a named
// error instead of a silent empty object.
int load_object_bytes(const void* clsid, const void* iid, const u8* data,
                      size_t size, const std::string& name,
                      const std::string& file, void** out) {
  *out = nullptr;
  bool want_segment = guid_eq(clsid, k_clsid_segment);
  bool want_collection = guid_eq(clsid, k_clsid_collection);
  if (!want_segment && !want_collection) {
    for (named_class& cls : g_named_classes) {
      if (guid_eq(clsid, cls.clsid)) {
        log_line(std::string("trt: DirectMusic loader load of CLSID_") +
                 cls.name +
                 " -> E_NOTIMPL (style/band/script/song unsupported "
                 "(silent))");
        return E_NOTIMPL_;
      }
    }
    return score_unsupported(
        "IDirectMusicLoader8 load (unknown object class)");
  }
  std::string err;
  DmObj* obj = nullptr;
  if (want_segment) {
    auto smf = std::make_shared<SmfData>();
    if (!parse_smf(data, size, smf.get(), &err)) {
      log_line("trt: DirectMusic loader segment load failed: " + err +
               " (" + file + ") -> E_FAIL");
      return E_FAIL_;
    }
    obj = new_obj(Kind::Segment, k_segment_vtbl);
    obj->smf = smf;
    obj->seg_length = ticks_to_music(*smf, smf->length_ticks);
    obj->loop_start = 0;
    obj->loop_end = obj->seg_length;
  } else {
    std::shared_ptr<CollectionData> coll;
    if (!parse_dls(data, size, &coll, &err)) {
      log_line("trt: DirectMusic loader collection load failed: " + err +
               " (" + file + ") -> E_FAIL");
      return E_FAIL_;
    }
    obj = new_obj(Kind::Collection, k_collection_vtbl);
    obj->collection = coll;
    cache_collection(coll);
    if (!coll->name.empty() && name.empty()) obj->desc_name = coll->name;
  }
  if (!name.empty()) obj->desc_name = name;
  obj->desc_file = file;
  if (!iid_supported(obj->kind, iid)) {
    com_release(obj);
    return E_NOINTERFACE_;
  }
  void* iface = obj;
  if (guid_eq(iid, k_iid_object)) iface = &obj->object_iface;
  if (guid_eq(iid, k_iid_persist_stream)) iface = &obj->persist_iface;
  *out = iface;
  return S_OK_;
}

void loader_cache_store(DmObj* loader, const std::string& name,
                        const std::string& file, const void* clsid,
                        const void* guid, DmObj* object) {
  if (!loader->cache_enabled) return;
  std::lock_guard<std::mutex> lock(g_loader_cache_mu);
  std::string key = lower_str(name.empty() ? base_name(file) : name);
  for (auto& e : g_loader_cache) {
    if (e.name == key && (!clsid || !e.has_clsid ||
                          memcmp(e.clsid, clsid, 16) == 0)) {
      if (object && e.object != object) {
        if (e.object) com_release(e.object);
        e.object = object;
        com_addref(object);
      }
      if (!file.empty()) e.file = file;
      return;
    }
  }
  CacheEntry e;
  e.name = key;
  e.file = file;
  if (clsid) {
    memcpy(e.clsid, clsid, 16);
    e.has_clsid = true;
  }
  if (guid && !guid_is_null(guid)) {
    memcpy(e.guid, guid, 16);
    e.has_guid = true;
  }
  e.object = object;
  if (object) com_addref(object);
  g_loader_cache.push_back(e);
}

int loader_load_file(DmObj* loader, const void* clsid, const void* iid,
                     const std::string& guest_path, void** out) {
  std::vector<u8> bytes;
  if (!read_guest_file(guest_path, &bytes)) {
    log_line("trt: DirectMusic loader cannot open " + guest_path +
             " -> E_FAIL (file not found in VFS)");
    return E_FAIL_;
  }
  int hr = load_object_bytes(clsid, iid, bytes.data(), bytes.size(),
                             base_name(guest_path), guest_path, out);
  if (hr == S_OK_ && *out) {
    DmObj* obj = validate_any(*out);
    if (obj)
      loader_cache_store(loader, base_name(guest_path), guest_path, clsid,
                         nullptr, obj);
  }
  return hr;
}

int TRT_GUEST_ABI loader_get_object(DmObj* self, void* desc, const void* iid,
                                    void** out) {
  if (out) *out = nullptr;
  if (!desc || !out) return E_INVALIDARG_;
  u8* p = (u8*)desc;
  u32 size = *(u32*)p;
  if (size < 56) return E_INVALIDARG_;
  u32 valid = *(u32*)(p + 4);
  const u8* clsid = (valid & k_obj_class) ? p + 24 : nullptr;
  if (!clsid) return E_INVALIDARG_;
  if (valid & k_obj_url) {
    return score_unsupported(
        "IDirectMusicLoader8::GetObject (URL objects)");
  }
  if (valid & k_obj_memory) {
    if (size < k_desc_memdata_off + sizeof(void*)) return E_INVALIDARG_;
    i64 len = *(i64*)(p + k_desc_memlen_off);
    const u8* mem = *(const u8**)(p + k_desc_memdata_off);
    if (!mem || len <= 0) return E_INVALIDARG_;
    std::string name;
    if (valid & k_obj_name)
      name = wide_to_ascii((u16*)(p + k_desc_name_off), 64);
    int hr = load_object_bytes(clsid, iid, mem, (size_t)len, name, "", out);
    if (hr == S_OK_ && *out && !name.empty()) {
      DmObj* obj = validate_any(*out);
      if (obj)
        loader_cache_store(self, name, "", clsid,
                           (valid & k_obj_object) ? p + 8 : nullptr, obj);
    }
    return hr;
  }
  if (valid & k_obj_stream) {
    return score_unsupported(
        "IDirectMusicLoader8::GetObject (IStream objects; use "
        "DMUS_OBJ_MEMORY or a filename)");
  }
  if (valid & (k_obj_filename | k_obj_fullpath)) {
    std::string file = wide_to_ascii((u16*)(p + k_desc_filename_off), 260);
    if (file.empty()) return E_INVALIDARG_;
    std::string path =
        (valid & k_obj_fullpath) ? file
                                 : join_guest_path(self->search_dir, file);
    return loader_load_file(self, clsid, iid, path, out);
  }
  // Name / GUID lookup in the loader cache.
  std::string name;
  if (valid & k_obj_name)
    name = wide_to_ascii((u16*)(p + k_desc_name_off), 64);
  {
    std::lock_guard<std::mutex> lock(g_loader_cache_mu);
    for (auto& e : g_loader_cache) {
      bool guid_match = (valid & k_obj_object) && e.has_guid &&
                        memcmp(e.guid, p + 8, 16) == 0;
      bool name_match = !name.empty() && e.name == lower_str(name);
      if (!guid_match && !name_match) continue;
      if (e.has_clsid && memcmp(e.clsid, clsid, 16) != 0) continue;
      if (e.object) {
        if (!iid_supported(e.object->kind, iid)) return E_NOINTERFACE_;
        com_addref(e.object);
        *out = e.object;
        if (guid_eq(iid, k_iid_object)) *out = &e.object->object_iface;
        if (guid_eq(iid, k_iid_persist_stream))
          *out = &e.object->persist_iface;
        return S_OK_;
      }
      if (!e.file.empty()) {
        std::string file = e.file;
        // Load outside the cache lock.
        struct Unlock {
          std::mutex& m;
          ~Unlock() { m.unlock(); }
        };
        // Manual unlock: loader_load_file re-enters the cache store.
        g_loader_cache_mu.unlock();
        int hr = loader_load_file(self, clsid, iid, file, out);
        g_loader_cache_mu.lock();
        return hr;
      }
    }
  }
  log_line("trt: DirectMusic GetObject name/GUID not in loader cache "
           "(no GM collection in this runtime) -> E_FAIL");
  return E_FAIL_;
}
int TRT_GUEST_ABI loader_set_object(DmObj* self, void* desc) {
  if (!desc) return E_INVALIDARG_;
  u8* p = (u8*)desc;
  u32 valid = *(u32*)(p + 4);
  const u8* clsid = (valid & k_obj_class) ? p + 24 : nullptr;
  std::string name;
  if (valid & k_obj_name)
    name = wide_to_ascii((u16*)(p + k_desc_name_off), 64);
  std::string file;
  if (valid & (k_obj_filename | k_obj_fullpath))
    file = wide_to_ascii((u16*)(p + k_desc_filename_off), 260);
  if ((valid & k_obj_memory) && clsid) {
    i64 len = *(i64*)(p + k_desc_memlen_off);
    const u8* mem = *(const u8**)(p + k_desc_memdata_off);
    if (!mem || len <= 0) return E_INVALIDARG_;
    void* obj = nullptr;
    const void* iid = guid_eq(clsid, k_clsid_segment)
                          ? (const void*)k_iid_segment8
                          : (const void*)k_iid_collection;
    int hr = load_object_bytes(clsid, iid, mem, (size_t)len, name, file,
                               &obj);
    if (hr != S_OK_) return hr;
    loader_cache_store(self, name, file, clsid,
                       (valid & k_obj_object) ? p + 8 : nullptr,
                       (DmObj*)obj);
    com_release((DmObj*)obj);
    return S_OK_;
  }
  if (name.empty() && file.empty()) return E_INVALIDARG_;
  loader_cache_store(self, name, file, clsid,
                     (valid & k_obj_object) ? p + 8 : nullptr, nullptr);
  return S_OK_;
}
int TRT_GUEST_ABI loader_set_search_directory(DmObj* self, const void*,
                                              const u16* path, int) {
  if (!path) return E_INVALIDARG_;
  self->search_dir = wide_to_ascii(path, 512);
  return S_OK_;
}
int TRT_GUEST_ABI loader_scan_directory(DmObj* self, const void* clsid,
                                        const u16* extension,
                                        const u16* scan_file) {
  std::string ext = extension ? lower_str(wide_to_ascii(extension, 64)) : "";
  if (!ext.empty() && ext[0] == '*') ext = ext.substr(1);
  if (!ext.empty() && ext[0] != '.') ext = "." + ext;
  // Resolve the search directory to a host directory through the VFS.
  std::string dir = self->search_dir.empty() ? "C:\\" : self->search_dir;
  std::vector<u16> wide(dir.size() + 2);
  for (size_t i = 0; i < dir.size(); ++i) wide[i] = (u16)(u8)dir[i];
  wide[dir.size()] = 0;
  char host[1024];
  std::string host_dir = dir;
  if (trt_vfs_resolve_utf16_rw(wide.data(), 0, host, sizeof(host)) == 0)
    host_dir = host;
  DIR* d = opendir(host_dir.c_str());
  if (!d) {
    log_line("trt: DirectMusic ScanDirectory cannot open " + dir +
             " -> E_FAIL");
    return E_FAIL_;
  }
  int found = 0;
  while (dirent* ent = readdir(d)) {
    std::string name = ent->d_name;
    if (name == "." || name == "..") continue;
    if (!ext.empty()) {
      std::string low = lower_str(name);
      if (low.size() < ext.size() ||
          low.compare(low.size() - ext.size(), ext.size(), ext) != 0)
        continue;
    }
    loader_cache_store(self, name, join_guest_path(dir, name), clsid,
                       nullptr, nullptr);
    ++found;
  }
  closedir(d);
  (void)scan_file;  // scan-file persistence not implemented; cache is live
  return found ? S_OK_ : S_FALSE_;
}
int TRT_GUEST_ABI loader_cache_object(DmObj* self, void* object) {
  DmObj* obj = validate_any(object);
  if (!obj) return E_INVALIDARG_;
  const u8* clsid = obj->kind == Kind::Segment ? k_clsid_segment
                                               : k_clsid_collection;
  loader_cache_store(self, obj->desc_name, obj->desc_file, clsid, nullptr,
                     obj);
  return S_OK_;
}
int TRT_GUEST_ABI loader_release_object(DmObj*, void* object) {
  DmObj* obj = validate_any(object);
  if (!obj) return E_INVALIDARG_;
  std::lock_guard<std::mutex> lock(g_loader_cache_mu);
  for (auto& e : g_loader_cache) {
    if (e.object == obj) {
      com_release(e.object);
      e.object = nullptr;
    }
  }
  return S_OK_;
}
int TRT_GUEST_ABI loader_clear_cache(DmObj*, const void* clsid) {
  std::lock_guard<std::mutex> lock(g_loader_cache_mu);
  for (auto it = g_loader_cache.begin(); it != g_loader_cache.end();) {
    if (clsid && it->has_clsid && memcmp(it->clsid, clsid, 16) != 0) {
      ++it;
      continue;
    }
    if (it->object) com_release(it->object);
    it = g_loader_cache.erase(it);
  }
  return S_OK_;
}
int TRT_GUEST_ABI loader_enable_cache(DmObj* self, const void*, int enable) {
  self->cache_enabled = enable != 0;
  return S_OK_;
}
int TRT_GUEST_ABI loader_enum_object(DmObj*, const void* clsid, u32 index,
                                     void* desc) {
  if (!desc) return E_POINTER_;
  if (*(u32*)desc < 56) return E_INVALIDARG_;
  std::lock_guard<std::mutex> lock(g_loader_cache_mu);
  u32 seen = 0;
  for (auto& e : g_loader_cache) {
    if (clsid && e.has_clsid && memcmp(e.clsid, clsid, 16) != 0) continue;
    if (seen++ != index) continue;
    u8* p = (u8*)desc;
    u32 size = *(u32*)p;
    memset(p + 4, 0, std::min<u32>(size, 856) - 4);
    u32 valid = 0;
    if (e.has_clsid && size >= 40) {
      memcpy(p + 24, e.clsid, 16);
      valid |= k_obj_class;
    }
    if (e.has_guid && size >= 24) {
      memcpy(p + 8, e.guid, 16);
      valid |= k_obj_object;
    }
    if (!e.name.empty() && size >= k_desc_name_off + 2) {
      ascii_to_wide(e.name, (u16*)(p + k_desc_name_off),
                    std::min<size_t>(64, (size - k_desc_name_off) / 2));
      valid |= k_obj_name;
    }
    if (!e.file.empty() && size >= k_desc_filename_off + 2) {
      ascii_to_wide(e.file, (u16*)(p + k_desc_filename_off),
                    std::min<size_t>(260, (size - k_desc_filename_off) / 2));
      valid |= k_obj_filename | k_obj_fullpath;
    }
    *(u32*)(p + 4) = valid;
    return S_OK_;
  }
  return S_FALSE_;
}
int TRT_GUEST_ABI loader_collect_garbage(DmObj*) {
  std::lock_guard<std::mutex> lock(g_loader_cache_mu);
  for (auto& e : g_loader_cache) {
    if (e.object && e.object->ref.load() <= 1) {
      com_release(e.object);
      e.object = nullptr;
    }
  }
  return S_OK_;
}
int TRT_GUEST_ABI loader_release_object_by_unknown(DmObj* self,
                                                   void* object) {
  return loader_release_object(self, object);
}
int TRT_GUEST_ABI loader_load_object_from_file(DmObj* self,
                                               const void* clsid,
                                               const void* iid,
                                               const u16* path, void** out) {
  if (out) *out = nullptr;
  if (!path || !out) return E_INVALIDARG_;
  std::string file = wide_to_ascii(path, 512);
  std::string guest = join_guest_path(self->search_dir, file);
  return loader_load_file(self, clsid, iid, guest, out);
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

// ---- IDirectMusicComposer8 (style composition: parked named) ----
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
      guid_eq(clsid, k_clsid_loader) || guid_eq(clsid, k_clsid_composer) ||
      guid_eq(clsid, k_clsid_segment) || guid_eq(clsid, k_clsid_collection))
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
int TRT_GUEST_ABI dmusic_direct_music_create(const void* guid, void** out,
                                             void* /*outer*/) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  if (guid && !guid_is_null(guid) &&
      !guid_eq(guid, k_guid_synth_default)) {
    return score_unsupported(
        "DirectMusicCreate (foreign port GUID; only the Tiramisu DLS "
        "software synth exists here)");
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
  trt_ole_register_class(k_clsid_segment, &shell_factory,
                         (void*)k_clsid_segment);
  trt_ole_register_class(k_clsid_collection, &shell_factory,
                         (void*)k_clsid_collection);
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

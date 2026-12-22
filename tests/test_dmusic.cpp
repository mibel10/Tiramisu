// tiramisu/tests/test_dmusic.cpp
// DirectMusic DLS synth + SMF segment playback, proven offline through
// the actual vtables with synthesized SMF/DLS fixtures (no game files):
// loader file/memory load, collection/instrument enumeration and
// download, PlaySegment captured-PCM assertions (non-silent, pitch,
// duration, envelope), tempo-map timing, master tempo/volume, stop,
// and honest named failure for missing instruments / unsupported
// audiopaths / style composition.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_audio.h"
#include "../src/trt/bridge_ole.h"
#include "../src/trt/bridge_dmusic.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mutex>
#include <string>
#include <vector>

static int g_failures = 0;
static int g_checks = 0;
#define CHECK(cond, msg)                                        \
  do {                                                          \
    ++g_checks;                                                 \
    if (!(cond)) {                                              \
      ++g_failures;                                             \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);            \
    }                                                           \
  } while (0)

#define GUID_BYTES(a, b, c, d, e, f, g, h, i, j, k)                          \
  {                                                                           \
    (u8)((a) & 0xFF), (u8)(((a) >> 8) & 0xFF), (u8)(((a) >> 16) & 0xFF),      \
        (u8)(((a) >> 24) & 0xFF), (u8)((b) & 0xFF), (u8)(((b) >> 8) & 0xFF), \
        (u8)((c) & 0xFF), (u8)(((c) >> 8) & 0xFF), (u8)(d), (u8)(e),         \
        (u8)(f), (u8)(g), (u8)(h), (u8)(i), (u8)(j), (u8)(k)                  \
  }
#define DM_GUID(a) \
  GUID_BYTES(a, 0xB39B, 0x11D1, 0x87, 0x04, 0x00, 0x60, 0x08, 0x93, 0xB1, 0xBD)

static const u8 k_clsid_directmusic[16] =
    GUID_BYTES(0x636B9F10, 0x0C7D, 0x11D1, 0x95, 0xB2, 0x00, 0x20, 0xAF, 0xDC,
               0x74, 0x21);
static const u8 k_clsid_performance[16] = DM_GUID(0xD2AC2881);
static const u8 k_clsid_segment[16] = DM_GUID(0xD2AC2882);
static const u8 k_clsid_style[16] = DM_GUID(0xD2AC288A);
static const u8 k_clsid_composer[16] = DM_GUID(0xD2AC2890);
static const u8 k_clsid_loader[16] = DM_GUID(0xD2AC2892);
static const u8 k_clsid_collection[16] =
    GUID_BYTES(0x480FF4B0, 0x28B2, 0x11D1, 0xBE, 0xF7, 0x00, 0xC0, 0x4F, 0xBF,
               0x8F, 0xEF);
static const u8 k_iid_iunknown[16] =
    GUID_BYTES(0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46);
static const u8 k_iid_directmusic8[16] =
    GUID_BYTES(0x2D3629F7, 0x813D, 0x4939, 0x85, 0x08, 0xF0, 0x5C, 0x6B, 0x75,
               0xFD, 0x97);
static const u8 k_iid_performance[16] =
    GUID_BYTES(0x07D43D03, 0x6523, 0x11D2, 0x87, 0x1D, 0x00, 0x60, 0x08, 0x93,
               0xB1, 0xBD);
static const u8 k_iid_performance8[16] =
    GUID_BYTES(0x679C4137, 0xC62E, 0x4147, 0xB2, 0xB4, 0x9D, 0x56, 0x9A, 0xCB,
               0x25, 0x4C);
static const u8 k_iid_loader8[16] =
    GUID_BYTES(0x19E7C08C, 0x0A44, 0x4E6A, 0xA1, 0x16, 0x59, 0x5A, 0x7C, 0xD5,
               0xDE, 0x8C);
static const u8 k_iid_composer[16] = DM_GUID(0xD2AC28BF);
static const u8 k_iid_segment8[16] =
    GUID_BYTES(0xC6784488, 0x41A3, 0x418F, 0xAA, 0x15, 0xB3, 0x50, 0x93, 0xBA,
               0x42, 0xD4);
static const u8 k_iid_collection[16] = DM_GUID(0xD2AC287C);
static const u8 k_iid_instrument[16] = DM_GUID(0xD2AC287D);
static const u8 k_iid_port[16] =
    GUID_BYTES(0x08F2D8C9, 0x37C2, 0x11D2, 0xB9, 0xF9, 0x00, 0x00, 0xF8, 0x75,
               0xAC, 0x12);
static const u8 k_iid_audiopath[16] =
    GUID_BYTES(0xC87631F5, 0x23BE, 0x4986, 0x88, 0x36, 0x05, 0x83, 0x2F, 0xCC,
               0x48, 0xF9);
static const u8 k_guid_synth_default[16] =
    GUID_BYTES(0x26BB9432, 0x45FE, 0x48D3, 0xA3, 0x75, 0x24, 0x72, 0xC5, 0xE3,
               0xE7, 0x86);
static const u8 k_guid_master_tempo[16] = DM_GUID(0xD2AC28B0);
static const u8 k_guid_master_volume[16] = DM_GUID(0xD2AC28B1);
static const u8 k_guid_standard_midi[16] =
    GUID_BYTES(0x06621075, 0xE92E, 0x11D1, 0xA8, 0xC5, 0x00, 0xC0, 0x4F, 0xA3,
               0x72, 0x6E);
static const u8 k_iid_bogus[16] =
    GUID_BYTES(0xDEADBEEF, 0x1234, 0x5678, 1, 2, 3, 4, 5, 6, 7, 8);

struct ComObj {
  const void* const* vtbl;
};
template <typename F>
static F slot(void* obj, int index) {
  return (F)((ComObj*)obj)->vtbl[index];
}
typedef int (TRT_GUEST_ABI *FnQI)(void*, const void*, void**);
typedef u32 (TRT_GUEST_ABI *FnRef)(void*);
static void release_obj(void* o) {
  if (o) slot<FnRef>(o, 2)(o);
}
static std::vector<u16> wide(const char* s) {
  std::vector<u16> w;
  for (; *s; ++s) w.push_back((u16)(u8)*s);
  w.push_back(0);
  return w;
}

// ---- captured host PCM ----
static std::mutex g_cap_mu;
static std::vector<i16> g_cap;
static u32 g_cap_rate = 0, g_cap_channels = 0, g_cap_bps = 0;
static int capture_hook(u64, const void* pcm, u32 bytes, u32 rate,
                        u32 channels, u32 bps, u32, float, void*) {
  std::lock_guard<std::mutex> lock(g_cap_mu);
  const i16* s = (const i16*)pcm;
  g_cap.insert(g_cap.end(), s, s + bytes / 2);
  g_cap_rate = rate;
  g_cap_channels = channels;
  g_cap_bps = bps;
  return 1;
}
static void cap_clear() {
  std::lock_guard<std::mutex> lock(g_cap_mu);
  g_cap.clear();
}
static size_t cap_frames() {
  std::lock_guard<std::mutex> lock(g_cap_mu);
  return g_cap.size() / 2;
}
static std::vector<i16> cap_snapshot() {
  std::lock_guard<std::mutex> lock(g_cap_mu);
  return g_cap;
}
static double rms_window(const std::vector<i16>& pcm, double t0, double t1) {
  size_t a = (size_t)(t0 * 44100), b = (size_t)(t1 * 44100);
  if (b > pcm.size() / 2) b = pcm.size() / 2;
  if (a >= b) return 0;
  double sum = 0;
  for (size_t i = a; i < b; ++i) {
    double v = pcm[i * 2] / 32768.0;
    sum += v * v;
  }
  return sqrt(sum / (b - a));
}
static double pitch_window(const std::vector<i16>& pcm, double t0, double t1) {
  size_t a = (size_t)(t0 * 44100), b = (size_t)(t1 * 44100);
  if (b > pcm.size() / 2) b = pcm.size() / 2;
  int crossings = 0;
  for (size_t i = a + 1; i < b; ++i) {
    if ((pcm[(i - 1) * 2] < 0) != (pcm[i * 2] < 0)) ++crossings;
  }
  return crossings / 2.0 / (t1 - t0);
}

// ---- fixture builders ----
static void put_tag(std::vector<u8>* v, const char* tag) {
  v->insert(v->end(), tag, tag + 4);
}
static void put_u16(std::vector<u8>* v, u16 x) {
  v->push_back((u8)x);
  v->push_back((u8)(x >> 8));
}
static void put_u32(std::vector<u8>* v, u32 x) {
  v->push_back((u8)x);
  v->push_back((u8)(x >> 8));
  v->push_back((u8)(x >> 16));
  v->push_back((u8)(x >> 24));
}
static void put_chunk(std::vector<u8>* v, const char* tag,
                      const std::vector<u8>& payload) {
  put_tag(v, tag);
  put_u32(v, (u32)payload.size());
  v->insert(v->end(), payload.begin(), payload.end());
  if (payload.size() & 1) v->push_back(0);
}
static void put_list(std::vector<u8>* v, const char* type,
                     const std::vector<u8>& payload) {
  std::vector<u8> body;
  put_tag(&body, type);
  body.insert(body.end(), payload.begin(), payload.end());
  put_chunk(v, "LIST", body);
}
static std::vector<u8> bytes_of(const char* s) {
  return std::vector<u8>(s, s + strlen(s) + 1);
}

// One instrument (bank 0, program 0), one full-range region, looped
// 440Hz sine at unity note 69, EG attack 10ms decay 100ms sustain 50%
// release 100ms.
static std::vector<u8> make_dls() {
  const int frames = 44100;
  std::vector<u8> fmt;
  put_u16(&fmt, 1);      // PCM
  put_u16(&fmt, 1);      // mono
  put_u32(&fmt, 44100);  // rate
  put_u32(&fmt, 88200);  // byte rate
  put_u16(&fmt, 2);      // block align
  put_u16(&fmt, 16);     // bits
  std::vector<u8> data;
  for (int i = 0; i < frames; ++i) {
    double v = sin(2.0 * 3.141592653589793 * 440.0 * i / 44100.0);
    put_u16(&data, (u16)(i16)(v * 26000));
  }
  std::vector<u8> wave;
  put_chunk(&wave, "fmt ", fmt);
  put_chunk(&wave, "data", data);
  std::vector<u8> wvpl;
  put_list(&wvpl, "wave", wave);

  std::vector<u8> rgnh;
  put_u16(&rgnh, 0); put_u16(&rgnh, 127);   // key range
  put_u16(&rgnh, 0); put_u16(&rgnh, 127);   // velocity range
  put_u16(&rgnh, 0); put_u16(&rgnh, 0); put_u16(&rgnh, 0);
  std::vector<u8> wsmp;
  put_u32(&wsmp, 20);       // cbSize
  put_u16(&wsmp, 69);       // unity note A4
  put_u16(&wsmp, 0);        // fine tune cents
  put_u32(&wsmp, 0);        // attenuation centibels
  put_u32(&wsmp, 0);        // options
  put_u32(&wsmp, 1);        // loop count
  put_u32(&wsmp, 16);       // loop cbSize
  put_u32(&wsmp, 0);        // loop type forward
  put_u32(&wsmp, 0);        // loop start
  put_u32(&wsmp, frames);   // loop length
  std::vector<u8> wlnk;
  put_u16(&wlnk, 0); put_u16(&wlnk, 0); put_u32(&wlnk, 0); put_u32(&wlnk, 0);
  auto connection = [](std::vector<u8>* v, u16 dest, i32 scale) {
    put_u16(v, 0);     // source none
    put_u16(v, 0);     // control none
    put_u16(v, dest);
    put_u16(v, 0);     // transform none
    put_u32(v, (u32)scale);
  };
  std::vector<u8> art;
  put_u32(&art, 8);
  put_u32(&art, 4);
  connection(&art, 0x0206, -7973);  // EG1 attack ~10ms
  connection(&art, 0x0207, -3986);  // EG1 decay ~100ms
  connection(&art, 0x020A, 500);    // EG1 sustain 50%
  connection(&art, 0x0209, -3986);  // EG1 release ~100ms
  std::vector<u8> lart;
  put_chunk(&lart, "art1", art);

  std::vector<u8> rgn;
  put_chunk(&rgn, "rgnh", rgnh);
  put_chunk(&rgn, "wsmp", wsmp);
  put_chunk(&rgn, "wlnk", wlnk);
  put_list(&rgn, "lart", lart);
  std::vector<u8> lrgn;
  put_list(&lrgn, "rgn ", rgn);
  std::vector<u8> insh;
  put_u32(&insh, 1);  // regions
  put_u32(&insh, 0);  // bank
  put_u32(&insh, 0);  // program
  std::vector<u8> info;
  put_chunk(&info, "INAM", bytes_of("TestInst"));
  std::vector<u8> ins;
  put_chunk(&ins, "insh", insh);
  put_list(&ins, "lrgn", lrgn);
  put_list(&ins, "INFO", info);
  std::vector<u8> lins;
  put_list(&lins, "ins ", ins);
  std::vector<u8> coll_info;
  put_chunk(&coll_info, "INAM", bytes_of("Test Collection"));

  std::vector<u8> body;
  put_tag(&body, "DLS ");
  put_list(&body, "lins", lins);
  put_list(&body, "wvpl", wvpl);
  put_list(&body, "INFO", coll_info);
  std::vector<u8> out;
  put_tag(&out, "RIFF");
  put_u32(&out, (u32)body.size());
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

static void put_vlq(std::vector<u8>* v, u32 x) {
  u8 buf[5];
  int n = 0;
  buf[n++] = (u8)(x & 0x7F);
  x >>= 7;
  while (x) {
    buf[n++] = (u8)((x & 0x7F) | 0x80);
    x >>= 7;
  }
  for (int i = n - 1; i >= 0; --i) v->push_back(buf[i]);
}
static void put_be16(std::vector<u8>* v, u16 x) {
  v->push_back((u8)(x >> 8));
  v->push_back((u8)x);
}
static void put_be32(std::vector<u8>* v, u32 x) {
  v->push_back((u8)(x >> 24));
  v->push_back((u8)(x >> 16));
  v->push_back((u8)(x >> 8));
  v->push_back((u8)x);
}
static std::vector<u8> wrap_smf(const std::vector<u8>& track) {
  std::vector<u8> out;
  put_tag(&out, "MThd");
  put_be32(&out, 6);
  put_be16(&out, 0);    // format 0
  put_be16(&out, 1);    // tracks
  put_be16(&out, 480);  // PPQ
  put_tag(&out, "MTrk");
  put_be32(&out, (u32)track.size());
  out.insert(out.end(), track.begin(), track.end());
  return out;
}
static void ev_tempo(std::vector<u8>* t, u32 delta, u32 us) {
  put_vlq(t, delta);
  t->push_back(0xFF); t->push_back(0x51); t->push_back(3);
  t->push_back((u8)(us >> 16)); t->push_back((u8)(us >> 8));
  t->push_back((u8)us);
}
static void ev_end(std::vector<u8>* t, u32 delta) {
  put_vlq(t, delta);
  t->push_back(0xFF); t->push_back(0x2F); t->push_back(0);
}
// 120 BPM, program P, A4 on at 0, off at 480, end at 960 (1.0s total).
static std::vector<u8> make_smf_basic(u8 program) {
  std::vector<u8> t;
  ev_tempo(&t, 0, 500000);
  put_vlq(&t, 0); t.push_back(0xC0); t.push_back(program);
  put_vlq(&t, 0); t.push_back(0x90); t.push_back(69); t.push_back(127);
  put_vlq(&t, 480); t.push_back(0x80); t.push_back(69); t.push_back(0);
  ev_end(&t, 480);
  return wrap_smf(t);
}
// Tempo change: A4 0..480 at 120BPM (0.5s), then 240BPM, E5 480..960
// (0.25s), end 1440 (0.25s tail) = 1.0s total, not 1.5s.
static std::vector<u8> make_smf_tempo() {
  std::vector<u8> t;
  ev_tempo(&t, 0, 500000);
  put_vlq(&t, 0); t.push_back(0xC0); t.push_back(0);
  put_vlq(&t, 0); t.push_back(0x90); t.push_back(69); t.push_back(127);
  put_vlq(&t, 480); t.push_back(0x80); t.push_back(69); t.push_back(0);
  ev_tempo(&t, 0, 250000);
  put_vlq(&t, 0); t.push_back(0x90); t.push_back(76); t.push_back(127);
  put_vlq(&t, 480); t.push_back(0x80); t.push_back(76); t.push_back(0);
  ev_end(&t, 480);
  return wrap_smf(t);
}
static bool write_file(const std::string& path, const std::vector<u8>& data) {
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return false;
  bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
  fclose(f);
  return ok;
}

int main() {
  trt_bridge_register_ole();
  trt_bridge_register_dmusic();
  trt_bridge_register_dmusic();  // idempotent
  trt_audio_set_voice_hook(&capture_hook, nullptr);

  const int S_OK_ = 0, S_FALSE_ = 1;
  const int E_NOTIMPL_ = (int)0x80004001;
  const int E_NOINTERFACE_ = (int)0x80004002;
  const int E_FAIL_ = (int)0x80004005;
  const int E_INVALIDARG_ = (int)0x80070057;
  const int REGDB_ = (int)0x80040154;

  typedef int (TRT_GUEST_ABI *FnPlay)(void*, void*, u32, i64, void**);
  typedef int (TRT_GUEST_ABI *FnIsPlaying)(void*, void*, void*);
  typedef int (TRT_GUEST_ABI *FnStop)(void*, void*, void*, i64, u32);
  typedef int (TRT_GUEST_ABI *FnLoadFile)(void*, const void*, const void*,
                                          const u16*, void**);
  typedef int (TRT_GUEST_ABI *FnGetObject)(void*, void*, const void*, void**);
  typedef int (TRT_GUEST_ABI *FnGlobal)(void*, const void*, void*, u32);

  auto wait_done = [](void* perf, void* seg, int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 10) {
      if (slot<FnIsPlaying>(perf, 14)(perf, seg, nullptr) == S_FALSE_)
        return true;
      usleep(10000);
    }
    return false;
  };
  auto load_memory = [&](void* loader, const u8* clsid, const u8* iid,
                         const std::vector<u8>& bytes, void** out) {
    static u8 desc[856];
    memset(desc, 0, sizeof(desc));
    *(u32*)desc = sizeof(desc);
    *(u32*)(desc + 4) = 0x2 | 0x200;  // CLASS | MEMORY
    memcpy(desc + 24, clsid, 16);
    *(i64*)(desc + 832) = (i64)bytes.size();
    *(const u8**)(desc + 840) = bytes.data();
    return slot<FnGetObject>(loader, 3)(loader, desc, iid, out);
  };

  // --- Performance8 via real CoCreateInstance routing ---
  void* perf = nullptr;
  int hr = ole_CoCreateInstance(k_clsid_performance, nullptr, 1,
                                k_iid_performance8, &perf);
  CHECK(hr == S_OK_ && perf, "CoCreate Performance8 succeeds");
  void* perf_base = nullptr;
  hr = slot<FnQI>(perf, 0)(perf, k_iid_performance, &perf_base);
  CHECK(hr == S_OK_ && perf_base == perf, "QI Performance (base) same obj");
  release_obj(perf_base);
  void* bogus = (void*)1;
  hr = slot<FnQI>(perf, 0)(perf, k_iid_bogus, &bogus);
  CHECK(hr == E_NOINTERFACE_ && bogus == nullptr, "QI bogus E_NOINTERFACE");

  // Reverb audiopath: named failure. Dynamic stereo: real.
  typedef int (TRT_GUEST_ABI *FnInitAudio)(void*, void**, void**, void*, u32,
                                           u32, u32, void*);
  void* dm = nullptr;
  void* ds = nullptr;
  hr = slot<FnInitAudio>(perf, 44)(perf, &dm, &ds, nullptr,
                                   1 /*DMUS_APATH_SHARED_STEREOPLUSREVERB*/,
                                   16, 0x3F, nullptr);
  CHECK(hr == E_NOTIMPL_, "InitAudio reverb audiopath E_NOTIMPL");
  hr = slot<FnInitAudio>(perf, 44)(perf, &dm, &ds, nullptr,
                                   8 /*DMUS_APATH_DYNAMIC_STEREO*/, 16,
                                   0x3F, nullptr);
  CHECK(hr == S_OK_ && dm, "InitAudio dynamic stereo succeeds, core back");
  typedef int (TRT_GUEST_ABI *FnGetPath)(void*, void**);
  void* path = nullptr;
  hr = slot<FnGetPath>(perf, 51)(perf, &path);
  CHECK(hr == S_OK_ && path, "GetDefaultAudioPath returns dynamic path");
  void* path_qi = nullptr;
  CHECK(slot<FnQI>(path, 0)(path, k_iid_audiopath, &path_qi) == S_OK_ &&
            path_qi == path,
        "AudioPath QI");
  release_obj(path_qi);
  release_obj(path);

  // Core: one truthful software-synth port.
  typedef int (TRT_GUEST_ABI *FnEnumPort)(void*, u32, void*);
  u8 caps[0x134];
  memset(caps, 0xAA, sizeof(caps));
  *(u32*)caps = sizeof(caps);
  hr = slot<FnEnumPort>(dm, 3)(dm, 0, caps);
  CHECK(hr == S_OK_, "EnumPort(0) succeeds (synth port exists)");
  CHECK((*(u32*)(caps + 4) & 0x1) && (*(u32*)(caps + 4) & 0x4),
        "port caps claim DLS + software synth");
  CHECK(memcmp(caps + 8, k_guid_synth_default, 16) == 0,
        "port caps GUID is synth default");
  CHECK(*(u32*)(caps + 40) == 64, "port caps 64 voices");
  CHECK(*(u32*)(caps + 44) == 2, "port caps 2 audio channels");
  CHECK(slot<FnEnumPort>(dm, 3)(dm, 1, caps) == S_FALSE_,
        "EnumPort(1) S_FALSE (exactly one port)");
  typedef int (TRT_GUEST_ABI *FnGetDefaultPort)(void*, void*);
  u8 guid[16];
  memset(guid, 0xAA, 16);
  hr = slot<FnGetDefaultPort>(dm, 10)(dm, guid);
  CHECK(hr == S_OK_ && memcmp(guid, k_guid_synth_default, 16) == 0,
        "GetDefaultPort returns synth GUID");
  typedef int (TRT_GUEST_ABI *FnCreatePort)(void*, const void*, void*, void**,
                                            void*);
  void* port = nullptr;
  hr = slot<FnCreatePort>(dm, 5)(dm, guid, nullptr, &port, nullptr);
  CHECK(hr == S_OK_ && port, "CreatePort(synth default) succeeds");
  void* port_qi = nullptr;
  CHECK(slot<FnQI>(port, 0)(port, k_iid_port, &port_qi) == S_OK_,
        "Port QI IDirectMusicPort");
  release_obj(port_qi);
  typedef int (TRT_GUEST_ABI *FnGetCaps)(void*, void*);
  memset(caps, 0xAA, sizeof(caps));
  *(u32*)caps = sizeof(caps);
  CHECK(slot<FnGetCaps>(port, 12)(port, caps) == S_OK_ &&
            *(u32*)(caps + 40) == 64,
        "Port::GetCaps matches EnumPort");
  typedef int (TRT_GUEST_ABI *FnGetFormat)(void*, void*, u32*);
  u8 wavefmt[64] = {};
  u32 wavefmt_size = sizeof(wavefmt);
  CHECK(slot<FnGetFormat>(port, 20)(port, wavefmt, &wavefmt_size) == S_OK_ &&
            *(u32*)(wavefmt + 4) == 44100 && *(u16*)(wavefmt + 2) == 2 &&
            *(u16*)(wavefmt + 14) == 16,
        "Port::GetFormat 44.1k stereo 16-bit");
  void* bad_port = (void*)1;
  hr = slot<FnCreatePort>(dm, 5)(dm, k_iid_bogus, nullptr, &bad_port, nullptr);
  CHECK(hr == E_NOTIMPL_ && bad_port == nullptr,
        "CreatePort(foreign GUID) E_NOTIMPL");
  void* dm8 = nullptr;
  hr = slot<FnQI>(dm, 0)(dm, k_iid_directmusic8, &dm8);
  CHECK(hr == S_OK_ && dm8 == dm, "QI IDirectMusic8 same obj");
  release_obj(dm8);
  release_obj(dm);

  // Foreign pointers fail named, never dereferenced.
  int fake_segment = 0;
  void* state = (void*)1;
  hr = slot<FnPlay>(perf, 4)(perf, &fake_segment, 0, 0, &state);
  CHECK(hr == E_INVALIDARG_ && state == nullptr,
        "PlaySegment(foreign) E_INVALIDARG");
  CHECK(slot<FnPlay>(perf, 4)(perf, nullptr, 0, 0, &state) == E_INVALIDARG_,
        "PlaySegment(null) E_INVALIDARG");
  CHECK(slot<FnIsPlaying>(perf, 14)(perf, &fake_segment, nullptr) ==
            E_INVALIDARG_,
        "IsPlaying(foreign) E_INVALIDARG");
  CHECK(slot<FnIsPlaying>(perf, 14)(perf, nullptr, nullptr) == S_FALSE_,
        "IsPlaying nothing S_FALSE");
  typedef int (TRT_GUEST_ABI *FnDownload)(void*, void*, u32, void**, void*,
                                          u32, void**, void*, void*);
  void* downloaded = (void*)1;
  hr = slot<FnDownload>(perf, 29)(perf, &fake_segment, 0, &downloaded,
                                  nullptr, 0, nullptr, nullptr, nullptr);
  CHECK(hr == E_INVALIDARG_ && downloaded == nullptr,
        "DownloadInstrument(foreign) E_INVALIDARG");

  // Prepare time + real reference/music time.
  typedef int (TRT_GUEST_ABI *FnSetMs)(void*, u32);
  typedef int (TRT_GUEST_ABI *FnGetMs)(void*, u32*);
  u32 ms = 0;
  CHECK(slot<FnSetMs>(perf, 7)(perf, 250) == S_OK_, "SetPrepareTime");
  CHECK(slot<FnGetMs>(perf, 8)(perf, &ms) == S_OK_ && ms == 250,
        "GetPrepareTime round-trips");
  typedef int (TRT_GUEST_ABI *FnGetTime)(void*, i64*, i64*);
  i64 rt = 0, mt = -1;
  CHECK(slot<FnGetTime>(perf, 15)(perf, &rt, &mt) == S_OK_ && rt > 0 &&
            mt >= 0,
        "GetTime reference+music real");

  // --- Fixtures on the VFS ---
  char tmpdir_template[] = "/tmp/dmusic-test-XXXXXX";
  char* tmpdir = mkdtemp(tmpdir_template);
  CHECK(tmpdir != nullptr, "mkdtemp fixture dir");
  std::vector<u8> dls = make_dls();
  std::vector<u8> smf = make_smf_basic(0);
  std::vector<u8> smf_missing = make_smf_basic(7);
  std::vector<u8> smf_tempo = make_smf_tempo();
  CHECK(write_file(std::string(tmpdir) + "/collection.dls", dls),
        "write DLS fixture");
  CHECK(write_file(std::string(tmpdir) + "/song.mid", smf),
        "write SMF fixture");
  trt_vfs_mount("c:", tmpdir);

  // --- Loader8 ---
  void* loader = nullptr;
  hr = ole_CoCreateInstance(k_clsid_loader, nullptr, 1, k_iid_loader8,
                            &loader);
  CHECK(hr == S_OK_ && loader, "CoCreate Loader8 succeeds");
  typedef int (TRT_GUEST_ABI *FnSetDir)(void*, const void*, const u16*, int);
  std::vector<u16> dir = wide("C:\\");
  CHECK(slot<FnSetDir>(loader, 5)(loader, nullptr, dir.data(), 0) == S_OK_,
        "SetSearchDirectory stored");
  typedef int (TRT_GUEST_ABI *FnEnumObject)(void*, const void*, u32, void*);
  u8 desc[856] = {};
  *(u32*)desc = sizeof(desc);
  CHECK(slot<FnEnumObject>(loader, 11)(loader, nullptr, 0, desc) == S_FALSE_,
        "EnumObject S_FALSE before any load/scan");
  std::vector<u16> missing = wide("nope.mid");
  void* seg = (void*)1;
  hr = slot<FnLoadFile>(loader, 14)(loader, k_clsid_segment, k_iid_segment8,
                                    missing.data(), &seg);
  CHECK(hr == E_FAIL_ && seg == nullptr, "LoadObjectFromFile missing E_FAIL");
  std::vector<u16> song = wide("song.mid");
  hr = slot<FnLoadFile>(loader, 14)(loader, k_clsid_segment, k_iid_segment8,
                                    song.data(), &seg);
  CHECK(hr == S_OK_ && seg, "LoadObjectFromFile SMF segment succeeds");
  typedef int (TRT_GUEST_ABI *FnGetI64)(void*, i64*);
  i64 length = 0;
  CHECK(slot<FnGetI64>(seg, 3)(seg, &length) == S_OK_ && length == 1536,
        "segment length 1536 music units (2 quarters at 768 PPQ)");

  // No collection loaded yet: playback must fail named, not silent-play.
  cap_clear();
  state = (void*)1;
  hr = slot<FnPlay>(perf, 4)(perf, seg, 0, 0, &state);
  CHECK(hr == E_FAIL_ && state == nullptr,
        "PlaySegment without DLS instrument E_FAIL (no GM set)");
  CHECK(cap_frames() == 0, "no PCM submitted for missing-instrument play");
  typedef int (TRT_GUEST_ABI *FnSegDownload)(void*, void*);
  CHECK(slot<FnSegDownload>(seg, 26)(seg, perf) == E_NOTIMPL_,
        "Segment::Download without collection E_NOTIMPL");

  // Load the collection from file; enumerate + download its instrument.
  std::vector<u16> coll_file = wide("collection.dls");
  void* coll = nullptr;
  hr = slot<FnLoadFile>(loader, 14)(loader, k_clsid_collection,
                                    k_iid_collection, coll_file.data(), &coll);
  CHECK(hr == S_OK_ && coll, "LoadObjectFromFile DLS collection succeeds");
  typedef int (TRT_GUEST_ABI *FnEnumInst)(void*, u32, u32*, u16*, u32);
  u32 patch = 0xFFFFFFFF;
  u16 inst_name[64] = {};
  CHECK(slot<FnEnumInst>(coll, 4)(coll, 0, &patch, inst_name, 64) == S_OK_ &&
            patch == 0 && inst_name[0] == 'T',
        "EnumInstrument(0) patch 0 named");
  CHECK(slot<FnEnumInst>(coll, 4)(coll, 1, &patch, inst_name, 64) == S_FALSE_,
        "EnumInstrument(1) S_FALSE");
  typedef int (TRT_GUEST_ABI *FnGetInst)(void*, u32, void**);
  void* inst = nullptr;
  CHECK(slot<FnGetInst>(coll, 3)(coll, 0, &inst) == S_OK_ && inst,
        "GetInstrument(0) succeeds");
  void* inst_qi = nullptr;
  CHECK(slot<FnQI>(inst, 0)(inst, k_iid_instrument, &inst_qi) == S_OK_,
        "Instrument QI");
  release_obj(inst_qi);
  typedef int (TRT_GUEST_ABI *FnGetPatch)(void*, u32*);
  patch = 0xFFFFFFFF;
  CHECK(slot<FnGetPatch>(inst, 3)(inst, &patch) == S_OK_ && patch == 0,
        "Instrument::GetPatch 0");
  void* no_inst = (void*)1;
  CHECK(slot<FnGetInst>(coll, 3)(coll, 12345, &no_inst) == E_FAIL_ &&
            no_inst == nullptr,
        "GetInstrument(unknown patch) E_FAIL");
  downloaded = nullptr;
  hr = slot<FnDownload>(perf, 29)(perf, inst, 0, &downloaded, nullptr, 0,
                                  nullptr, nullptr, nullptr);
  CHECK(hr == S_OK_ && downloaded, "DownloadInstrument succeeds");
  release_obj(downloaded);
  // Port download route too.
  void* port_downloaded = nullptr;
  CHECK(slot<FnDownload>(port, 7)(port, inst, 0, &port_downloaded, nullptr, 0,
                                  nullptr, nullptr, nullptr) == S_OK_ &&
            port_downloaded,
        "Port::DownloadInstrument succeeds");
  release_obj(port_downloaded);
  release_obj(inst);

  // Segment timing state + SetParam.
  typedef int (TRT_GUEST_ABI *FnSetParam)(void*, const void*, u32, u32, i64,
                                          void*);
  CHECK(slot<FnSetParam>(seg, 19)(seg, k_guid_standard_midi, 0, 0, 0,
                                  nullptr) == S_OK_,
        "SetParam GUID_StandardMIDIFile");
  CHECK(slot<FnSegDownload>(seg, 26)(seg, perf) == S_OK_,
        "Segment::Download with collection succeeds");
  typedef int (TRT_GUEST_ABI *FnClone)(void*, i64, i64, void**);
  void* clone = nullptr;
  CHECK(slot<FnClone>(seg, 13)(seg, 0, 0, &clone) == S_OK_ && clone,
        "Segment::Clone succeeds");
  i64 clone_length = 0;
  CHECK(slot<FnGetI64>(clone, 3)(clone, &clone_length) == S_OK_ &&
            clone_length == 1536,
        "clone preserves length");
  release_obj(clone);

  // --- Play: captured PCM assertions ---
  cap_clear();
  state = nullptr;
  hr = slot<FnPlay>(perf, 4)(perf, seg, 0, 0, &state);
  CHECK(hr == S_OK_ && state, "PlaySegment succeeds with DLS instrument");
  CHECK(slot<FnIsPlaying>(perf, 14)(perf, seg, nullptr) == S_OK_,
        "IsPlaying true during playback");
  typedef int (TRT_GUEST_ABI *FnStateSeg)(void*, void**);
  void* state_seg = nullptr;
  CHECK(slot<FnStateSeg>(state, 4)(state, &state_seg) == S_OK_ &&
            state_seg == seg,
        "SegmentState::GetSegment");
  release_obj(state_seg);
  CHECK(wait_done(perf, seg, 5000), "playback finishes");
  release_obj(state);
  std::vector<i16> pcm = cap_snapshot();
  size_t frames = pcm.size() / 2;
  printf("basic play: %zu frames rate=%u ch=%u bps=%u rms=%.3f pitch=%.1f\n",
         frames, g_cap_rate, g_cap_channels, g_cap_bps,
         rms_window(pcm, 0.1, 0.4), pitch_window(pcm, 0.1, 0.4));
  CHECK(g_cap_rate == 44100 && g_cap_channels == 2 && g_cap_bps == 2,
        "captured PCM 44.1k stereo 16-bit");
  CHECK(frames > 40000 && frames < 50000,
        "captured duration ~1.0s at 120 BPM");
  CHECK(rms_window(pcm, 0.1, 0.4) > 0.05, "captured PCM non-silent");
  double pitch = pitch_window(pcm, 0.1, 0.4);
  CHECK(pitch > 420 && pitch < 460, "captured pitch ~440Hz (A4)");
  CHECK(rms_window(pcm, 0.02, 0.08) > rms_window(pcm, 0.3, 0.45),
        "envelope decays from peak to sustain");
  CHECK(rms_window(pcm, 0.3, 0.45) > 0.03, "sustain level audible");
  CHECK(rms_window(pcm, 0.75, 0.95) < 0.01,
        "release tail silent after note-off");
  double baseline_rms = rms_window(pcm, 0.1, 0.4);

  // --- Tempo-map timing via memory load ---
  void* tempo_seg = nullptr;
  hr = load_memory(loader, k_clsid_segment, k_iid_segment8, smf_tempo,
                   &tempo_seg);
  CHECK(hr == S_OK_ && tempo_seg, "GetObject memory SMF succeeds");
  length = 0;
  CHECK(slot<FnGetI64>(tempo_seg, 3)(tempo_seg, &length) == S_OK_ &&
            length == 2304,
        "tempo segment length 2304 music units");
  cap_clear();
  state = nullptr;
  hr = slot<FnPlay>(perf, 4)(perf, tempo_seg, 0, 0, &state);
  CHECK(hr == S_OK_ && state, "PlaySegment tempo-change segment");
  CHECK(wait_done(perf, tempo_seg, 5000), "tempo playback finishes");
  release_obj(state);
  pcm = cap_snapshot();
  frames = pcm.size() / 2;
  printf("tempo play: %zu frames rms2=%.3f tail=%.4f\n", frames,
         rms_window(pcm, 0.55, 0.7), rms_window(pcm, 0.88, 0.98));
  CHECK(frames > 40000 && frames < 50000,
        "tempo change halves second half (1.0s, not 1.5s)");
  CHECK(rms_window(pcm, 0.55, 0.7) > 0.05,
        "second note sounds after tempo change");
  CHECK(rms_window(pcm, 0.88, 0.98) < 0.01,
        "silent after second note release");
  release_obj(tempo_seg);

  // --- Missing instrument (program 7) fails named at download+play ---
  void* missing_seg = nullptr;
  hr = load_memory(loader, k_clsid_segment, k_iid_segment8, smf_missing,
                   &missing_seg);
  CHECK(hr == S_OK_ && missing_seg, "GetObject missing-program SMF loads");
  CHECK(slot<FnSegDownload>(missing_seg, 26)(missing_seg, perf) == E_FAIL_,
        "Segment::Download missing instrument E_FAIL");
  cap_clear();
  state = (void*)1;
  hr = slot<FnPlay>(perf, 4)(perf, missing_seg, 0, 0, &state);
  CHECK(hr == E_FAIL_ && state == nullptr,
        "PlaySegment missing instrument E_FAIL");
  CHECK(cap_frames() == 0, "no PCM for missing-instrument segment");
  release_obj(missing_seg);

  // --- Master tempo / volume scale the render ---
  float tempo = 2.0f;
  CHECK(slot<FnGlobal>(perf, 34)(perf, k_guid_master_tempo, &tempo, 4) ==
            S_OK_,
        "SetGlobalParam master tempo");
  cap_clear();
  state = nullptr;
  hr = slot<FnPlay>(perf, 4)(perf, seg, 0, 0, &state);
  CHECK(hr == S_OK_, "PlaySegment at master tempo 2x");
  CHECK(wait_done(perf, seg, 5000), "master-tempo playback finishes");
  release_obj(state);
  frames = cap_frames();
  printf("master tempo 2x: %zu frames\n", frames);
  CHECK(frames > 18000 && frames < 28000, "master tempo 2x halves duration");
  tempo = 1.0f;
  slot<FnGlobal>(perf, 34)(perf, k_guid_master_tempo, &tempo, 4);
  i32 volume_cb = -2000;
  CHECK(slot<FnGlobal>(perf, 34)(perf, k_guid_master_volume, &volume_cb, 4) ==
            S_OK_,
        "SetGlobalParam master volume");
  cap_clear();
  state = nullptr;
  hr = slot<FnPlay>(perf, 4)(perf, seg, 0, 0, &state);
  CHECK(hr == S_OK_, "PlaySegment at master volume -20dB");
  CHECK(wait_done(perf, seg, 5000), "master-volume playback finishes");
  release_obj(state);
  pcm = cap_snapshot();
  double quiet_rms = rms_window(pcm, 0.1, 0.4);
  printf("master volume: rms %.3f vs baseline %.3f\n", quiet_rms,
         baseline_rms);
  CHECK(quiet_rms > 0.001 && quiet_rms < baseline_rms * 0.25,
        "master volume scales amplitude down");
  volume_cb = 0;
  slot<FnGlobal>(perf, 34)(perf, k_guid_master_volume, &volume_cb, 4);

  // --- Stop an infinite-repeat segment ---
  typedef int (TRT_GUEST_ABI *FnSetRepeats)(void*, u32);
  CHECK(slot<FnSetRepeats>(seg, 6)(seg, 0xFFFFFFFFu) == S_OK_,
        "SetRepeats infinite");
  cap_clear();
  state = nullptr;
  hr = slot<FnPlay>(perf, 4)(perf, seg, 0, 0, &state);
  CHECK(hr == S_OK_ && state, "PlaySegment infinite repeat");
  usleep(350000);
  CHECK(slot<FnIsPlaying>(perf, 14)(perf, seg, nullptr) == S_OK_,
        "infinite repeat still playing");
  CHECK(cap_frames() > 4410, "PCM flowing before stop");
  CHECK(slot<FnStop>(perf, 5)(perf, seg, nullptr, 0, 0) == S_OK_, "Stop");
  usleep(250000);
  size_t after_stop = cap_frames();
  usleep(300000);
  CHECK(cap_frames() == after_stop, "no PCM submitted after stop");
  CHECK(slot<FnIsPlaying>(perf, 14)(perf, seg, nullptr) == S_FALSE_,
        "IsPlaying false after stop");
  release_obj(state);
  slot<FnSetRepeats>(seg, 6)(seg, 0);

  // --- Loader cache / scan / enum ---
  typedef int (TRT_GUEST_ABI *FnScan)(void*, const void*, const u16*,
                                      const u16*);
  std::vector<u16> ext = wide("*.mid");
  CHECK(slot<FnScan>(loader, 6)(loader, k_clsid_segment, ext.data(),
                                nullptr) == S_OK_,
        "ScanDirectory finds .mid");
  memset(desc, 0, sizeof(desc));
  *(u32*)desc = sizeof(desc);
  hr = slot<FnEnumObject>(loader, 11)(loader, k_clsid_segment, 0, desc);
  CHECK(hr == S_OK_ && (*(u32*)(desc + 4) & 0x4),
        "EnumObject lists cached segment with name");
  // Unsupported class load fails named.
  void* style = (void*)1;
  hr = slot<FnLoadFile>(loader, 14)(loader, k_clsid_style, k_iid_iunknown,
                                    song.data(), &style);
  CHECK(hr == E_NOTIMPL_ && style == nullptr,
        "LoadObjectFromFile style class E_NOTIMPL");
  release_obj(coll);
  release_obj(seg);
  release_obj(loader);
  release_obj(port);

  // --- Composer / named-fail classes / empty segment ---
  void* composer = nullptr;
  hr = ole_CoCreateInstance(k_clsid_composer, nullptr, 1, k_iid_composer,
                            &composer);
  CHECK(hr == S_OK_ && composer, "CoCreate Composer8 succeeds");
  typedef int (TRT_GUEST_ABI *FnComposeShape)(void*, void*, u16, u16, u16, int,
                                              int, void*, void**);
  void* composed = (void*)1;
  hr = slot<FnComposeShape>(composer, 4)(composer, nullptr, 4, 0, 0, 0, 0,
                                         nullptr, &composed);
  CHECK(hr == E_NOTIMPL_ && composed == nullptr,
        "ComposeSegmentFromShape E_NOTIMPL");
  release_obj(composer);
  void* core = nullptr;
  hr = trt_dmusic_create(k_clsid_directmusic, k_iid_iunknown, &core);
  CHECK(hr == S_OK_ && core, "CLSID_DirectMusic created");
  release_obj(core);
  void* empty_seg = nullptr;
  hr = ole_CoCreateInstance(k_clsid_segment, nullptr, 1, k_iid_segment8,
                            &empty_seg);
  CHECK(hr == S_OK_ && empty_seg, "CLSID_DirectMusicSegment created (empty)");
  cap_clear();
  state = (void*)1;
  hr = slot<FnPlay>(perf, 4)(perf, empty_seg, 0, 0, &state);
  CHECK(hr == E_NOTIMPL_ && state == nullptr && cap_frames() == 0,
        "PlaySegment empty segment E_NOTIMPL, no PCM");
  release_obj(empty_seg);
  void* style_obj = (void*)1;
  hr = ole_CoCreateInstance(k_clsid_style, nullptr, 1, k_iid_iunknown,
                            &style_obj);
  CHECK(hr == REGDB_ && style_obj == nullptr,
        "CLSID_DirectMusicStyle named REGDB_E_CLASSNOTREG");
  void* wrong = (void*)1;
  hr = trt_dmusic_create(k_clsid_performance, k_iid_loader8, &wrong);
  CHECK(hr == E_NOINTERFACE_ && wrong == nullptr,
        "Performance with Loader IID E_NOINTERFACE");

  typedef int (TRT_GUEST_ABI *FnCloseDown)(void*);
  CHECK(slot<FnCloseDown>(perf, 38)(perf) == S_OK_, "CloseDown");
  release_obj(perf);

  printf("test_dmusic: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}

// tiramisu/tests/test_dmusic.cpp
// DirectMusic family honest shell (R6 slice 1), proven offline through
// the actual vtables: truthful CoCreate/QI for Performance8/Loader8/
// Composer8/IDirectMusic8, named E_NOTIMPL for PlaySegment/Download/
// InitAudio-audiopath/Loader load/Composer, truthful empty EnumPort,
// no default audiopath, named REGDB_E_CLASSNOTREG for Segment & co.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_ole.h"
#include "../src/trt/bridge_dmusic.h"

#include <stdio.h>
#include <string.h>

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
static const u8 k_clsid_composer[16] = DM_GUID(0xD2AC2890);
static const u8 k_clsid_loader[16] = DM_GUID(0xD2AC2892);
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

int main() {
  trt_bridge_register_ole();
  trt_bridge_register_dmusic();
  trt_bridge_register_dmusic();  // idempotent

  const int S_OK_ = 0, S_FALSE_ = 1;
  const int E_NOTIMPL_ = (int)0x80004001;
  const int E_NOINTERFACE_ = (int)0x80004002;
  const int REGDB_ = (int)0x80040154;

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

  // InitAudio with a default audiopath: named failure, not initialized.
  typedef int (TRT_GUEST_ABI *FnInitAudio)(void*, void**, void**, void*, u32, u32, u32,
                             void*);
  void* dm = nullptr;
  void* ds = nullptr;
  hr = slot<FnInitAudio>(perf, 44)(perf, &dm, &ds, nullptr,
                                   8 /*DMUS_APATH_DYNAMIC_STEREO*/, 16,
                                   0x3F, nullptr);
  CHECK(hr == E_NOTIMPL_ && dm == nullptr && ds == nullptr,
        "InitAudio default audiopath E_NOTIMPL, outs nulled");

  // Init (no audiopath) succeeds and hands back a truthful core object.
  typedef int (TRT_GUEST_ABI *FnInit)(void*, void**, void**, void*);
  hr = slot<FnInit>(perf, 3)(perf, &dm, &ds, nullptr);
  CHECK(hr == S_OK_ && dm, "Init succeeds, core object returned");
  hr = slot<FnInit>(perf, 3)(perf, &dm, &ds, nullptr);
  CHECK(hr != S_OK_, "second Init fails");

  // Core: EnumPort truthfully empty, no default port, CreatePort fails.
  typedef int (TRT_GUEST_ABI *FnEnumPort)(void*, u32, void*);
  u8 caps[0x134];
  memset(caps, 0xAA, sizeof(caps));
  *(u32*)caps = sizeof(caps);
  hr = slot<FnEnumPort>(dm, 3)(dm, 0, caps);
  CHECK(hr == S_FALSE_, "EnumPort(0) S_FALSE (no synth port advertised)");
  typedef int (TRT_GUEST_ABI *FnGetDefaultPort)(void*, void*);
  u8 guid[16];
  memset(guid, 0xAA, 16);
  hr = slot<FnGetDefaultPort>(dm, 10)(dm, guid);
  bool guid_null = true;
  for (int i = 0; i < 16; ++i) guid_null &= guid[i] == 0;
  CHECK(hr == E_NOTIMPL_ && guid_null, "GetDefaultPort fails, GUID_NULL");
  typedef int (TRT_GUEST_ABI *FnCreatePort)(void*, const void*, void*, void**, void*);
  void* port = (void*)1;
  hr = slot<FnCreatePort>(dm, 5)(dm, guid, nullptr, &port, nullptr);
  CHECK(hr == E_NOTIMPL_ && port == nullptr, "CreatePort E_NOTIMPL");
  void* dm8 = nullptr;
  hr = slot<FnQI>(dm, 0)(dm, k_iid_directmusic8, &dm8);
  CHECK(hr == S_OK_ && dm8 == dm, "QI IDirectMusic8 same obj");
  release_obj(dm8);
  release_obj(dm);

  // PlaySegment / PlaySegmentEx / Download: named failure, no state.
  int fake_segment = 0;
  typedef int (TRT_GUEST_ABI *FnPlay)(void*, void*, u32, i64, void**);
  void* state = (void*)1;
  hr = slot<FnPlay>(perf, 4)(perf, &fake_segment, 0, 0, &state);
  CHECK(hr == E_NOTIMPL_ && state == nullptr, "PlaySegment E_NOTIMPL");
  typedef int (TRT_GUEST_ABI *FnPlayEx)(void*, void*, const u16*, void*, u32, i64, void**,
                          void*, void*);
  state = (void*)1;
  hr = slot<FnPlayEx>(perf, 45)(perf, &fake_segment, nullptr, nullptr, 0, 0,
                                &state, nullptr, nullptr);
  CHECK(hr == E_NOTIMPL_ && state == nullptr, "PlaySegmentEx E_NOTIMPL");
  hr = slot<FnPlay>(perf, 4)(perf, nullptr, 0, 0, &state);
  CHECK(hr == (int)0x80070057, "PlaySegment(null) E_INVALIDARG");
  typedef int (TRT_GUEST_ABI *FnDownload)(void*, void*, u32, void**, void*, u32, void**,
                            void*, void*);
  void* downloaded = (void*)1;
  hr = slot<FnDownload>(perf, 29)(perf, &fake_segment, 0, &downloaded,
                                  nullptr, 0, nullptr, nullptr, nullptr);
  CHECK(hr == E_NOTIMPL_ && downloaded == nullptr,
        "DownloadInstrument E_NOTIMPL");

  // Truthful state: IsPlaying S_FALSE, no default audiopath, prepare time.
  typedef int (TRT_GUEST_ABI *FnIsPlaying)(void*, void*, void*);
  CHECK(slot<FnIsPlaying>(perf, 14)(perf, &fake_segment, nullptr) ==
            S_FALSE_,
        "IsPlaying S_FALSE");
  typedef int (TRT_GUEST_ABI *FnGetPath)(void*, void**);
  void* path = (void*)1;
  hr = slot<FnGetPath>(perf, 51)(perf, &path);
  CHECK(hr == E_NOTIMPL_ && path == nullptr,
        "GetDefaultAudioPath: none exists");
  typedef int (TRT_GUEST_ABI *FnSetMs)(void*, u32);
  typedef int (TRT_GUEST_ABI *FnGetMs)(void*, u32*);
  u32 ms = 0;
  CHECK(slot<FnSetMs>(perf, 7)(perf, 250) == S_OK_, "SetPrepareTime");
  CHECK(slot<FnGetMs>(perf, 8)(perf, &ms) == S_OK_ && ms == 250,
        "GetPrepareTime round-trips");
  typedef int (TRT_GUEST_ABI *FnGetTime)(void*, i64*, i64*);
  i64 rt = 0, mt = 123;
  CHECK(slot<FnGetTime>(perf, 15)(perf, &rt, nullptr) == S_OK_ && rt > 0,
        "GetTime reference time real");
  CHECK(slot<FnGetTime>(perf, 15)(perf, &rt, &mt) == E_NOTIMPL_ && mt == 0,
        "GetTime music time named failure");
  typedef int (TRT_GUEST_ABI *FnCloseDown)(void*);
  CHECK(slot<FnCloseDown>(perf, 38)(perf) == S_OK_, "CloseDown");
  release_obj(perf);

  // --- Loader8 ---
  void* loader = nullptr;
  hr = ole_CoCreateInstance(k_clsid_loader, nullptr, 1, k_iid_loader8,
                            &loader);
  CHECK(hr == S_OK_ && loader, "CoCreate Loader8 succeeds");
  u16 dir[] = {'C', ':', '\\', 'm', 'u', 's', 'i', 'c', 0};
  typedef int (TRT_GUEST_ABI *FnSetDir)(void*, const void*, const u16*, int);
  CHECK(slot<FnSetDir>(loader, 5)(loader, nullptr, dir, 0) == S_OK_,
        "SetSearchDirectory stored");
  u16 file[] = {'s', 'o', 'n', 'g', '.', 'm', 'i', 'd', 0};
  typedef int (TRT_GUEST_ABI *FnLoadFile)(void*, const void*, const void*, const u16*,
                            void**);
  void* seg = (void*)1;
  hr = slot<FnLoadFile>(loader, 14)(loader, k_clsid_segment,
                                    k_iid_performance8, file, &seg);
  CHECK(hr == E_NOTIMPL_ && seg == nullptr,
        "LoadObjectFromFile(.mid) E_NOTIMPL, out nulled");
  typedef int (TRT_GUEST_ABI *FnEnumObject)(void*, const void*, u32, void*);
  u8 desc[64] = {};
  CHECK(slot<FnEnumObject>(loader, 11)(loader, nullptr, 0, desc) == S_FALSE_,
        "EnumObject S_FALSE (empty)");
  release_obj(loader);

  // --- Composer8 ---
  void* composer = nullptr;
  hr = ole_CoCreateInstance(k_clsid_composer, nullptr, 1, k_iid_composer,
                            &composer);
  CHECK(hr == S_OK_ && composer, "CoCreate Composer8 succeeds");
  typedef int (TRT_GUEST_ABI *FnComposeShape)(void*, void*, u16, u16, u16, int, int,
                                void*, void**);
  seg = (void*)1;
  hr = slot<FnComposeShape>(composer, 4)(composer, nullptr, 4, 0, 0, 0, 0,
                                         nullptr, &seg);
  CHECK(hr == E_NOTIMPL_ && seg == nullptr,
        "ComposeSegmentFromShape E_NOTIMPL");
  release_obj(composer);

  // --- Core CLSID + named-fail classes ---
  void* core = nullptr;
  hr = trt_dmusic_create(k_clsid_directmusic, k_iid_iunknown, &core);
  CHECK(hr == S_OK_ && core, "CLSID_DirectMusic shell created");
  release_obj(core);
  void* segment = (void*)1;
  hr = ole_CoCreateInstance(k_clsid_segment, nullptr, 1, k_iid_iunknown,
                            &segment);
  CHECK(hr == REGDB_ && segment == nullptr,
        "CLSID_DirectMusicSegment named REGDB_E_CLASSNOTREG");
  void* wrong = (void*)1;
  hr = trt_dmusic_create(k_clsid_performance, k_iid_loader8, &wrong);
  CHECK(hr == E_NOINTERFACE_ && wrong == nullptr,
        "Performance with Loader IID E_NOINTERFACE");

  printf("test_dmusic: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}

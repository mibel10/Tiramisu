// tiramisu/tests/test_directshow.cpp
// R5 DirectShow slice 1: registered honest surface + FilterGraph shell.
//
// Pins the skip semantics the brief requires: RenderFile fails named
// (VFW_E_CANNOT_RENDER) with EC_ERRORABORT queued, Run unrendered fails
// VFW_E_NOT_CONNECTED, WaitForCompletion returns (never EC_COMPLETE,
// never a fake State_Running), devenum is S_FALSE-empty, amstream/qedit
// classes are REGDB_E_CLASSNOTREG, AMGetErrorText is real. No decoder,
// renderer, or filter hosting is claimed anywhere here.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_ole.h"
#include "../src/trt/bridge_directshow.h"
#include "../src/trt/bridge_audio.h"
#include "../src/trt/engine_synthesizer.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks = 0;
static int g_failures = 0;
#define CHECK(cond)                                                     \
  do {                                                                  \
    ++g_checks;                                                         \
    if (!(cond)) {                                                      \
      ++g_failures;                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                   \
  } while (0)
#define CHECK_HR(expr, want)                                            \
  do {                                                                  \
    ++g_checks;                                                         \
    const int got_ = (expr);                                            \
    if (got_ != (want)) {                                               \
      ++g_failures;                                                     \
      std::printf("FAIL %s:%d: %s = 0x%08X, want 0x%08X\n", __FILE__,   \
                  __LINE__, #expr, (unsigned)got_, (unsigned)(want));    \
    }                                                                   \
  } while (0)

namespace {

// GUID byte layouts (little-endian fields), same verified values the
// bridge registers: Wine control.idl / devenum.idl / qedit.idl.
#define GUID_BYTES(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7)             \
  {                                                                     \
    (unsigned char)((a) & 0xff), (unsigned char)(((a) >> 8) & 0xff),    \
        (unsigned char)(((a) >> 16) & 0xff),                            \
        (unsigned char)(((a) >> 24) & 0xff),                            \
        (unsigned char)((b) & 0xff), (unsigned char)(((b) >> 8) & 0xff),\
        (unsigned char)((c) & 0xff), (unsigned char)(((c) >> 8) & 0xff),\
        (unsigned char)(d0), (unsigned char)(d1), (unsigned char)(d2),  \
        (unsigned char)(d3), (unsigned char)(d4), (unsigned char)(d5),  \
        (unsigned char)(d6), (unsigned char)(d7)                        \
  }
const unsigned char kClsidFilterGraph[] = GUID_BYTES(
    0xE436EBB3, 0x524F, 0x11CE, 0x9F, 0x53, 0x00, 0x20, 0xAF, 0x0B, 0xA7,
    0x70);
const unsigned char kClsidFilterGraphNoThread[] = GUID_BYTES(
    0xE436EBB8, 0x524F, 0x11CE, 0x9F, 0x53, 0x00, 0x20, 0xAF, 0x0B, 0xA7,
    0x70);
const unsigned char kClsidCaptureGraphBuilder2[] = GUID_BYTES(
    0xBF87B6E1, 0x8C27, 0x11D0, 0xB3, 0xF0, 0x00, 0xAA, 0x00, 0x37, 0x61,
    0xC5);
const unsigned char kClsidSystemDeviceEnum[] = GUID_BYTES(
    0x62BE5D10, 0x60EB, 0x11D0, 0xBD, 0x3B, 0x00, 0xA0, 0xC9, 0x11, 0xCE,
    0x86);
const unsigned char kClsidAMMultiMediaStream[] = GUID_BYTES(
    0x49C47CE5, 0x9BA4, 0x11D0, 0x82, 0x12, 0x00, 0xC0, 0x4F, 0xC3, 0x2C,
    0x45);
const unsigned char kClsidSampleGrabber[] = GUID_BYTES(
    0xC1F400A0, 0x3F08, 0x11D3, 0x9F, 0x0B, 0x00, 0x60, 0x08, 0x03, 0x9E,
    0x37);
const unsigned char kClsidNullRenderer[] = GUID_BYTES(
    0xC1F400A4, 0x3F08, 0x11D3, 0x9F, 0x0B, 0x00, 0x60, 0x08, 0x03, 0x9E,
    0x37);
const unsigned char kClsidVmr9[] = GUID_BYTES(
    0x51B4ABF3, 0x748F, 0x4E3B, 0xA2, 0x76, 0xC8, 0x28, 0x33, 0x0E, 0x92,
    0x6A);
const unsigned char kIidUnknown[] = GUID_BYTES(
    0x00000000, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x46);
const unsigned char kIidClassFactory[] = GUID_BYTES(
    0x00000001, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x46);
const unsigned char kIidDispatch[] = GUID_BYTES(
    0x00020400, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x46);
#define DS_IID(name, a)                                                 \
  const unsigned char name[] = GUID_BYTES(                              \
      a, 0x0AD4, 0x11CE, 0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70)
DS_IID(kIidFilterGraph, 0x56A8689F);
DS_IID(kIidGraphBuilder, 0x56A868A9);
DS_IID(kIidMediaControl, 0x56A868B1);
DS_IID(kIidMediaPosition, 0x56A868B2);
DS_IID(kIidBasicAudio, 0x56A868B3);
DS_IID(kIidVideoWindow, 0x56A868B4);
DS_IID(kIidBasicVideo, 0x56A868B5);
DS_IID(kIidMediaEvent, 0x56A868B6);
DS_IID(kIidMediaEventEx, 0x56A868C0);
const unsigned char kIidMediaSeeking[] = GUID_BYTES(
    0x36B73880, 0xC2C8, 0x11CF, 0x8B, 0x46, 0x00, 0x80, 0x5F, 0x6C, 0xEF,
    0x60);
const unsigned char kIidCaptureGraphBuilder2[] = GUID_BYTES(
    0x93E5A4E0, 0x2D50, 0x11D2, 0xAB, 0xFA, 0x00, 0xA0, 0xC9, 0xC6, 0xE3,
    0x8D);
const unsigned char kIidCreateDevEnum[] = GUID_BYTES(
    0x29840822, 0x5B84, 0x11D0, 0xBD, 0x3B, 0x00, 0xA0, 0xC9, 0x11, 0xCE,
    0x86);
const unsigned char kTimeFormatMediaTime[] = GUID_BYTES(
    0x7B785574, 0x8C82, 0x11CF, 0xBC, 0x0C, 0x00, 0xAA, 0x00, 0xAC, 0x74,
    0xF6);
const unsigned char kCategoryVideoInput[] = GUID_BYTES(
    0x860BB310, 0x5D01, 0x11D0, 0xBD, 0x3B, 0x00, 0xA0, 0xC9, 0x11, 0xCE,
    0x86);
const unsigned char kCategoryAudioRenderer[] = GUID_BYTES(
    0xE0F158E1, 0xCB04, 0x11D0, 0xBD, 0x4E, 0x00, 0xA0, 0xC9, 0x11, 0xCE,
    0x86);
const unsigned char kIidBogus[] = GUID_BYTES(
    0xDEADBEEF, 0x1234, 0x5678, 0x9A, 0xBC, 0xDE, 0xF0, 0x12, 0x34, 0x56,
    0x78);

constexpr int kSOk = 0;
constexpr int kSFalse = 1;
constexpr int kENoInterface = (int)0x80004002;
constexpr int kEInvalidArg = (int)0x80070057;
constexpr int kEAbort = (int)0x80004004;
constexpr int kRegdbClassNotReg = (int)0x80040154;
constexpr int kClassENotAvailable = (int)0x80040111;
constexpr int kVfwCannotRender = (int)0x80040218;
constexpr int kVfwNotConnected = (int)0x80040209;
constexpr int kVfwNotFound = (int)0x80040216;
constexpr int kEcComplete = 0x01;
constexpr int kEcErrorAbort = 0x03;

template <typename Fn>
Fn slot(void* obj, int index) {
  return reinterpret_cast<Fn>((*reinterpret_cast<void***>(obj))[index]);
}
using QiFn = int TRT_GUEST_ABI (*)(void*, const void*, void**);
using RefFn = unsigned TRT_GUEST_ABI (*)(void*);
int qi(void* obj, const void* iid, void** out) {
  return slot<QiFn>(obj, 0)(obj, iid, out);
}
unsigned addref(void* obj) { return slot<RefFn>(obj, 1)(obj); }
unsigned release(void* obj) { return slot<RefFn>(obj, 2)(obj); }

std::u16string wide(const char* s) {
  std::u16string out;
  for (; *s; ++s) out.push_back((char16_t)*s);
  return out;
}

void* create_graph(const unsigned char* clsid, const unsigned char* iid) {
  void* obj = nullptr;
  CHECK_HR(ole_CoCreateInstance(clsid, nullptr, 1, iid, &obj), kSOk);
  CHECK(obj != nullptr);
  return obj;
}

void test_registration() {
  const char* modules[] = {"quartz.dll", "devenum.dll", "strmiids.dll",
                           "qcap.dll",   "qedit.dll",   "amstream.dll",
                           "msdmo.dll"};
  for (const char* m : modules)
    CHECK(trt_module_route(m) == TRT_ROUTE_BUILTIN);
  CHECK(trt_module_query("quartz.dll", "AMGetErrorTextW") == 1);
  CHECK(trt_module_query("msdmo.dll", "DMOEnum") == 1);
  int cls = -1;
  CHECK(trt_symbol_class("quartz.dll", "AMGetErrorTextA", &cls) == 1 &&
        cls == TRT_IMPL_REAL);
  CHECK(trt_symbol_class("quartz.dll", "DllRegisterServer", &cls) == 1 &&
        cls == TRT_IMPL_NAMED_SILENT);
  // x86 stdcall pops answer for every registered DirectShow export.
  CHECK(trt_abi_arg_count("quartz", "DllGetClassObject") == 3);
  CHECK(trt_abi_arg_count("quartz", "AMGetErrorTextW") == 3);
  CHECK(trt_abi_arg_count("msdmo", "DMOEnum") == 7);
  CHECK(trt_abi_arg_count("msdmo", "DMORegister") == 8);
  CHECK(trt_abi_arg_count("devenum", "DllInstall") == 2);
  // Preflight classifier: family only, case-insensitive.
  CHECK(trt_directshow_module_name("quartz.dll"));
  CHECK(trt_directshow_module_name("QUARTZ.DLL"));
  CHECK(trt_directshow_module_name("devenum.dll"));
  CHECK(trt_directshow_module_name("qedit.dll"));
  CHECK(!trt_directshow_module_name("quartz2.dll"));
  CHECK(!trt_directshow_module_name("mfplat.dll"));
  CHECK(!trt_directshow_module_name(nullptr));
}

void test_graph_qi_and_state() {
  void* graph = create_graph(kClsidFilterGraph, kIidGraphBuilder);
  if (!graph) return;
  const unsigned char* iids[] = {
      kIidUnknown,     kIidFilterGraph,  kIidGraphBuilder,
      kIidMediaControl, kIidMediaEvent,  kIidMediaEventEx,
      kIidMediaSeeking, kIidMediaPosition, kIidBasicAudio,
      kIidBasicVideo,  kIidVideoWindow,  kIidDispatch,
  };
  for (const unsigned char* iid : iids) {
    void* out = nullptr;
    CHECK_HR(qi(graph, iid, &out), kSOk);
    CHECK(out != nullptr);
    if (out) release(out);
  }
  CHECK(addref(graph) >= 2);
  release(graph);
  void* bogus = (void*)1;
  CHECK_HR(qi(graph, kIidBogus, &bogus), kENoInterface);
  CHECK(bogus == nullptr);
  // NoThread CLSID is the same honest shell.
  void* graph2 = create_graph(kClsidFilterGraphNoThread, kIidMediaControl);
  if (graph2) release(graph2);

  void* control = nullptr;
  CHECK_HR(qi(graph, kIidMediaControl, &control), kSOk);
  using StateFn = int TRT_GUEST_ABI (*)(void*, int, int*);
  using SimpleFn = int TRT_GUEST_ABI (*)(void*);
  int state = -1;
  CHECK_HR(slot<StateFn>(control, 10)(control, 0, &state), kSOk);
  CHECK(state == 0);  // State_Stopped, never a fake State_Running
  // Run/Pause unrendered: named failure, state stays stopped.
  CHECK_HR(slot<SimpleFn>(control, 7)(control), kVfwNotConnected);
  CHECK_HR(slot<SimpleFn>(control, 8)(control), kVfwNotConnected);
  CHECK_HR(slot<StateFn>(control, 10)(control, 0, &state), kSOk);
  CHECK(state == 0);
  CHECK_HR(slot<SimpleFn>(control, 9)(control), kSOk);   // Stop
  CHECK_HR(slot<SimpleFn>(control, 15)(control), kSOk);  // StopWhenReady
  release(control);
  release(graph);
}

void test_render_skip_semantics() {
  const struct { const char* file; int hr; } files[] = {
      {"intro.wmv", kVfwNotFound},
      {"cutscene.mpg", kVfwNotFound},
      {"movie.avi", kVfwNotFound},
      {"trailer.mp4", kVfwNotFound},
  };
  for (const auto& entry : files) {
    const char* file = entry.file;
    void* graph = create_graph(kClsidFilterGraph, kIidGraphBuilder);
    if (!graph) continue;
    void* event = nullptr;
    CHECK_HR(qi(graph, kIidMediaEventEx, &event), kSOk);
    using RenderFileFn =
        int TRT_GUEST_ABI (*)(void*, const char16_t*, const char16_t*);
    const std::u16string path = wide(file);
    CHECK_HR(slot<RenderFileFn>(graph, 13)(graph, path.c_str(), nullptr),
             entry.hr);
    // WaitForCompletion returns with EC_ERRORABORT -- the documented
    // skip; EC_COMPLETE would be the fake this slice must never emit.
    using WaitFn = int TRT_GUEST_ABI (*)(void*, int, int*);
    int ev_code = -1;
    CHECK_HR(slot<WaitFn>(event, 9)(event, 1000, &ev_code), kSOk);
    CHECK(ev_code == kEcErrorAbort);
    CHECK(ev_code != kEcComplete);
    // GetEvent drains the same event, param1 carries the HRESULT.
    using GetEventFn =
        int TRT_GUEST_ABI (*)(void*, int*, intptr_t*, intptr_t*, int);
    int code = 0;
    intptr_t p1 = 0, p2 = 0;
    CHECK_HR(slot<GetEventFn>(event, 8)(event, &code, &p1, &p2, 0), kSOk);
    CHECK(code == kEcErrorAbort);
    CHECK(p1 == (intptr_t)entry.hr);
    // Queue empty now: both wait paths return, never block, never fake.
    ev_code = -1;
    CHECK_HR(slot<WaitFn>(event, 9)(event, 1000, &ev_code), kEAbort);
    CHECK(ev_code == 0);
    CHECK_HR(slot<GetEventFn>(event, 8)(event, &code, &p1, &p2, 0),
             kEAbort);
    release(event);
    release(graph);
  }

  // IMediaControl::RenderFile (BSTR) takes the same named path.
  void* control = create_graph(kClsidFilterGraph, kIidMediaControl);
  if (control) {
    using RenderBstrFn = int TRT_GUEST_ABI (*)(void*, const char16_t*);
    const std::u16string path = wide("intro.wmv");
    CHECK_HR(slot<RenderBstrFn>(control, 11)(control, path.c_str()),
             kVfwNotFound);
    void* event = nullptr;
    CHECK_HR(qi(control, kIidMediaEvent, &event), kSOk);
    using WaitFn = int TRT_GUEST_ABI (*)(void*, int, int*);
    int ev_code = 0;
    CHECK_HR(slot<WaitFn>(event, 9)(event, 0, &ev_code), kSOk);
    CHECK(ev_code == kEcErrorAbort);
    release(event);
    release(control);
  }

  // AddSourceFilter / Render / Connect fail the same named way.
  void* graph = create_graph(kClsidFilterGraph, kIidGraphBuilder);
  if (graph) {
    using AddSourceFn = int TRT_GUEST_ABI (*)(void*, const char16_t*,
                                              const char16_t*, void**);
    const std::u16string path = wide("intro.wmv");
    void* filter = (void*)1;
    CHECK_HR(slot<AddSourceFn>(graph, 14)(graph, path.c_str(), nullptr,
                                          &filter),
             kVfwNotFound);
    CHECK(filter == nullptr);
    using RenderFn = int TRT_GUEST_ABI (*)(void*, void*);
    CHECK_HR(slot<RenderFn>(graph, 12)(graph, nullptr), kVfwCannotRender);
    using ConnectFn = int TRT_GUEST_ABI (*)(void*, void*, void*);
    CHECK_HR(slot<ConnectFn>(graph, 11)(graph, nullptr, nullptr),
             kVfwCannotRender);
    // EnumFilters is a real, empty enumerator.
    void* filters = nullptr;
    using EnumFn = int TRT_GUEST_ABI (*)(void*, void**);
    CHECK_HR(slot<EnumFn>(graph, 5)(graph, &filters), kSOk);
    CHECK(filters != nullptr);
    if (filters) {
      using NextFn = int TRT_GUEST_ABI (*)(void*, unsigned, void**, unsigned*);
      void* one = (void*)1;
      unsigned fetched = 99;
      CHECK_HR(slot<NextFn>(filters, 3)(filters, 1, &one, &fetched),
               kSFalse);
      CHECK(fetched == 0);
      release(filters);
    }
    // FindFilterByName / RemoveFilter: nothing exists to find.
    using FindFn = int TRT_GUEST_ABI (*)(void*, const char16_t*, void**);
    void* found = (void*)1;
    const std::u16string name = wide("Video Renderer");
    CHECK_HR(slot<FindFn>(graph, 6)(graph, name.c_str(), &found),
             kVfwNotFound);
    CHECK(found == nullptr);
    release(graph);
  }
}

void test_seeking_audio_video_window() {
  void* graph = create_graph(kClsidFilterGraph, kIidGraphBuilder);
  if (!graph) return;
  void* seeking = nullptr;
  CHECK_HR(qi(graph, kIidMediaSeeking, &seeking), kSOk);
  using CapsFn = int TRT_GUEST_ABI (*)(void*, unsigned*);
  unsigned caps = 0xffffffff;
  CHECK_HR(slot<CapsFn>(seeking, 3)(seeking, &caps), kSOk);
  CHECK(caps == 0);
  using FormatFn = int TRT_GUEST_ABI (*)(void*, const void*);
  CHECK_HR(slot<FormatFn>(seeking, 5)(seeking, kTimeFormatMediaTime), kSOk);
  CHECK_HR(slot<FormatFn>(seeking, 5)(seeking, kIidBogus), kSFalse);
  using PosFn = int TRT_GUEST_ABI (*)(void*, int64_t*);
  int64_t duration = 123;
  CHECK_HR(slot<PosFn>(seeking, 10)(seeking, &duration), kVfwNotConnected);
  CHECK(duration == 0);
  int64_t current = 123;
  CHECK_HR(slot<PosFn>(seeking, 12)(seeking, &current), kVfwNotConnected);
  CHECK(current == 0);
  using RateFn = int TRT_GUEST_ABI (*)(void*, double*);
  double rate = 0;
  CHECK_HR(slot<RateFn>(seeking, 18)(seeking, &rate), kSOk);
  CHECK(rate == 1.0);
  release(seeking);

  void* audio = nullptr;
  CHECK_HR(qi(graph, kIidBasicAudio, &audio), kSOk);
  using PutLongFn = int TRT_GUEST_ABI (*)(void*, int);
  using GetLongFn = int TRT_GUEST_ABI (*)(void*, int*);
  int volume = -1;
  CHECK_HR(slot<GetLongFn>(audio, 8)(audio, &volume), kSOk);
  CHECK(volume == 0);
  CHECK_HR(slot<PutLongFn>(audio, 7)(audio, -2000), kSOk);
  CHECK_HR(slot<GetLongFn>(audio, 8)(audio, &volume), kSOk);
  CHECK(volume == -2000);
  CHECK_HR(slot<PutLongFn>(audio, 7)(audio, 500), kEInvalidArg);
  CHECK_HR(slot<PutLongFn>(audio, 9)(audio, -10000), kSOk);
  int balance = 0;
  CHECK_HR(slot<GetLongFn>(audio, 10)(audio, &balance), kSOk);
  CHECK(balance == -10000);
  release(audio);

  void* video = nullptr;
  CHECK_HR(qi(graph, kIidBasicVideo, &video), kSOk);
  int width = 7;
  CHECK_HR(slot<GetLongFn>(video, 10)(video, &width), kVfwNotConnected);
  CHECK(width == 0);
  // Destination rect is stored state and reads back.
  CHECK_HR(slot<PutLongFn>(video, 22)(video, 640), kSOk);  // DestWidth
  int dest_width = 0;
  CHECK_HR(slot<GetLongFn>(video, 23)(video, &dest_width), kSOk);
  CHECK(dest_width == 640);
  release(video);

  void* window = nullptr;
  CHECK_HR(qi(graph, kIidVideoWindow, &window), kSOk);
  using PutPtrFn = int TRT_GUEST_ABI (*)(void*, intptr_t);
  using GetPtrFn = int TRT_GUEST_ABI (*)(void*, intptr_t*);
  CHECK_HR(slot<PutPtrFn>(window, 29)(window, (intptr_t)0x1234), kSOk);
  intptr_t owner = 0;
  CHECK_HR(slot<GetPtrFn>(window, 30)(window, &owner), kSOk);
  CHECK(owner == (intptr_t)0x1234);
  CHECK_HR(slot<PutLongFn>(window, 19)(window, -1), kSOk);  // put_Visible
  int visible = -1;
  CHECK_HR(slot<GetLongFn>(window, 20)(window, &visible), kSOk);
  CHECK(visible == 0);  // no window exists: OAFALSE whatever was put
  using SetPosFn = int TRT_GUEST_ABI (*)(void*, int, int, int, int);
  using GetPosFn = int TRT_GUEST_ABI (*)(void*, int*, int*, int*, int*);
  CHECK_HR(slot<SetPosFn>(window, 39)(window, 10, 20, 640, 480), kSOk);
  int l = 0, t = 0, w = 0, h = 0;
  CHECK_HR(slot<GetPosFn>(window, 40)(window, &l, &t, &w, &h), kSOk);
  CHECK(l == 10 && t == 20 && w == 640 && h == 480);
  release(window);
  release(graph);
}

void test_devenum_capture_named_classes() {
  void* devenum = nullptr;
  CHECK_HR(ole_CoCreateInstance(kClsidSystemDeviceEnum, nullptr, 1,
                                kIidCreateDevEnum, &devenum),
           kSOk);
  CHECK(devenum != nullptr);
  if (devenum) {
    using CreateEnumFn =
        int TRT_GUEST_ABI (*)(void*, const void*, void**, unsigned);
    void* monikers = (void*)1;
    CHECK_HR(slot<CreateEnumFn>(devenum, 3)(devenum, kCategoryVideoInput,
                                            &monikers, 0),
             kSFalse);
    CHECK(monikers == nullptr);
    monikers = (void*)1;
    CHECK_HR(slot<CreateEnumFn>(devenum, 3)(devenum, kCategoryAudioRenderer,
                                            &monikers, 0),
             kSFalse);
    CHECK(monikers == nullptr);
    release(devenum);
  }

  void* capture = nullptr;
  CHECK_HR(ole_CoCreateInstance(kClsidCaptureGraphBuilder2, nullptr, 1,
                                kIidCaptureGraphBuilder2, &capture),
           kSOk);
  CHECK(capture != nullptr);
  if (capture) {
    void* graph = create_graph(kClsidFilterGraph, kIidGraphBuilder);
    using SetGraphFn = int TRT_GUEST_ABI (*)(void*, void*);
    using GetGraphFn = int TRT_GUEST_ABI (*)(void*, void**);
    CHECK_HR(slot<SetGraphFn>(capture, 3)(capture, graph), kSOk);
    void* got = nullptr;
    CHECK_HR(slot<GetGraphFn>(capture, 4)(capture, &got), kSOk);
    CHECK(got == graph);
    if (got) release(got);
    using RenderStreamFn = int TRT_GUEST_ABI (*)(void*, const void*,
                                                 const void*, void*, void*,
                                                 void*);
    CHECK_HR(slot<RenderStreamFn>(capture, 7)(capture, nullptr, nullptr,
                                              nullptr, nullptr, nullptr),
             kVfwCannotRender);
    if (graph) release(graph);
    release(capture);
  }

  // amstream / qedit / VMR9 classes: named REGDB_E_CLASSNOTREG.
  const unsigned char* named[] = {kClsidAMMultiMediaStream,
                                  kClsidSampleGrabber, kClsidNullRenderer,
                                  kClsidVmr9};
  for (const unsigned char* clsid : named) {
    void* obj = (void*)1;
    CHECK_HR(ole_CoCreateInstance(clsid, nullptr, 1, kIidUnknown, &obj),
             kRegdbClassNotReg);
    CHECK(obj == nullptr);
  }
}

void test_exports() {
  using GetClassObjectFn =
      int TRT_GUEST_ABI (*)(const void*, const void*, void**);
  void* fn = trt_resolve_export("quartz.dll", "DllGetClassObject", 0);
  CHECK(fn != nullptr);
  if (fn) {
    void* factory = nullptr;
    CHECK_HR(reinterpret_cast<GetClassObjectFn>(fn)(
                 kClsidFilterGraph, kIidClassFactory, &factory),
             kSOk);
    CHECK(factory != nullptr);
    if (factory) {
      using CreateFn =
          int TRT_GUEST_ABI (*)(void*, void*, const void*, void**);
      void* graph = nullptr;
      CHECK_HR(slot<CreateFn>(factory, 3)(factory, nullptr,
                                          kIidGraphBuilder, &graph),
               kSOk);
      CHECK(graph != nullptr);
      if (graph) release(graph);
      release(factory);
    }
    void* none = (void*)1;
    CHECK_HR(reinterpret_cast<GetClassObjectFn>(fn)(kClsidSampleGrabber,
                                                    kIidClassFactory, &none),
             kClassENotAvailable);
    CHECK(none == nullptr);
  }
  // qedit/amstream/msdmo factories answer nothing, named.
  for (const char* mod : {"qedit.dll", "amstream.dll", "msdmo.dll"}) {
    void* f = trt_resolve_export(mod, "DllGetClassObject", 0);
    CHECK(f != nullptr);
    if (f) {
      void* none = (void*)1;
      CHECK_HR(reinterpret_cast<GetClassObjectFn>(f)(
                   kClsidFilterGraph, kIidClassFactory, &none),
               kClassENotAvailable);
      CHECK(none == nullptr);
    }
  }
  // AMGetErrorTextA/W: real text for the codes this bridge returns.
  using ErrorTextAFn = unsigned TRT_GUEST_ABI (*)(int, char*, unsigned);
  void* ea = trt_resolve_export("quartz.dll", "AMGetErrorTextA", 0);
  CHECK(ea != nullptr);
  if (ea) {
    char buf[256] = {};
    const unsigned len = reinterpret_cast<ErrorTextAFn>(ea)(
        kVfwCannotRender, buf, sizeof(buf));
    CHECK(len == std::strlen(buf));
    CHECK(std::strstr(buf, "render the stream") != nullptr);
    char small[8] = {};
    reinterpret_cast<ErrorTextAFn>(ea)(kVfwCannotRender, small,
                                       sizeof(small));
    CHECK(small[sizeof(small) - 1] == '\0');
    char unknown[256] = {};
    reinterpret_cast<ErrorTextAFn>(ea)((int)0x80040299, unknown,
                                       sizeof(unknown));
    CHECK(std::strstr(unknown, "80040299") != nullptr);
  }
  using ErrorTextWFn =
      unsigned TRT_GUEST_ABI (*)(int, char16_t*, unsigned);
  void* ew = trt_resolve_export("quartz.dll", "AMGetErrorTextW", 0);
  CHECK(ew != nullptr);
  if (ew) {
    char16_t buf[256] = {};
    const unsigned len = reinterpret_cast<ErrorTextWFn>(ew)(
        kVfwNotConnected, buf, 256);
    CHECK(len > 10);
    CHECK(buf[len] == 0);
  }
  // DMOEnum: truthful-empty.
  using DmoEnumFn = int TRT_GUEST_ABI (*)(const void*, unsigned, unsigned,
                                          const void*, unsigned,
                                          const void*, void**);
  void* dmo = trt_resolve_export("msdmo.dll", "DMOEnum", 0);
  CHECK(dmo != nullptr);
  if (dmo) {
    void* enumerator = (void*)1;
    CHECK_HR(reinterpret_cast<DmoEnumFn>(dmo)(nullptr, 0, 0, nullptr, 0,
                                              nullptr, &enumerator),
             kSFalse);
    CHECK(enumerator == nullptr);
  }
}


// ---- slice 2: real AVI/WAV playback with synthesized fixtures ----

struct capture_state {
  std::mutex mu;
  std::vector<int16_t> samples;
  unsigned rate = 0;
  unsigned channels = 0;
  int submits = 0;
};
capture_state g_capture;
int capture_voice(uint64_t, const void* pcm, unsigned bytes, unsigned rate,
                  unsigned channels, unsigned bps, unsigned, float, void*) {
  std::lock_guard<std::mutex> lk(g_capture.mu);
  const int16_t* s = (const int16_t*)pcm;
  g_capture.samples.insert(g_capture.samples.end(), s,
                           s + bytes / bps);
  g_capture.rate = rate;
  g_capture.channels = channels;
  g_capture.submits++;
  return 0;
}
size_t captured_frames() {
  std::lock_guard<std::mutex> lk(g_capture.mu);
  return g_capture.channels ? g_capture.samples.size() / g_capture.channels
                            : 0;
}
void capture_clear() {
  std::lock_guard<std::mutex> lk(g_capture.mu);
  g_capture.samples.clear();
  g_capture.submits = 0;
}

std::string g_fixture_dir;
bool write_fixture(const char* name, const std::vector<unsigned char>& data) {
  const std::string path = g_fixture_dir + "/" + name;
  FILE* fp = std::fopen(path.c_str(), "wb");
  if (!fp) return false;
  const bool ok = std::fwrite(data.data(), 1, data.size(), fp) == data.size();
  std::fclose(fp);
  return ok;
}
std::u16string guest_path(const char* name) {
  return wide((std::string("z:\\") + name).c_str());
}
void put16(std::vector<unsigned char>& v, unsigned x) {
  v.push_back((unsigned char)x);
  v.push_back((unsigned char)(x >> 8));
}
void put32(std::vector<unsigned char>& v, unsigned x) {
  put16(v, x & 0xFFFF);
  put16(v, x >> 16);
}
void put_tag(std::vector<unsigned char>& v, const char* t) {
  for (int i = 0; i < 4; ++i) v.push_back((unsigned char)t[i]);
}
void put_chunk(std::vector<unsigned char>& v, const char* tag,
               const std::vector<unsigned char>& body) {
  put_tag(v, tag);
  put32(v, (unsigned)body.size());
  v.insert(v.end(), body.begin(), body.end());
  if (body.size() & 1) v.push_back(0);
}
std::vector<unsigned char> make_wav(unsigned tag, unsigned channels,
                                    unsigned rate, unsigned bits,
                                    unsigned block_align,
                                    const std::vector<unsigned char>& extra,
                                    const std::vector<unsigned char>& data) {
  std::vector<unsigned char> fmt;
  put16(fmt, tag);
  put16(fmt, channels);
  put32(fmt, rate);
  put32(fmt, rate * block_align);
  put16(fmt, block_align);
  put16(fmt, bits);
  if (!extra.empty()) {
    put16(fmt, (unsigned)extra.size());
    fmt.insert(fmt.end(), extra.begin(), extra.end());
  }
  std::vector<unsigned char> body;
  put_tag(body, "WAVE");
  put_chunk(body, "fmt ", fmt);
  put_chunk(body, "data", data);
  std::vector<unsigned char> out;
  put_tag(out, "RIFF");
  put32(out, (unsigned)body.size());
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

using SimpleFn2 = int TRT_GUEST_ABI (*)(void*);
int run_and_wait_complete(void* graph) {
  void* control = nullptr;
  void* event = nullptr;
  CHECK_HR(qi(graph, kIidMediaControl, &control), kSOk);
  CHECK_HR(qi(graph, kIidMediaEvent, &event), kSOk);
  capture_clear();
  CHECK_HR(slot<SimpleFn2>(control, 7)(control), kSOk);  // Run
  using WaitFn = int TRT_GUEST_ABI (*)(void*, int, int*);
  int ev = 0;
  const int hr = slot<WaitFn>(event, 9)(event, 8000, &ev);
  CHECK_HR(hr, kSOk);
  CHECK(ev == kEcComplete);
  using GetEventFn =
      int TRT_GUEST_ABI (*)(void*, int*, intptr_t*, intptr_t*, int);
  int code = 0;
  intptr_t p1 = 0, p2 = 0;
  CHECK_HR(slot<GetEventFn>(event, 8)(event, &code, &p1, &p2, 0), kSOk);
  CHECK(code == kEcComplete);
  release(event);
  release(control);
  return ev;
}

void test_wav_pcm_playback_and_seek() {
  std::vector<unsigned char> data;
  for (int i = 0; i < 3200; ++i) put16(data, (unsigned)(i * 10));
  CHECK(write_fixture("tone.wav",
                      make_wav(1, 1, 8000, 16, 2, {}, data)));
  void* graph = create_graph(kClsidFilterGraph, kIidGraphBuilder);
  if (!graph) return;
  using RenderFileFn =
      int TRT_GUEST_ABI (*)(void*, const char16_t*, const char16_t*);
  const std::u16string path = guest_path("tone.wav");
  CHECK_HR(slot<RenderFileFn>(graph, 13)(graph, path.c_str(), nullptr),
           kSOk);
  void* seeking = nullptr;
  CHECK_HR(qi(graph, kIidMediaSeeking, &seeking), kSOk);
  using CapsFn = int TRT_GUEST_ABI (*)(void*, unsigned*);
  unsigned caps = 0;
  CHECK_HR(slot<CapsFn>(seeking, 3)(seeking, &caps), kSOk);
  CHECK(caps == 0x3F);
  using PosFn = int TRT_GUEST_ABI (*)(void*, int64_t*);
  int64_t duration = 0;
  CHECK_HR(slot<PosFn>(seeking, 10)(seeking, &duration), kSOk);
  CHECK(duration == 4000000);  // 0.4s in 100ns units, from real data
  // Seek while stopped: absolute, then relative.
  using SetPosFn =
      int TRT_GUEST_ABI (*)(void*, int64_t*, unsigned, int64_t*, unsigned);
  int64_t cur = 1000000;
  CHECK_HR(slot<SetPosFn>(seeking, 14)(seeking, &cur, 1, nullptr, 0), kSOk);
  int64_t pos = 0;
  CHECK_HR(slot<PosFn>(seeking, 12)(seeking, &pos), kSOk);
  CHECK(pos == 1000000);
  cur = 500000;
  CHECK_HR(slot<SetPosFn>(seeking, 14)(seeking, &cur, 2, nullptr, 0), kSOk);
  CHECK_HR(slot<PosFn>(seeking, 12)(seeking, &pos), kSOk);
  CHECK(pos == 1500000);
  cur = 0;
  CHECK_HR(slot<SetPosFn>(seeking, 14)(seeking, &cur, 1, nullptr, 0), kSOk);
  release(seeking);

  run_and_wait_complete(graph);
  CHECK(captured_frames() == 3200);
  {
    std::lock_guard<std::mutex> lk(g_capture.mu);
    CHECK(g_capture.rate == 8000 && g_capture.channels == 1);
    CHECK(g_capture.samples.size() == 3200);
    if (g_capture.samples.size() == 3200) {
      CHECK(g_capture.samples[0] == 0);
      CHECK(g_capture.samples[100] == 1000);
      CHECK(g_capture.samples[3199] == (int16_t)(3199 * 10));
    }
  }
  // Position at true end; Stop resets to zero.
  void* control = nullptr;
  CHECK_HR(qi(graph, kIidMediaControl, &control), kSOk);
  using StateFn = int TRT_GUEST_ABI (*)(void*, int, int*);
  int state = -1;
  CHECK_HR(slot<StateFn>(control, 10)(control, 0, &state), kSOk);
  CHECK(state == 2);  // still running at EC_COMPLETE until Stop
  CHECK_HR(slot<SimpleFn2>(control, 9)(control), kSOk);  // Stop
  CHECK_HR(slot<StateFn>(control, 10)(control, 0, &state), kSOk);
  CHECK(state == 0);
  release(control);
  // Seek to mid-file and play the remainder only.
  CHECK_HR(qi(graph, kIidMediaSeeking, &seeking), kSOk);
  cur = 2000000;
  CHECK_HR(slot<SetPosFn>(seeking, 14)(seeking, &cur, 1, nullptr, 0), kSOk);
  release(seeking);
  run_and_wait_complete(graph);
  CHECK(captured_frames() == 1600);
  release(graph);
}

void test_wav_adpcm_and_honest_fail() {
  // IMA-ADPCM mono, one 256-byte block = 505 frames.
  std::vector<unsigned char> extra;
  put16(extra, 505);
  std::vector<unsigned char> ima(256, 0x77);
  ima[0] = 0; ima[1] = 0; ima[2] = 0; ima[3] = 0;
  CHECK(write_fixture("ima.wav", make_wav(0x11, 1, 8000, 4, 256, extra, ima)));
  // MS-ADPCM mono, one 256-byte block = 500 frames.
  std::vector<unsigned char> ms_extra;
  put16(ms_extra, 500);
  put16(ms_extra, 7);
  const int coef[7][2] = {{256,0},{512,-256},{0,0},{192,64},
                          {240,0},{460,-208},{392,-232}};
  for (auto& c : coef) { put16(ms_extra, (unsigned)c[0]); put16(ms_extra, (unsigned)c[1]); }
  std::vector<unsigned char> ms(256, 0x77);
  ms[0] = 0; ms[1] = 16; ms[2] = 0; ms[3] = 0; ms[4] = 0; ms[5] = 0; ms[6] = 0;
  CHECK(write_fixture("ms.wav", make_wav(2, 1, 8000, 4, 256, ms_extra, ms)));
  // AC3 tag: no decoder, must fail named.
  std::vector<unsigned char> ac3(512, 0);
  CHECK(write_fixture("ac3.wav", make_wav(0x2000, 2, 48000, 16, 4, {}, ac3)));

  using RenderFileFn =
      int TRT_GUEST_ABI (*)(void*, const char16_t*, const char16_t*);
  const struct { const char* file; int64_t duration; size_t frames; } cases[] = {
      {"ima.wav", 505LL * 10000000 / 8000, 505},
      {"ms.wav", 500LL * 10000000 / 8000, 500},
  };
  for (const auto& c : cases) {
    void* graph = create_graph(kClsidFilterGraph, kIidGraphBuilder);
    if (!graph) continue;
    const std::u16string path = guest_path(c.file);
    CHECK_HR(slot<RenderFileFn>(graph, 13)(graph, path.c_str(), nullptr),
             kSOk);
    void* seeking = nullptr;
    CHECK_HR(qi(graph, kIidMediaSeeking, &seeking), kSOk);
    using PosFn = int TRT_GUEST_ABI (*)(void*, int64_t*);
    int64_t duration = 0;
    CHECK_HR(slot<PosFn>(seeking, 10)(seeking, &duration), kSOk);
    CHECK(duration == c.duration);
    release(seeking);
    run_and_wait_complete(graph);
    CHECK(captured_frames() == c.frames);
    release(graph);
  }
  // Existing file, unsupported container: CANNOT_RENDER, not NOT_FOUND.
  CHECK(write_fixture("intro.wmv", std::vector<unsigned char>(64, 0x30)));
  void* wmv = create_graph(kClsidFilterGraph, kIidGraphBuilder);
  if (wmv) {
    const std::u16string wpath = guest_path("intro.wmv");
    CHECK_HR(slot<RenderFileFn>(wmv, 13)(wmv, wpath.c_str(), nullptr),
             kVfwCannotRender);
    release(wmv);
  }
  void* graph = create_graph(kClsidFilterGraph, kIidGraphBuilder);
  if (graph) {
    const std::u16string path = guest_path("ac3.wav");
    CHECK_HR(slot<RenderFileFn>(graph, 13)(graph, path.c_str(), nullptr),
             kVfwCannotRender);
    void* event = nullptr;
    CHECK_HR(qi(graph, kIidMediaEvent, &event), kSOk);
    using WaitFn = int TRT_GUEST_ABI (*)(void*, int, int*);
    int ev = 0;
    CHECK_HR(slot<WaitFn>(event, 9)(event, 0, &ev), kSOk);
    CHECK(ev == kEcErrorAbort);
    release(event);
    release(graph);
  }
}

std::vector<unsigned char> make_avi(unsigned video_fourcc) {
  // 4x2 RGB24 (or a compressed fourcc for the honest-fail case),
  // 10 fps, 5 frames; PCM mono 8000 Hz, 0.5s. Duration 0.5s.
  std::vector<unsigned char> avih;
  put32(avih, 100000); put32(avih, 0); put32(avih, 0); put32(avih, 0);
  put32(avih, 5); put32(avih, 0); put32(avih, 2); put32(avih, 0);
  put32(avih, 4); put32(avih, 2);
  for (int i = 0; i < 4; ++i) put32(avih, 0);
  auto strh = [](const char* type, unsigned handler, unsigned scale,
                 unsigned rate, unsigned length, unsigned sample_size) {
    std::vector<unsigned char> v;
    put_tag(v, type);
    put32(v, handler); put32(v, 0); put32(v, 0); put32(v, 0);
    put32(v, scale); put32(v, rate); put32(v, 0); put32(v, length);
    put32(v, 0); put32(v, 0xFFFFFFFF); put32(v, sample_size);
    put16(v, 0); put16(v, 0); put16(v, 4); put16(v, 2);
    return v;
  };
  std::vector<unsigned char> vfmt;
  put32(vfmt, 40); put32(vfmt, 4); put32(vfmt, 2);
  put16(vfmt, 1); put16(vfmt, 24);
  put32(vfmt, video_fourcc); put32(vfmt, 24);
  put32(vfmt, 0); put32(vfmt, 0); put32(vfmt, 0); put32(vfmt, 0);
  std::vector<unsigned char> vstrl_body;
  put_tag(vstrl_body, "strl");
  put_chunk(vstrl_body, "strh", strh("vids", video_fourcc, 1, 10, 5, 0));
  put_chunk(vstrl_body, "strf", vfmt);
  std::vector<unsigned char> afmt;
  put16(afmt, 1); put16(afmt, 1); put32(afmt, 8000); put32(afmt, 16000);
  put16(afmt, 2); put16(afmt, 16);
  std::vector<unsigned char> astrl_body;
  put_tag(astrl_body, "strl");
  put_chunk(astrl_body, "strh", strh("auds", 0, 2, 16000, 4000, 2));
  put_chunk(astrl_body, "strf", afmt);
  std::vector<unsigned char> hdrl_body;
  put_tag(hdrl_body, "hdrl");
  put_chunk(hdrl_body, "avih", avih);
  put_chunk(hdrl_body, "LIST", vstrl_body);
  put_chunk(hdrl_body, "LIST", astrl_body);
  std::vector<unsigned char> movi_body;
  put_tag(movi_body, "movi");
  for (int frame = 0; frame < 5; ++frame) {
    std::vector<unsigned char> img(24, 0);
    for (int px = 0; px < 8; ++px) {
      const int row = px / 4, col = px % 4;
      unsigned char* p = &img[row * 12 + col * 3];
      p[0] = (unsigned char)(frame * 40);  // B
      p[1] = 100;                          // G
      p[2] = 200;                          // R
    }
    put_chunk(movi_body, "00dc", img);
    std::vector<unsigned char> audio;
    for (int i = 0; i < 800; ++i)
      put16(audio, (unsigned)((frame * 800 + i) * 4));
    put_chunk(movi_body, "01wb", audio);
  }
  std::vector<unsigned char> body;
  put_tag(body, "AVI ");
  put_chunk(body, "LIST", hdrl_body);
  put_chunk(body, "LIST", movi_body);
  std::vector<unsigned char> out;
  put_tag(out, "RIFF");
  put32(out, (unsigned)body.size());
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

void test_mp3_standalone() {
  // Ten silent MPEG1 Layer III frames (128kbps/44.1kHz, 417 bytes
  // each) decode through the in-tree dr_mp3 to 11520 stereo frames.
  std::vector<unsigned char> mp3;
  for (int f = 0; f < 10; ++f) {
    const size_t start = mp3.size();
    mp3.resize(start + 417, 0);
    mp3[start] = 0xFF; mp3[start + 1] = 0xFB;
    mp3[start + 2] = 0x90; mp3[start + 3] = 0x00;
  }
  CHECK(write_fixture("song.mp3", mp3));
  void* graph = create_graph(kClsidFilterGraph, kIidGraphBuilder);
  if (!graph) return;
  using RenderFileFn =
      int TRT_GUEST_ABI (*)(void*, const char16_t*, const char16_t*);
  const std::u16string path = guest_path("song.mp3");
  CHECK_HR(slot<RenderFileFn>(graph, 13)(graph, path.c_str(), nullptr),
           kSOk);
  void* seeking = nullptr;
  CHECK_HR(qi(graph, kIidMediaSeeking, &seeking), kSOk);
  using PosFn = int TRT_GUEST_ABI (*)(void*, int64_t*);
  int64_t duration = 0;
  CHECK_HR(slot<PosFn>(seeking, 10)(seeking, &duration), kSOk);
  CHECK(duration == 11520LL * 10000000 / 44100);
  release(seeking);
  run_and_wait_complete(graph);
  CHECK(captured_frames() == 11520);
  release(graph);
}

void test_avi_playback_video_and_filters() {
  CHECK(write_fixture("clip.avi", make_avi(0)));
  CHECK(write_fixture("xvid.avi", make_avi(0x44495658)));  // XVID
  using RenderFileFn =
      int TRT_GUEST_ABI (*)(void*, const char16_t*, const char16_t*);
  void* graph = create_graph(kClsidFilterGraph, kIidGraphBuilder);
  if (!graph) return;
  const std::u16string path = guest_path("clip.avi");
  CHECK_HR(slot<RenderFileFn>(graph, 13)(graph, path.c_str(), nullptr),
           kSOk);
  void* seeking = nullptr;
  CHECK_HR(qi(graph, kIidMediaSeeking, &seeking), kSOk);
  using PosFn = int TRT_GUEST_ABI (*)(void*, int64_t*);
  int64_t duration = 0;
  CHECK_HR(slot<PosFn>(seeking, 10)(seeking, &duration), kSOk);
  CHECK(duration == 5000000);
  release(seeking);
  void* video = nullptr;
  CHECK_HR(qi(graph, kIidBasicVideo, &video), kSOk);
  using GetLongFn = int TRT_GUEST_ABI (*)(void*, int*);
  int w = 0, h = 0;
  CHECK_HR(slot<GetLongFn>(video, 10)(video, &w), kSOk);
  CHECK_HR(slot<GetLongFn>(video, 11)(video, &h), kSOk);
  CHECK(w == 4 && h == 2);
  using AvgFn = int TRT_GUEST_ABI (*)(void*, double*);
  double avg = 0;
  CHECK_HR(slot<AvgFn>(video, 7)(video, &avg), kSOk);
  CHECK(avg > 0.099 && avg < 0.101);
  using ImageFn = int TRT_GUEST_ABI (*)(void*, int*, void*);
  int img_size = 0;
  CHECK_HR(slot<ImageFn>(video, 36)(video, &img_size, nullptr), kSOk);
  CHECK(img_size == 40 + 12 * 2);
  std::vector<unsigned char> img((size_t)img_size);
  CHECK_HR(slot<ImageFn>(video, 36)(video, &img_size, img.data()), kSOk);
  CHECK(img[40] == 0 && img[41] == 100 && img[42] == 200);  // frame 0 BGR
  release(video);
  // EnumFilters: source + audio renderer + video renderer.
  using EnumFn = int TRT_GUEST_ABI (*)(void*, void**);
  void* filters = nullptr;
  CHECK_HR(slot<EnumFn>(graph, 5)(graph, &filters), kSOk);
  CHECK(filters != nullptr);
  int filter_count = 0;
  void* source_filter = nullptr;
  if (filters) {
    using NextFn = int TRT_GUEST_ABI (*)(void*, unsigned, void**, unsigned*);
    for (;;) {
      void* one = nullptr;
      unsigned fetched = 0;
      const int hr = slot<NextFn>(filters, 3)(filters, 1, &one, &fetched);
      if (hr != kSOk || !one) break;
      if (!source_filter) source_filter = one;
      else release(one);
      filter_count++;
    }
    release(filters);
  }
  CHECK(filter_count == 3);
  CHECK(source_filter != nullptr);
  // FindFilterByName for the video renderer.
  using FindFn = int TRT_GUEST_ABI (*)(void*, const char16_t*, void**);
  void* found = nullptr;
  const std::u16string vr = wide("Video Renderer");
  CHECK_HR(slot<FindFn>(graph, 6)(graph, vr.c_str(), &found), kSOk);
  CHECK(found != nullptr);
  if (found) release(found);
  // Source pins: two outputs, connected, with media types.
  if (source_filter) {
    void* pins = nullptr;
    CHECK_HR(slot<EnumFn>(source_filter, 10)(source_filter, &pins), kSOk);
    CHECK(pins != nullptr);
    int pin_count = 0;
    if (pins) {
      using NextFn = int TRT_GUEST_ABI (*)(void*, unsigned, void**, unsigned*);
      for (;;) {
        void* pin = nullptr;
        unsigned fetched = 0;
        if (slot<NextFn>(pins, 3)(pins, 1, &pin, &fetched) != kSOk || !pin)
          break;
        pin_count++;
        using DirFn = int TRT_GUEST_ABI (*)(void*, int*);
        int dir = -1;
        CHECK_HR(slot<DirFn>(pin, 9)(pin, &dir), kSOk);
        CHECK(dir == 1);  // PINDIR_OUTPUT
        void* other = nullptr;
        using ConnFn = int TRT_GUEST_ABI (*)(void*, void**);
        CHECK_HR(slot<ConnFn>(pin, 6)(pin, &other), kSOk);
        CHECK(other != nullptr);
        if (other) release(other);
        release(pin);
      }
      release(pins);
    }
    CHECK(pin_count == 2);
    release(source_filter);
  }
  run_and_wait_complete(graph);
  CHECK(captured_frames() == 4000);
  release(graph);

  // Compressed video: honest named failure, EC_ERRORABORT, no complete.
  void* bad = create_graph(kClsidFilterGraph, kIidGraphBuilder);
  if (bad) {
    const std::u16string xpath = guest_path("xvid.avi");
    CHECK_HR(slot<RenderFileFn>(bad, 13)(bad, xpath.c_str(), nullptr),
             kVfwCannotRender);
    void* event = nullptr;
    CHECK_HR(qi(bad, kIidMediaEvent, &event), kSOk);
    using WaitFn = int TRT_GUEST_ABI (*)(void*, int, int*);
    int ev = 0;
    CHECK_HR(slot<WaitFn>(event, 9)(event, 0, &ev), kSOk);
    CHECK(ev == kEcErrorAbort);
    release(event);
    release(bad);
  }
}

void test_add_source_filter_then_render_pin() {
  void* graph = create_graph(kClsidFilterGraph, kIidGraphBuilder);
  if (!graph) return;
  using AddSourceFn = int TRT_GUEST_ABI (*)(void*, const char16_t*,
                                            const char16_t*, void**);
  const std::u16string path = guest_path("tone.wav");
  void* filter = nullptr;
  CHECK_HR(slot<AddSourceFn>(graph, 14)(graph, path.c_str(), nullptr,
                                        &filter),
           kSOk);
  CHECK(filter != nullptr);
  void* control = nullptr;
  CHECK_HR(qi(graph, kIidMediaControl, &control), kSOk);
  // Unrendered source: Run fails named, never fake-running.
  CHECK_HR(slot<SimpleFn2>(control, 7)(control), kVfwNotConnected);
  release(control);
  if (filter) {
    using EnumFn = int TRT_GUEST_ABI (*)(void*, void**);
    void* pins = nullptr;
    CHECK_HR(slot<EnumFn>(filter, 10)(filter, &pins), kSOk);
    void* pin = nullptr;
    unsigned fetched = 0;
    using NextFn = int TRT_GUEST_ABI (*)(void*, unsigned, void**, unsigned*);
    CHECK_HR(slot<NextFn>(pins, 3)(pins, 1, &pin, &fetched), kSOk);
    CHECK(pin != nullptr);
    if (pins) release(pins);
    if (pin) {
      using RenderFn = int TRT_GUEST_ABI (*)(void*, void*);
      CHECK_HR(slot<RenderFn>(graph, 12)(graph, pin), kSOk);
      release(pin);
    }
    release(filter);
  }
  run_and_wait_complete(graph);
  CHECK(captured_frames() == 3200);
  release(graph);
}

void test_slice2_setup() {
  char tmpl[] = "/tmp/dshow2-fixtures-XXXXXX";
  const char* dir = mkdtemp(tmpl);
  CHECK(dir != nullptr);
  if (!dir) return;
  g_fixture_dir = dir;
  trt_vfs_mount("z:", g_fixture_dir.c_str());
  trt_audio_set_voice_hook(&capture_voice, nullptr);
}

}  // namespace

int main() {
  trt_bridge_register_ole();
  trt_bridge_register_directshow();
  trt_modules_register_defaults();

  test_registration();
  test_graph_qi_and_state();
  test_render_skip_semantics();
  test_seeking_audio_video_window();
  test_devenum_capture_named_classes();
  test_exports();
  test_slice2_setup();
  test_wav_pcm_playback_and_seek();
  test_wav_adpcm_and_honest_fail();
  test_mp3_standalone();
  test_avi_playback_video_and_filters();
  test_add_source_filter_then_render_pin();

  std::printf("test_directshow: %d checks, %d failures\n", g_checks,
              g_failures);
  return g_failures ? 1 : 0;
}

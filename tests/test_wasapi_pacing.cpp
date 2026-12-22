// tiramisu/tests/test_wasapi_pacing.cpp
// Regression tests for the Ultra Pool boot wedge (measured live, tid=11 at
// 97% CPU holding a CS while Godot's WASAPI thread mixed forever):
//
//  1. WASAPI pacing contract — Godot's audio thread (4.3
//     audio_driver_wasapi.cpp) paces itself SOLELY on GetCurrentPadding:
//     write only while buffer_size - padding > 0, sleep 1ms only when it
//     wrote nothing. A padding that collapsed to 0 on read made the guest
//     write full buffers back-to-back forever. Padding must (a) reflect
//     submitted-but-not-consumed frames immediately after ReleaseBuffer,
//     (b) decay to 0 in real time, (c) never be consumed by being read.
//  2. WASAPI period event — the pump thread must signal the guest's event
//     at the device period cadence (Godot relies on it for wakeups).
//  3. Condition-variable wake atomicity — SleepConditionVariableSRW must
//     make "release the SRW" and "register as waiter" atomic against
//     WakeConditionVariable/WakeAllConditionVariable, or a producer that
//     acquires the just-released lock, updates the predicate and wakes
//     BEFORE the consumer registers loses the wakeup and the consumer
//     parks forever (measured: tid=11 parked in SleepConditionVariableSRW
//     while holding a critical section, wedging the whole boot).
//  4. Huge-allocation probe — msvcrt malloc must return NULL (with a named
//     log line) for absurd sizes instead of forwarding them to the host.
//
// Host-driven: each bridge fn is invoked through its real Win64 entry
// point the same way the guest calls it (test_audio.cpp pattern).
#include "../src/trt/trt.h"
#include "../src/trt/bridge_wasapi.h"
#include "../src/trt/bridge_audio.h"

#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_wasapi(void);
int trt_bridge_register_msvcrt(void);
int trt_bridge_register_dbghelp(void);
int trt_bridge_register_nvapi(void);
int trt_bridge_register_audio(void);
}

namespace {

struct extent {
  void* base;
  size_t len;
};
extent g_extents[16];
int g_extent_count = 0;

void* linux_alloc(size_t bytes, u64 preferred_base) {
  void* p = nullptr;
  if (preferred_base) {
    // ASan's shadow gap swallows the guest's usual preferred bases
    // (0x140000000 is INSIDE it — measured "unknown-crash" false positives):
    // under sanitizers, let the kernel pick and let the loader relocate.
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && \
    (defined(__clang__) && __has_feature(address_sanitizer)))
    const uintptr_t gap_lo = 0x00008fff7000ull, gap_hi = 0x02008fff6fffull;
    if (preferred_base >= gap_lo && preferred_base <= gap_hi) preferred_base = 0;
#endif
    if (preferred_base)
      p = mmap((void*)(uintptr_t)preferred_base, bytes, PROT_READ | PROT_WRITE,
               MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
  if (!p || p == MAP_FAILED)
    p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  if (g_extent_count < 16) {
    g_extents[g_extent_count].base = p;
    g_extents[g_extent_count].len = bytes;
    ++g_extent_count;
  }
  return p;
}
int linux_protect(void* base, size_t bytes, unsigned prot) {
  int p = 0;
  if (prot & TRT_PROT_R) p |= PROT_READ;
  if (prot & TRT_PROT_W) p |= PROT_WRITE;
  if (prot & TRT_PROT_X) p |= PROT_EXEC;
  const size_t page = (size_t)sysconf(_SC_PAGESIZE);
  const uintptr_t b = (uintptr_t)base & ~(uintptr_t)(page - 1);
  const size_t len =
      ((uintptr_t)base + bytes - b + page - 1) & ~(uintptr_t)(page - 1);
  return mprotect((void*)b, len, p);
}
void linux_release(void* base, size_t bytes) {
  for (int i = 0; i < g_extent_count; ++i)
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
  (void)bytes;
}

std::atomic<bool> g_large_allocation_logged{false};

void linux_log(const char* line) {
  printf("  [trt] %s\n", line);
  if (strstr(line, "msvcrt: malloc(sz=1073741824) -> NULL")) {
    g_large_allocation_logged.store(true, std::memory_order_relaxed);
  }
}

int failures = 0;
#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (cond) printf("  PASS %s\n", msg);                                      \
    else { printf("  FAIL %s\n", msg); ++failures; }                           \
  } while (0)

u64 now_ms() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
}

// ---- Unity-audio capture: records what render_ReleaseBuffer submits ----
struct audio_capture {
  u8 buf[8192];
  u32 bytes = 0;
  u32 calls = 0;
  u64 voice_id = 0;
  u32 rate = 0;
  u32 channels = 0;
  u32 bps = 0;
};
audio_capture g_cap;

int capture_voice(u64 voice_id, const void* pcm, u32 bytes, u32 rate,
                  u32 channels, u32 bytes_per_sample, u32 is_float,
                  float volume, void* user) {
  (void)is_float;
  (void)volume;
  (void)user;
  g_cap.voice_id = voice_id;
  g_cap.rate = rate;
  g_cap.channels = channels;
  g_cap.bps = bytes_per_sample;
  g_cap.bytes = bytes <= sizeof(g_cap.buf) ? bytes : (u32)sizeof(g_cap.buf);
  if (pcm && g_cap.bytes) memcpy(g_cap.buf, pcm, g_cap.bytes);
  ++g_cap.calls;
  return 0;
}

// ActivateAudioInterfaceAsync completion handler (guest ABI: the bridge
// calls it through trt_call_guest, which marshals Win64 registers).
void* g_async_seen_op = nullptr;
i32 TRT_GUEST_ABI async_completed(void*, void* op) {
  g_async_seen_op = op;
  return 0;
}

} // namespace

// ---- bridge fn types (Win64 ABI as the guest sees them) ----
using GetPadding_t = i32(TRT_GUEST_ABI*)(void*, u32*);
using GetBufferSize_t = i32(TRT_GUEST_ABI*)(void*, u32*);
using GetService_t = i32(TRT_GUEST_ABI*)(void*, const void*, void**);
using RenderGetBuffer_t = i32(TRT_GUEST_ABI*)(void*, u32, u8**);
using RenderReleaseBuffer_t = i32(TRT_GUEST_ABI*)(void*, u32, u32);
using CreateEventW_t = u64(TRT_STDCALL*)(void*, bool, bool, const void*);
using WaitForSingleObject_t = u32(TRT_STDCALL*)(u64, u32);
using SleepCVSRW_t = int(TRT_STDCALL*)(void*, void*, u32, u32);
using WakeCV_t = void(TRT_STDCALL*)(void*);
using SRWVoid_t = void(TRT_STDCALL*)(void*);
using Malloc_t = void*(TRT_GUEST_ABI*)(u64);

int main() {
  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_wasapi();
  trt_bridge_register_msvcrt();

  printf("tiramisu WASAPI pacing + condition-variable wake tests\n");

  // ---- build the WASAPI object chain the way Godot does ----
  void* enumerator = nullptr;
  const int enum_hr = trt_wasapi_create_enumerator(nullptr, &enumerator, nullptr);
  CHECK(enum_hr == 0 && enumerator != nullptr,
        "IMMDeviceEnumerator created (CoCreateInstance path)");
  if (enum_hr != 0 || !enumerator) return 1;

  void** enum_vt = *(void***)enumerator;
  void* dev = nullptr;
  // IMMDeviceEnumerator vtbl: QI, AddRef, Release, EnumAudioEndpoints,
  // GetDefaultAudioEndpoint(dataFlow, role, out)
  ((i32(TRT_GUEST_ABI*)(void*, u32, u32, void**))enum_vt[4])(
      enumerator, 0 /*eRender*/, 0, &dev);
  CHECK(dev != nullptr, "GetDefaultAudioEndpoint(eRender) -> device");

  void* client = nullptr;
  // IMMDevice vtbl: QI, AddRef, Release, Activate(riid, clsctx, params, out)
  const int act_hr =
      ((i32(TRT_GUEST_ABI*)(void*, const void*, u32, void*, void**))(
          *(void***)dev)[3])(dev, nullptr, 0, nullptr, &client);
  CHECK(act_hr == 0 && client != nullptr,
        "IMMDevice::Activate -> IAudioClient");
  if (act_hr != 0 || !client) return 1;

  void** cvt = *(void***)client;
  // Initialize(share, flags, 100ms buffer, 0 periodicity, no fmt, no guid):
  // format null keeps the defaults (48000 Hz, stereo, float32).
  const int init_hr = ((i32(TRT_GUEST_ABI*)(void*, u32, u32, i64, i64,
                                            const void*, const void*))
                           cvt[3])(client, 0, 0, 1000000, 0, nullptr, nullptr);
  CHECK(init_hr == 0, "IAudioClient::Initialize accepted");

  u32 buffer_frames = 0;
  ((GetBufferSize_t)cvt[4])(client, &buffer_frames);
  CHECK(buffer_frames >= 4800, "GetBufferSize reports the 100ms buffer");
  using initialize_t = i32(TRT_GUEST_ABI*)(void*, u32, u32, i64, i64,
                                           const void*, const void*);
  const auto initialize = reinterpret_cast<initialize_t>(cvt[3]);
  const i64 very_long_duration = 0x7fffffffffffffffLL;
  const int bounded_hr = initialize(client, 0, 0, very_long_duration, 0,
                                    nullptr, nullptr);
  ((GetBufferSize_t)cvt[4])(client, &buffer_frames);
  CHECK(bounded_hr == 0 && buffer_frames == 96000,
        "Oversized audio duration is limited to two seconds");
  CHECK(initialize(client, 0, 0, 1000000, 0, nullptr, nullptr) == 0,
        "Normal buffer size can be restored");
  ((GetBufferSize_t)cvt[4])(client, &buffer_frames);

  // ---- test 1: padding reflects the submit immediately and decays in
  // real time; reading padding does not consume it ----
  void* render = nullptr;
  // IID_IAudioRenderClient {F294ACFC-3146-4483-A7BF-ADDCA7C260E2}
  const u8 iid_render[16] = {0xFC, 0xAC, 0x94, 0xF2, 0x46, 0x31, 0x83, 0x44,
                             0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2};
  const int svc_hr = ((GetService_t)cvt[14])(client, iid_render, &render);
  CHECK(svc_hr == 0 && render != nullptr,
        "GetService(IAudioRenderClient) -> render client");

  if (render) {
    void** rvt = *(void***)render;
    u8* data = nullptr;
    const u32 half = buffer_frames / 2;
    const int gb_hr = ((RenderGetBuffer_t)rvt[3])(render, half, &data);
    CHECK(gb_hr == 0 && data != nullptr, "render GetBuffer(half) accepted");
    const int rb_hr = ((RenderReleaseBuffer_t)rvt[4])(render, half, 0);
    CHECK(rb_hr == 0, "render ReleaseBuffer(half) accepted");

    u32 padding = 0;
    ((GetPadding_t)cvt[6])(client, &padding);
    CHECK(padding >= half / 2 && padding <= buffer_frames,
          "padding reflects the just-submitted frames immediately");
    u32 padding_again = 0;
    ((GetPadding_t)cvt[6])(client, &padding_again);
    CHECK(padding_again >= half / 2,
          "reading padding does not consume it (no destructive read)");

    // decay: within 3 device-seconds the buffer must drain (real time)
    const u64 deadline = now_ms() + 3000;
    u32 drained = 0;
    while (now_ms() < deadline) {
      u32 p = 0;
      ((GetPadding_t)cvt[6])(client, &p);
      if (p == 0) {
        drained = 1;
        break;
      }
      usleep(20000);
    }
    CHECK(drained, "padding decays to 0 in real time (device consumption)");
  }

  // ---- test 2: the pump signals the guest's period event ----
  {
    auto pCreateEvent =
        (CreateEventW_t)trt_resolve_module(nullptr, "kernel32.dll",
                                           "CreateEventW", 0);
    auto pWait = (WaitForSingleObject_t)trt_resolve_module(
        nullptr, "kernel32.dll", "WaitForSingleObject", 0);
    if (pCreateEvent && pWait) {
      const u64 ev = pCreateEvent(nullptr, false /*auto-reset*/, false, nullptr);
      CHECK(ev != 0, "CreateEventW for the WASAPI period event");
      ((i32(TRT_GUEST_ABI*)(void*, void*))cvt[13])(client, (void*)(uintptr_t)ev);
      ((i32(TRT_GUEST_ABI*)(void*))cvt[10])(client);  // Start

      // the pump fires every ~10ms; over 120ms an auto-reset event must be
      // signalled several times (each successful 0-timeout wait consumes it)
      int wakes = 0;
      const u64 deadline = now_ms() + 120;
      while (now_ms() < deadline) {
        if (pWait(ev, 0) == 0) ++wakes;
        usleep(1000);
      }
      CHECK(wakes >= 3, "the pump signals the period event at device cadence");
    } else {
      CHECK(false, "event fns resolvable (kernel32)");
    }
  }

  // ---- test 3: CV wake atomicity (the lost-wakeup wedge) ----
  {
    auto pInitSRW = (SRWVoid_t)trt_resolve_module(nullptr, "kernel32.dll",
                                                  "InitializeSRWLock", 0);
    auto pAcqEx = (SRWVoid_t)trt_resolve_module(
        nullptr, "kernel32.dll", "AcquireSRWLockExclusive", 0);
    auto pRelEx = (SRWVoid_t)trt_resolve_module(
        nullptr, "kernel32.dll", "ReleaseSRWLockExclusive", 0);
    auto pSleep = (SleepCVSRW_t)trt_resolve_module(
        nullptr, "kernel32.dll", "SleepConditionVariableSRW", 0);
    auto pWake = (WakeCV_t)trt_resolve_module(nullptr, "kernel32.dll",
                                              "WakeConditionVariable", 0);
    auto pWakeAll = (WakeCV_t)trt_resolve_module(nullptr, "kernel32.dll",
                                                 "WakeAllConditionVariable", 0);
    CHECK(pInitSRW && pAcqEx && pRelEx && pSleep && pWake && pWakeAll,
          "SRW/condition-variable fns resolvable");

    if (pInitSRW && pAcqEx && pRelEx && pSleep && pWake && pWakeAll) {
      int lost = 0;
      for (int round = 0; round < 50; ++round) {
        // canonical producer/consumer shape: consumer waits on the CV while
        // the producer sets the flag under the just-released lock and wakes.
        void* srw = malloc(64);
        void* cv = malloc(64);
        memset(srw, 0, 64);
        memset(cv, 0, 64);
        pInitSRW(srw);

        std::atomic<int> flag{0};
        std::atomic<int> woke{0};

        std::thread consumer([&]() {
          // canonical Win32 CV loop: the lock is held across the predicate
          // check; SleepConditionVariableSRW returns with the lock
          // RE-ACQUIRED (SRW is not recursive — never re-acquire in the
          // loop). INFINITE: a lost wakeup must surface as a parked thread,
          // which the unstick below resolves for a clean exit.
          pAcqEx(srw);
          while (!flag.load(std::memory_order_acquire)) {
            pSleep(cv, srw, 0xFFFFFFFFu, 0);
          }
          pRelEx(srw);
          woke.store(1, std::memory_order_release);
        });

        // let the consumer acquire + park first
        usleep(2000);
        pAcqEx(srw);
        flag.store(1, std::memory_order_release);
        if (round % 2) pWakeAll(cv);
        else pWake(cv);
        pRelEx(srw);

        // the consumer must wake and exit on its own; a lost wakeup parks
        // it forever (the measured boot wedge)
        const u64 deadline = now_ms() + 4000;
        while (now_ms() < deadline && !woke.load(std::memory_order_acquire)) {
          usleep(1000);
        }
        if (!woke.load(std::memory_order_acquire)) {
          ++lost;
          fprintf(stderr, "  [test] LOST WAKEUP on round %d\n", round);
          // unstick: set the flag and wake-all so the parked consumer's
          // INFINITE wait releases and it exits (keeps the process clean)
          pAcqEx(srw);
          flag.store(1, std::memory_order_release);
          pWakeAll(cv);
          pRelEx(srw);
        }
        consumer.join();
        free(srw);
        free(cv);
      }
      CHECK(lost == 0, "50 producer/consumer rounds: every waiter woke");
    }
  }

  // ---- test 4: huge-allocation probe names and refuses absurd sizes ----
  {
    auto pm = (Malloc_t)trt_resolve_module(nullptr, "msvcrt.dll", "malloc", 0);
    CHECK(pm != nullptr, "msvcrt.dll!malloc resolvable");
    if (pm) {
      void* small = pm(1024);
      CHECK(small != nullptr, "malloc(1024) succeeds");
      g_large_allocation_logged.store(false, std::memory_order_relaxed);
      void* huge = pm(1073741824u /*1 GB, absurd for a game alloc*/);
      CHECK(huge == nullptr, "malloc(1GB) refused -> NULL (fail-visible)");
      CHECK(g_large_allocation_logged.load(std::memory_order_relaxed),
            "the refused allocation is named in the log");
    }
  }

  // ---- test 5: Unity/Cuphead 16-bit PCM passthrough ----
  // Cuphead initializes WASAPI at 48 kHz stereo 16-bit PCM. The bridge must
  // deliver the guest-written samples to the voice sink verbatim (volume 1.0,
  // no SILENT flag). If the guest writes a known pattern, the submitted
  // PCM16 must match it exactly and be non-zero. This locks in the exact
  // format path the game uses; it also pins the SILENT-flag and
  // master-volume-0 zeroing behaviour so a console run can tell "guest
  // wrote zeros" apart from "the bridge zeroed the data".
  {
    trt_audio_set_voice_hook(&capture_voice, nullptr);
    void* client2 = nullptr;
    const int act2_hr =
        ((i32(TRT_GUEST_ABI*)(void*, const void*, u32, void*, void**))(
            *(void***)dev)[3])(dev, nullptr, 0, nullptr, &client2);
    CHECK(act2_hr == 0 && client2 != nullptr,
          "unity-audio: second IAudioClient created");
    if (client2) {
      void** cvt2 = *(void***)client2;
      // Plain WAVEFORMATEX, 48 kHz stereo 16-bit PCM (the Cuphead format).
      struct wavefmt_pcm {
        u16 tag;
        u16 ch;
        u32 rate;
        u32 avg;
        u16 align;
        u16 bits;
        u16 cb;
      };
      wavefmt_pcm fmt16{};
      fmt16.tag = 1;
      fmt16.ch = 2;
      fmt16.rate = 48000;
      fmt16.avg = 48000 * 4;
      fmt16.align = 4;
      fmt16.bits = 16;
      fmt16.cb = 0;
      const int init16_hr =
          ((initialize_t)cvt2[3])(client2, 0, 0, 1000000, 0, &fmt16, nullptr);
      CHECK(init16_hr == 0, "unity-audio: Initialize(16-bit PCM) accepted");
      const u8 iid_render2[16] = {0xFC, 0xAC, 0x94, 0xF2, 0x46, 0x31, 0x83,
                                  0x44, 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2,
                                  0x60, 0xE2};
      void* render2 = nullptr;
      const int svc2_hr =
          ((GetService_t)cvt2[14])(client2, iid_render2, &render2);
      CHECK(svc2_hr == 0 && render2 != nullptr,
            "unity-audio: GetService(IAudioRenderClient)");
      if (render2) {
        void** rvt2 = *(void***)render2;
        // Known non-zero pattern: deterministic, covers negative/positive.
        const u32 frames = 512;
        u8* data = nullptr;
        const int gb_hr = ((RenderGetBuffer_t)rvt2[3])(render2, frames, &data);
        CHECK(gb_hr == 0 && data != nullptr, "unity-audio: GetBuffer(512)");
        i16 pattern[1024];
        for (u32 i = 0; i < frames * 2; ++i)
          pattern[i] = (i16)(((i * 1234) % 20000) - 10000);
        if (data) memcpy(data, pattern, sizeof(pattern));
        g_cap.calls = 0;
        g_cap.bytes = 0;
        const int rb_hr = ((RenderReleaseBuffer_t)rvt2[4])(render2, frames, 0);
        CHECK(rb_hr == 0, "unity-audio: ReleaseBuffer(512, flags=0)");
        CHECK(g_cap.calls == 1, "unity-audio: voice hook got the submit");
        CHECK(g_cap.bytes == frames * 4,
              "unity-audio: submitted bytes == 512 frames stereo i16");
        bool match = g_cap.bytes == frames * 4;
        if (match) {
          match = memcmp(g_cap.buf, pattern, sizeof(pattern)) == 0;
        }
        CHECK(match, "unity-audio: submitted PCM16 == guest-written pattern");
        bool nonzero = false;
        for (u32 i = 0; i < g_cap.bytes / 2 && !nonzero; ++i) {
          if (((const i16*)g_cap.buf)[i] != 0) nonzero = true;
        }
        CHECK(nonzero, "unity-audio: submitted PCM16 is non-zero (audible)");

        // SILENT flag: the bridge must submit zeros even when the guest
        // wrote a pattern (that is what the flag means).
        u8* data2 = nullptr;
        ((RenderGetBuffer_t)rvt2[3])(render2, frames, &data2);
        if (data2) memcpy(data2, pattern, sizeof(pattern));
        g_cap.calls = 0;
        ((RenderReleaseBuffer_t)rvt2[4])(render2, frames, 0x2u);
        bool allzero = g_cap.calls == 1;
        for (u32 i = 0; i < g_cap.bytes / 2 && allzero; ++i) {
          if (((const i16*)g_cap.buf)[i] != 0) allzero = false;
        }
        CHECK(allzero, "unity-audio: SILENT flag submits zeros");

        // Master volume 0 must silence; back to 1.0 must restore.
        void* vol2 = nullptr;
        const u8 iid_vol[16] = {0x98, 0x54, 0xCE, 0x87, 0xD6, 0x68, 0xE5,
                                0x44, 0x92, 0x15, 0x6D, 0xA4, 0x7E, 0xF8,
                                0x83, 0xD8};
        const int vol_hr = ((GetService_t)cvt2[14])(client2, iid_vol, &vol2);
        CHECK(vol_hr == 0 && vol2 != nullptr,
              "unity-audio: GetService(ISimpleAudioVolume)");
        if (vol2) {
          void** vvt = *(void***)vol2;
          using SetVol_t = i32(TRT_GUEST_ABI*)(void*, float, const void*);
          ((SetVol_t)vvt[3])(vol2, 0.0f, nullptr);
          u8* data3 = nullptr;
          ((RenderGetBuffer_t)rvt2[3])(render2, frames, &data3);
          if (data3) memcpy(data3, pattern, sizeof(pattern));
          g_cap.calls = 0;
          ((RenderReleaseBuffer_t)rvt2[4])(render2, frames, 0);
          bool vol0zero = g_cap.calls == 1;
          for (u32 i = 0; i < g_cap.bytes / 2 && vol0zero; ++i) {
            if (((const i16*)g_cap.buf)[i] != 0) vol0zero = false;
          }
          CHECK(vol0zero, "unity-audio: master volume 0 submits zeros");
          ((SetVol_t)vvt[3])(vol2, 1.0f, nullptr);
          u8* data4 = nullptr;
          ((RenderGetBuffer_t)rvt2[3])(render2, frames, &data4);
          if (data4) memcpy(data4, pattern, sizeof(pattern));
          g_cap.calls = 0;
          ((RenderReleaseBuffer_t)rvt2[4])(render2, frames, 0);
          bool restored = g_cap.calls == 1 && g_cap.bytes == frames * 4 &&
                          memcmp(g_cap.buf, pattern, sizeof(pattern)) == 0;
          CHECK(restored, "unity-audio: master volume 1.0 restores pattern");
        }
      }
      ((i32(TRT_GUEST_ABI*)(void*))cvt2[2])(client2);
    }
    trt_audio_set_voice_hook(nullptr, nullptr);
  }
  // ---- test 6: ISpatialAudioClient (TLOU "Couldn't activate
  // SpatialAudioClient") + documented-failure import surface ----
  {
    trt_bridge_register_dbghelp();
    trt_bridge_register_nvapi();
    trt_bridge_register_audio();
    trt_audio_set_voice_hook(&capture_voice, nullptr);

    // IID_ISpatialAudioClient {BBF8E066-AAAA-49BE-9A4D-FD2A858EA27F}
    const u8 iid_spatial[16] = {0x66, 0xE0, 0xF8, 0xBB, 0xAA, 0xAA, 0xBE, 0x49,
                                0x9A, 0x4D, 0xFD, 0x2A, 0x85, 0x8E, 0xA2, 0x7F};
    // IID_ISpatialAudioObjectRenderStream
    // {BAB5F473-B423-477B-85F5-B5A332A04153}
    const u8 iid_stream[16] = {0x73, 0xF4, 0xB5, 0xBA, 0x23, 0xB4, 0x7B, 0x47,
                               0x85, 0xF5, 0xB5, 0xA3, 0x32, 0xA0, 0x41, 0x53};
    const u8 iid_unknown[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                                0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00};
    void* spatial = nullptr;
    const int sp_hr =
        ((i32(TRT_GUEST_ABI*)(void*, const void*, u32, void*, void**))(
            *(void***)dev)[3])(dev, iid_spatial, 0, nullptr, &spatial);
    CHECK(sp_hr == 0 && spatial != nullptr,
          "spatial: IMMDevice::Activate(ISpatialAudioClient) -> S_OK");
    void* bogus = nullptr;
    const int bogus_hr =
        ((i32(TRT_GUEST_ABI*)(void*, const void*, u32, void*, void**))(
            *(void***)dev)[3])(dev, iid_unknown, 0, nullptr, &bogus);
    CHECK(bogus_hr == (i32)0x80004002u && bogus == nullptr,
          "spatial: Activate(unknown IID) still E_NOINTERFACE");

    if (spatial) {
      void** svt = *(void***)spatial;
      // QI round-trip + unknown
      void* qi = nullptr;
      const int qi_hr =
          ((i32(TRT_GUEST_ABI*)(void*, const void*, void**))svt[0])(
              spatial, iid_spatial, &qi);
      CHECK(qi_hr == 0 && qi == spatial, "spatial: QI(ISpatialAudioClient)");
      if (qi) ((u32(TRT_GUEST_ABI*)(void*))svt[2])(qi);
      void* qi_bad = nullptr;
      const int qi_bad_hr =
          ((i32(TRT_GUEST_ABI*)(void*, const void*, void**))svt[0])(
              spatial, iid_unknown, &qi_bad);
      CHECK(qi_bad_hr == (i32)0x80004002u && qi_bad == nullptr,
            "spatial: QI(unknown) -> E_NOINTERFACE");

      // GetStaticObjectPosition(FrontLeft=0x2) slot 3
      float px = 0, py = 0, pz = 0;
      const int pos_hr =
          ((i32(TRT_GUEST_ABI*)(void*, u32, float*, float*, float*))svt[3])(
              spatial, 0x2, &px, &py, &pz);
      CHECK(pos_hr == 0 && px < -0.7f && pz < -0.7f,
            "spatial: GetStaticObjectPosition(FrontLeft) is front-left");
      // GetNativeStaticObjectTypeMask slot 4: 7.1 bed = 0x1FE
      u32 mask = 0;
      ((i32(TRT_GUEST_ABI*)(void*, u32*))svt[4])(spatial, &mask);
      CHECK(mask == 0x1FEu, "spatial: native static mask is the 7.1 bed");
      // GetMaxDynamicObjectCount slot 5
      u32 max_dyn = 0;
      ((i32(TRT_GUEST_ABI*)(void*, u32*))svt[5])(spatial, &max_dyn);
      CHECK(max_dyn == 64, "spatial: GetMaxDynamicObjectCount == 64");
      // GetSupportedAudioObjectFormatEnumerator slot 6
      void* fmt_enum = nullptr;
      const int fe_hr = ((i32(TRT_GUEST_ABI*)(void*, void**))svt[6])(
          spatial, &fmt_enum);
      CHECK(fe_hr == 0 && fmt_enum != nullptr,
            "spatial: format enumerator created");
      if (fmt_enum) {
        void** fevt = *(void***)fmt_enum;
        u32 fmt_count = 0;
        ((i32(TRT_GUEST_ABI*)(void*, u32*))fevt[3])(fmt_enum, &fmt_count);
        CHECK(fmt_count == 2, "spatial: enumerator lists 2 object formats");
        void* fmt0 = nullptr;
        const int gf_hr =
            ((i32(TRT_GUEST_ABI*)(void*, u32, void**))fevt[4])(fmt_enum, 0,
                                                               &fmt0);
        // WAVEFORMATEX: tag u16 @0, channels u16 @2, rate u32 @4
        CHECK(gf_hr == 0 && fmt0 && *(u16*)fmt0 == 3 &&
                  *((u16*)fmt0 + 1) == 1 && *(u32*)((u8*)fmt0 + 4) == 48000,
              "spatial: preferred object format is mono float32 48k");
        ((u32(TRT_GUEST_ABI*)(void*))fevt[2])(fmt_enum);
      }
      // Mono float32 object format for IsFormatSupported/GetMaxFrameCount/
      // ActivateSpatialAudioStream.
      struct wavefmt {
        u16 tag; u16 ch; u32 rate; u32 avg; u16 align; u16 bits; u16 cb;
      };
      wavefmt obj_fmt{};
      obj_fmt.tag = 3; obj_fmt.ch = 1; obj_fmt.rate = 48000;
      obj_fmt.avg = 48000 * 4; obj_fmt.align = 4; obj_fmt.bits = 32;
      const int fmt_ok_hr =
          ((i32(TRT_GUEST_ABI*)(void*, const void*))svt[8])(spatial, &obj_fmt);
      CHECK(fmt_ok_hr == 0, "spatial: IsAudioObjectFormatSupported(mono f32)");
      wavefmt bad_fmt = obj_fmt;
      bad_fmt.ch = 8; bad_fmt.align = 32; bad_fmt.avg = 48000 * 32;
      const int fmt_bad_hr =
          ((i32(TRT_GUEST_ABI*)(void*, const void*))svt[8])(spatial, &bad_fmt);
      CHECK(fmt_bad_hr == (i32)0x88890008u,
            "spatial: 8ch object format -> AUDCLNT_E_UNSUPPORTED_FORMAT");
      u32 max_frames = 0;
      ((i32(TRT_GUEST_ABI*)(void*, const void*, u32*))svt[7])(
          spatial, &obj_fmt, &max_frames);
      CHECK(max_frames == 480, "spatial: GetMaxFrameCount == 480 (10ms)");
      // IsSpatialAudioStreamAvailable slot 9
      const int avail_hr =
          ((i32(TRT_GUEST_ABI*)(void*, const void*, const void*))svt[9])(
              spatial, iid_stream, nullptr);
      CHECK(avail_hr == 0, "spatial: render stream available");
      const int unavail_hr =
          ((i32(TRT_GUEST_ABI*)(void*, const void*, const void*))svt[9])(
              spatial, iid_unknown, nullptr);
      CHECK(unavail_hr == (i32)0x88890107u,
            "spatial: unknown stream -> SPTLAUDCLNT_E_STREAM_NOT_AVAILABLE");

      // ActivateSpatialAudioStream slot 10, PROPVARIANT VT_BLOB params.
      auto pCreateEvent2 =
          (CreateEventW_t)trt_resolve_module(nullptr, "kernel32.dll",
                                             "CreateEventW", 0);
      auto pWait2 = (WaitForSingleObject_t)trt_resolve_module(
          nullptr, "kernel32.dll", "WaitForSingleObject", 0);
      const u64 stream_ev =
          pCreateEvent2 ? pCreateEvent2(nullptr, false, false, nullptr) : 0;
      struct activation_params {
        const void* object_format;
        u32 static_mask;
        u32 min_dynamic;
        u32 max_dynamic;
        u32 category;
        void* event_handle;
        void* notify;
      };
      activation_params ap{};
      ap.object_format = &obj_fmt;
      ap.static_mask = 0x2 | 0x8;  // FrontLeft | FrontCenter
      ap.min_dynamic = 0;
      ap.max_dynamic = 4;
      ap.category = 0;
      ap.event_handle = (void*)(uintptr_t)stream_ev;
      ap.notify = nullptr;
      struct propvariant_blob {
        u16 vt; u16 r1; u16 r2; u16 r3; u32 cb; u32 pad; const void* data;
      };
      propvariant_blob pv{};
      pv.vt = 65;  // VT_BLOB
      pv.cb = (u32)sizeof(ap);
      pv.data = &ap;
      void* stream = nullptr;
      const int stream_hr =
          ((i32(TRT_GUEST_ABI*)(void*, const void*, const void*, void**))
               svt[10])(spatial, &pv, iid_stream, &stream);
      CHECK(stream_hr == 0 && stream != nullptr,
            "spatial: ActivateSpatialAudioStream -> S_OK");
      void* stream_bad = nullptr;
      const int stream_bad_hr =
          ((i32(TRT_GUEST_ABI*)(void*, const void*, const void*, void**))
               svt[10])(spatial, &pv, iid_unknown, &stream_bad);
      CHECK(stream_bad_hr == (i32)0x80004002u && stream_bad == nullptr,
            "spatial: ActivateSpatialAudioStream(unknown riid) E_NOINTERFACE");

      if (stream) {
        void** stvt = *(void***)stream;
        using Begin_t = i32(TRT_GUEST_ABI*)(void*, u32*, u32*);
        using End_t = i32(TRT_GUEST_ABI*)(void*);
        using ActivateObj_t = i32(TRT_GUEST_ABI*)(void*, u32, void**);
        using ObjGetBuffer_t = i32(TRT_GUEST_ABI*)(void*, u8**, u32*);
        const auto begin = (Begin_t)stvt[8];
        const auto end = (End_t)stvt[9];
        const auto activate_obj = (ActivateObj_t)stvt[10];

        // Start signals the stream event at period cadence.
        ((i32(TRT_GUEST_ABI*)(void*))stvt[5])(stream);  // Start
        int wakes = 0;
        if (pWait2 && stream_ev) {
          const u64 deadline = now_ms() + 120;
          while (now_ms() < deadline) {
            if (pWait2(stream_ev, 0) == 0) ++wakes;
            usleep(1000);
          }
        }
        CHECK(wakes >= 3, "spatial: Start signals event at 10ms cadence");
        ((i32(TRT_GUEST_ABI*)(void*))stvt[6])(stream);  // Stop

        // End without Begin is out of order.
        CHECK(end(stream) == (i32)0x88890101u,
              "spatial: EndUpdating without Begin -> OUT_OF_ORDER");

        // Pass 1: one dynamic object hard right, constant 0.5.
        void* dyn_right = nullptr;
        const int dyn_hr = activate_obj(stream, 0x1 /*Dynamic*/, &dyn_right);
        CHECK(dyn_hr == 0 && dyn_right != nullptr,
              "spatial: ActivateSpatialAudioObject(Dynamic)");
        u32 avail = 0, frames = 0;
        CHECK(begin(stream, &avail, &frames) == 0 && frames == 480,
              "spatial: BeginUpdating frameCount == 480");
        CHECK(avail == 3, "spatial: available dynamic == max(4) - used(1)");
        CHECK(begin(stream, &avail, &frames) == (i32)0x88890101u,
              "spatial: BeginUpdating twice -> OUT_OF_ORDER");
        if (dyn_right) {
          void** ovt = *(void***)dyn_right;
          u8* buf = nullptr;
          u32 buf_len = 0;
          const int gb_hr = ((ObjGetBuffer_t)ovt[3])(dyn_right, &buf, &buf_len);
          CHECK(gb_hr == 0 && buf && buf_len == 480 * 4,
                "spatial: object GetBuffer == 480 mono float frames");
          if (buf) {
            float* s = (float*)buf;
            for (u32 i = 0; i < 480; ++i) s[i] = 0.5f;
          }
          ((i32(TRT_GUEST_ABI*)(void*, float, float, float))ovt[7])(
              dyn_right, 1.0f, 0.0f, 0.0f);  // hard right, 1 m
          int active = 0;
          ((i32(TRT_GUEST_ABI*)(void*, int*))ovt[5])(dyn_right, &active);
          CHECK(active == 1, "spatial: object IsActive after GetBuffer");
        }
        g_cap.calls = 0; g_cap.bytes = 0;
        CHECK(end(stream) == 0, "spatial: EndUpdating pass 1");
        CHECK(g_cap.calls == 1 && g_cap.bytes == 480 * 4 &&
                  g_cap.channels == 2 && g_cap.rate == 48000,
              "spatial: mix submitted as 480 stereo frames @48k");
        {
          const i16* pcm = (const i16*)g_cap.buf;
          CHECK(pcm[0] == 0 && pcm[1] > 16000 && pcm[1] < 16700,
                "spatial: hard-right object mixes to R only (~0.5 FS)");
        }

        // Pass 2: front dynamic object; the right object supplies no
        // buffer, so it is implicitly ended (documented lifecycle).
        void* dyn_front = nullptr;
        activate_obj(stream, 0x1, &dyn_front);
        begin(stream, &avail, &frames);
        if (dyn_front) {
          void** ovt = *(void***)dyn_front;
          u8* buf = nullptr; u32 buf_len = 0;
          ((ObjGetBuffer_t)ovt[3])(dyn_front, &buf, &buf_len);
          if (buf) {
            float* s = (float*)buf;
            for (u32 i = 0; i < 480; ++i) s[i] = 0.5f;
          }
          ((i32(TRT_GUEST_ABI*)(void*, float, float, float))ovt[7])(
              dyn_front, 0.0f, 0.0f, -1.0f);  // front centre, 1 m
        }
        g_cap.calls = 0;
        end(stream);
        {
          const i16* pcm = (const i16*)g_cap.buf;
          // equal-power centre: 0.5 * cos(pi/4) * 32767 ~= 11585
          CHECK(pcm[0] > 11000 && pcm[0] < 12200 && pcm[0] == pcm[1],
                "spatial: front object mixes equal-power L==R");
        }
        if (dyn_right) {
          void** ovt = *(void***)dyn_right;
          int active = 1;
          ((i32(TRT_GUEST_ABI*)(void*, int*))ovt[5])(dyn_right, &active);
          CHECK(active == 0,
                "spatial: no-buffer pass implicitly ends the object");
          begin(stream, &avail, &frames);
          u8* buf = nullptr; u32 buf_len = 0;
          const int gb_hr = ((ObjGetBuffer_t)ovt[3])(dyn_right, &buf, &buf_len);
          CHECK(gb_hr == (i32)0x88890102u,
                "spatial: ended object GetBuffer -> RESOURCES_INVALIDATED");
          end(stream);
        }

        // Pass 3: static FrontLeft bed channel, constant 0.25. The front
        // dynamic object is implicitly ended by this pass.
        void* bed_left = nullptr;
        const int bed_hr = activate_obj(stream, 0x2 /*FrontLeft*/, &bed_left);
        CHECK(bed_hr == 0 && bed_left != nullptr,
              "spatial: ActivateSpatialAudioObject(FrontLeft)");
        void* bed_dup = nullptr;
        CHECK(activate_obj(stream, 0x2, &bed_dup) == (i32)0x8889010Cu &&
                  bed_dup == nullptr,
              "spatial: duplicate static channel -> OBJECT_ALREADY_ACTIVE");
        void* bed_top = nullptr;
        CHECK(activate_obj(stream, 0x200 /*TopFrontLeft*/, &bed_top) ==
                      (i32)0x8889010Bu &&
                  bed_top == nullptr,
              "spatial: static channel outside mask -> NOT_AVAILABLE");
        begin(stream, &avail, &frames);
        if (bed_left) {
          void** ovt = *(void***)bed_left;
          u8* buf = nullptr; u32 buf_len = 0;
          ((ObjGetBuffer_t)ovt[3])(bed_left, &buf, &buf_len);
          if (buf) {
            float* s = (float*)buf;
            for (u32 i = 0; i < 480; ++i) s[i] = 0.25f;
          }
          u32 otype = 0;
          ((i32(TRT_GUEST_ABI*)(void*, u32*))ovt[6])(bed_left, &otype);
          CHECK(otype == 0x2, "spatial: GetAudioObjectType == FrontLeft");
        }
        g_cap.calls = 0;
        end(stream);
        {
          const i16* pcm = (const i16*)g_cap.buf;
          CHECK(pcm[0] > 7800 && pcm[0] < 8600 && pcm[1] == 0,
                "spatial: FrontLeft bed mixes to L only (~0.25 FS)");
        }

        // Pass 4: SetEndOfStream(10) truncates the mix; SetVolume(0.5)
        // halves it. Front object, constant 1.0 -> L=R=0.5*0.7071 FS for
        // the first 10 frames, silence after.
        void* dyn_eos = nullptr;
        activate_obj(stream, 0x1, &dyn_eos);
        begin(stream, &avail, &frames);
        if (dyn_eos) {
          void** ovt = *(void***)dyn_eos;
          u8* buf = nullptr; u32 buf_len = 0;
          ((ObjGetBuffer_t)ovt[3])(dyn_eos, &buf, &buf_len);
          if (buf) {
            float* s = (float*)buf;
            for (u32 i = 0; i < 480; ++i) s[i] = 1.0f;
          }
          ((i32(TRT_GUEST_ABI*)(void*, float, float, float))ovt[7])(
              dyn_eos, 0.0f, 0.0f, -1.0f);
          ((i32(TRT_GUEST_ABI*)(void*, float))ovt[8])(dyn_eos, 0.5f);
          ((i32(TRT_GUEST_ABI*)(void*, u32))ovt[4])(dyn_eos, 10);
        }
        g_cap.calls = 0;
        end(stream);
        {
          const i16* pcm = (const i16*)g_cap.buf;
          CHECK(pcm[0] > 11000 && pcm[0] < 12200,
                "spatial: SetVolume(0.5) halves the mix");
          CHECK(pcm[100 * 2] == 0 && pcm[100 * 2 + 1] == 0,
                "spatial: SetEndOfStream(10) silences later frames");
        }
        if (dyn_right) ((u32(TRT_GUEST_ABI*)(void*))(*(void***)dyn_right)[2])(dyn_right);
        if (dyn_front) ((u32(TRT_GUEST_ABI*)(void*))(*(void***)dyn_front)[2])(dyn_front);
        if (bed_left) ((u32(TRT_GUEST_ABI*)(void*))(*(void***)bed_left)[2])(bed_left);
        if (dyn_eos) ((u32(TRT_GUEST_ABI*)(void*))(*(void***)dyn_eos)[2])(dyn_eos);
        ((u32(TRT_GUEST_ABI*)(void*))stvt[2])(stream);
      }
      ((u32(TRT_GUEST_ABI*)(void*))svt[2])(spatial);
    }

    // ActivateAudioInterfaceAsync path (mmdevapi.dll).
    {
      using Async_t = i32(TRT_GUEST_ABI*)(const u16*, const void*, void*,
                                          void*, void**);
      auto pAsync = (Async_t)trt_resolve_module(
          nullptr, "mmdevapi.dll", "ActivateAudioInterfaceAsync", 0);
      CHECK(pAsync != nullptr, "spatial: ActivateAudioInterfaceAsync resolves");
      if (pAsync) {
        struct handler_obj { void** vtbl; };
        static void* handler_vt[4] = {nullptr, nullptr, nullptr,
                                      (void*)&async_completed};
        handler_obj handler{handler_vt};
        void* op = nullptr;
        const int async_hr = pAsync(nullptr, iid_spatial, nullptr, &handler,
                                    &op);
        CHECK(async_hr == 0 && op != nullptr && g_async_seen_op == op,
              "spatial: async activation completes via handler");
        if (op) {
          void** ovt = *(void***)op;
          i32 result = -1;
          void* iface = nullptr;
          const int gr_hr =
              ((i32(TRT_GUEST_ABI*)(void*, i32*, void**))ovt[3])(op, &result,
                                                                 &iface);
          CHECK(gr_hr == 0 && result == 0 && iface != nullptr,
                "spatial: GetActivateResult -> S_OK + ISpatialAudioClient");
          if (iface) ((u32(TRT_GUEST_ABI*)(void*))(*(void***)iface)[2])(iface);
          ((u32(TRT_GUEST_ABI*)(void*))ovt[2])(op);
        }
      }
    }

    // Documented-failure import surface (TLOU missing imports).
    {
      using Fail_t = i32(TRT_GUEST_ABI*)(void*, void*, void*, void*);
      auto ags_dx12 = (Fail_t)trt_resolve_module(
          nullptr, "amd_ags_x64.dll",
          "agsDriverExtensionsDX12_CreateDevice", 0);
      CHECK(ags_dx12 && ags_dx12(nullptr, nullptr, nullptr, nullptr) == 1,
            "imports: agsDriverExtensionsDX12_CreateDevice -> AGS_FAILURE");
      auto ags_ver = (i32(TRT_GUEST_ABI*)(const char*, unsigned))
          trt_resolve_module(nullptr, "amd_ags_x64.dll",
                             "agsCheckDriverVersion", 0);
      CHECK(ags_ver && ags_ver("0.0", 0) == 1,
            "imports: agsCheckDriverVersion -> AGS_FAILURE");
      auto enum_certs =
          (i32(TRT_GUEST_ABI*)(void*, u32, u32*, u32*, u32))
              trt_resolve_module(nullptr, "imagehlp.dll",
                                 "ImageEnumerateCertificates", 0);
      u32 cert_count = 99;
      CHECK(enum_certs &&
                enum_certs(nullptr, 0, &cert_count, nullptr, 0) == 0 &&
                cert_count == 0,
            "imports: ImageEnumerateCertificates -> FALSE, count 0");
      void* redist_ord1 = trt_resolve_module(nullptr, "xaudio2_9redist.dll",
                                             "#1", 0);
      void* xa_create = trt_resolve_module(nullptr, "xaudio2_9.dll",
                                           "XAudio2Create", 0);
      CHECK(redist_ord1 && redist_ord1 == xa_create,
            "imports: XAudio2_9Redist #1 == XAudio2Create");
      auto sql_alloc = (i16(TRT_GUEST_ABI*)(void*, void*, void*, void*))
          trt_resolve_module(nullptr, "odbc32.dll", "SQLAllocHandle", 0);
      CHECK(sql_alloc &&
                sql_alloc(nullptr, nullptr, nullptr, nullptr) == -1,
            "imports: SQLAllocHandle -> SQL_ERROR");
      void* sql_ord = trt_resolve_module(nullptr, "odbc32.dll", "#24", 0);
      CHECK(sql_ord && sql_ord == (void*)sql_alloc,
            "imports: odbc32 #24 == SQLAllocHandle");
    }
    trt_audio_set_voice_hook(nullptr, nullptr);
  }
  ((i32(TRT_GUEST_ABI*)(void*))cvt[11])(client);  // Stop
  if (render) {
    ((u32(TRT_GUEST_ABI*)(void*))(*(void***)render)[2])(render);
  }
  ((u32(TRT_GUEST_ABI*)(void*))cvt[2])(client);
  ((u32(TRT_GUEST_ABI*)(void*))(*(void***)dev)[2])(dev);
  ((u32(TRT_GUEST_ABI*)(void*))enum_vt[2])(enumerator);

  printf("\nRESULT: %s\n", failures ? "FAILURES" : "ALL PASS");
  return failures ? 1 : 0;
}

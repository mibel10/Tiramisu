// tiramisu/tests/test_steam_nvapi_w2.cpp
// Wave 2 Steamworks + NVAPI hardening checks.
// - SteamUserStats011/012 keep RequestCurrentStats at slot 0; 013 does not.
// - Stats/achievement events are queued and delivered once through RunCallbacks.
// - StoreStats reports UserStatsStored; SetAchievement reports UserAchievementStored.
// - RemoteStorage quota reflects bytes used; async read/write complete with
//   real call handles; streamed writes land on the VFS.
// - Apps: DLC installed follows the imported library; language follows locale.
// - Friends 017 SetPersonaName applies locally and returns a completed call.
// - Overlay activation reports open then closed; gamepad text reports dismissed.
// - SteamInput001/002 legacy layout vs SteamInput005/006 layout.
// - NVAPI keeps its honest no-NVIDIA answers.
#include "../src/trt/bridge_steam.h"
#include "../src/trt/bridge_nvapi.h"
#include "../src/trt/trt.h"

#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <cstring>

static int failures = 0;
static int checks = 0;
#define CHECK(cond, what)                                            \
  do {                                                               \
    ++checks;                                                        \
    if (cond) {                                                      \
      printf("PASS %s\n", what);                                     \
    } else {                                                         \
      printf("FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);          \
      ++failures;                                                    \
    }                                                                \
  } while (0)

extern "C" {
void* trt_SteamInternal_CreateInterface(const char* version);
int trt_SteamAPI_Init(void);
void trt_SteamAPI_RunCallbacks(void);
void trt_SteamAPI_RegisterCallback(void* cb, int id);
void trt_SteamAPI_UnregisterCallback(void* cb);
int trt_SteamAPI_IsAPICallCompleted(u64 h, int* failed);
int trt_SteamAPI_GetAPICallResult(u64 h, void* buf, int cub, int expected, int* failed);
int trt_SteamAPI_ManualDispatch_GetNextCallback(int pipe, void* msg);
void trt_SteamAPI_ManualDispatch_FreeLastCallback(int pipe);
void trt_steam_set_owned_appids(const u32* ids, int count);
int trt_bridge_register_steam(void);
int trt_bridge_register_nvapi(void);
extern struct fake_steam_iface g_steam_userstats012_obj;
}

template <typename R, typename... A>
using ms_fn = R(__attribute__((ms_abi)) *)(A...);

static const void* slot_of(const fake_steam_iface& obj, int slot) { return obj.vtbl[slot]; }

// A guest-ABI callback object: first qword is a vtable whose slot 0 is Run.
struct TestCb {
  void** vtbl;
  int hits;
  int last_id;
  unsigned char last[192];
};
static int g_expect_id = 0;
static int TRT_GUEST_ABI cb_run(void* self, void* param) {
  TestCb* c = (TestCb*)self;
  ++c->hits;
  c->last_id = g_expect_id;
  if (param) memcpy(c->last, param, sizeof(c->last));
  return 0;
}
static void* g_cb_vtbl[4] = {(void*)&cb_run, nullptr, nullptr, nullptr};
static void cb_init(TestCb* c) {
  memset(c, 0, sizeof(*c));
  c->vtbl = g_cb_vtbl;
}

int main() {
  setenv("TIRAMISU_STEAM_LANGUAGE", "english", 1);
  trt_bridge_register_steam();
  trt_bridge_register_nvapi();
  char tmpdir[] = "/tmp/tiramisu_w2sn_XXXXXX";
  if (mkdtemp(tmpdir)) trt_vfs_mount("c:", tmpdir);
  trt_SteamAPI_Init();

  // ---- UserStats version layouts ----
  void* s12 = trt_SteamInternal_CreateInterface("SteamUserStats012");
  void* s11 = trt_SteamInternal_CreateInterface("SteamUserStats011");
  void* s13 = trt_SteamInternal_CreateInterface("SteamUserStats013");
  CHECK(s12 == &g_steam_userstats012_obj && s11 == s12, "SteamUserStats011/012 use the legacy layout");
  CHECK(s13 == &g_steam_userstats_obj, "SteamUserStats013 uses the 013 layout");
  CHECK(trt_SteamInternal_CreateInterface("STEAMUSERSTATS_INTERFACE_VERSION012") == s12,
        "STEAMUSERSTATS_INTERFACE_VERSION012 uses the legacy layout");
  CHECK(slot_of(g_steam_userstats012_obj, 1) == slot_of(g_steam_userstats_obj, 0),
        "legacy slot 1 == 013 slot 0 (GetStat int32)");
  CHECK(slot_of(g_steam_userstats012_obj, 10) == slot_of(g_steam_userstats_obj, 9),
        "legacy StoreStats slot is shifted by one");
  {
    auto req = (ms_fn<int, void*>)slot_of(g_steam_userstats012_obj, 0);
    CHECK(req(s12) == 1, "legacy RequestCurrentStats loads local stats and returns true");
    int v = -1;
    auto get = (ms_fn<int, void*, const char*, int*>)slot_of(g_steam_userstats012_obj, 1);
    CHECK(get(s12, "w2_missing", &v) == 1 && v == 0, "legacy GetStat at slot 1 works");
  }

  // ---- stats persistence + callback delivery ----
  {
    void* st = s13;
    auto set_i = (ms_fn<int, void*, const char*, int>)slot_of(g_steam_userstats_obj, 2);
    auto get_i = (ms_fn<int, void*, const char*, int*>)slot_of(g_steam_userstats_obj, 0);
    auto store = (ms_fn<int, void*>)slot_of(g_steam_userstats_obj, 9);
    auto set_ach = (ms_fn<int, void*, const char*>)slot_of(g_steam_userstats_obj, 6);
    auto get_ach = (ms_fn<int, void*, const char*, unsigned char*>)slot_of(g_steam_userstats_obj, 5);
    CHECK(set_i(st, "w2_score", 42) == 1, "SetStat int32 succeeds");
    int v = 0;
    CHECK(get_i(st, "w2_score", &v) == 1 && v == 42, "GetStat int32 returns the stored value");

    TestCb stored, ach;
    cb_init(&stored);
    cb_init(&ach);
    trt_SteamAPI_RegisterCallback(&stored, 1102);
    trt_SteamAPI_RegisterCallback(&ach, 1103);
    trt_SteamAPI_RunCallbacks();  // drain anything earlier
    stored.hits = ach.hits = 0;

    CHECK(store(st) == 1, "StoreStats writes the local stats file");
    CHECK(stored.hits == 0, "UserStatsStored is not delivered before RunCallbacks");
    trt_SteamAPI_RunCallbacks();
    CHECK(stored.hits == 1, "UserStatsStored delivered once after StoreStats");
    int res = 0;
    memcpy(&res, stored.last + 8, 4);
    CHECK(res == 1, "UserStatsStored reports k_EResultOK");
    trt_SteamAPI_RunCallbacks();
    CHECK(stored.hits == 1, "UserStatsStored is not re-delivered on the next pump");

    CHECK(set_ach(st, "W2_ACH") == 1, "SetAchievement succeeds");
    unsigned char got = 0;
    CHECK(get_ach(st, "W2_ACH", &got) == 1 && got == 1, "GetAchievement sees the unlock");
    trt_SteamAPI_RunCallbacks();
    CHECK(ach.hits == 1, "UserAchievementStored delivered once after unlock");
    CHECK(strcmp((const char*)ach.last + 9, "W2_ACH") == 0, "UserAchievementStored carries the achievement name");
    set_ach(st, "W2_ACH");
    trt_SteamAPI_RunCallbacks();
    CHECK(ach.hits == 1, "setting an already-unlocked achievement does not re-notify");
    store(st);
    trt_SteamAPI_UnregisterCallback(&stored);
    trt_SteamAPI_UnregisterCallback(&ach);
  }

  // ---- RemoteStorage ----
  {
    void* rs = &g_steam_rs_obj;
    auto fw = (ms_fn<int, void*, const char*, const void*, int>)slot_of(g_steam_rs_obj, 0);
    auto fr = (ms_fn<int, void*, const char*, void*, int>)slot_of(g_steam_rs_obj, 1);
    auto fwa = (ms_fn<u64, void*, const char*, const void*, u32>)slot_of(g_steam_rs_obj, 2);
    auto fra = (ms_fn<u64, void*, const char*, u32, u32>)slot_of(g_steam_rs_obj, 3);
    auto frac = (ms_fn<int, void*, u64, void*, u32>)slot_of(g_steam_rs_obj, 4);
    auto fdel = (ms_fn<int, void*, const char*>)slot_of(g_steam_rs_obj, 6);
    auto fex = (ms_fn<int, void*, const char*>)slot_of(g_steam_rs_obj, 13);
    auto quota = (ms_fn<int, void*, u64*, u64*>)slot_of(g_steam_rs_obj, 20);
    auto sopen = (ms_fn<u64, void*, const char*>)slot_of(g_steam_rs_obj, 9);
    auto schunk = (ms_fn<int, void*, u64, const void*, int>)slot_of(g_steam_rs_obj, 10);
    auto sclose = (ms_fn<int, void*, u64>)slot_of(g_steam_rs_obj, 11);
    auto scancel = (ms_fn<int, void*, u64>)slot_of(g_steam_rs_obj, 12);

    const char payload[] = "W2CLOUDDATA";
    CHECK(fw(rs, "w2/a.sav", payload, 11) == 1, "FileWrite stores a cloud file");
    u64 total = 0, avail = 0;
    CHECK(quota(rs, &total, &avail) == 1 && total == 100ULL * 1024 * 1024 && avail == total - 11,
          "GetQuota subtracts the bytes actually stored");

    u64 h = fwa(rs, "w2/b.sav", payload, 11);
    CHECK(h != 0, "FileWriteAsync returns a valid call handle");
    int failed = 1;
    CHECK(trt_SteamAPI_IsAPICallCompleted(h, &failed) == 1 && failed == 0, "FileWriteAsync call is completed");
    int eres = 0;
    failed = 1;
    CHECK(trt_SteamAPI_GetAPICallResult(h, &eres, 4, 1331, &failed) == 1 && eres == 1 && failed == 0,
          "FileWriteAsync result is k_EResultOK");
    CHECK(fex(rs, "w2/b.sav") == 1, "FileWriteAsync wrote the file");

    u64 rh = fra(rs, "w2/b.sav", 2, 4);
    CHECK(rh != 0 && rh != h, "FileReadAsync returns its own call handle");
    unsigned char info[24] = {};
    CHECK(trt_SteamAPI_GetAPICallResult(rh, info, sizeof(info), 1332, &failed) == 1, "FileReadAsync result available");
    u64 named = 0;
    u32 cub = 0;
    memcpy(&named, info, 8);
    memcpy(&eres, info + 8, 4);
    memcpy(&cub, info + 16, 4);
    CHECK(named == rh && eres == 1 && cub == 4, "FileReadAsync completion names the call, OK, 4 bytes");
    char rb[8] = {};
    CHECK(frac(rs, rh, rb, 4) == 1 && memcmp(rb, payload + 2, 4) == 0, "FileReadAsyncComplete copies the requested range");
    u64 miss = fra(rs, "w2/missing.sav", 0, 4);
    trt_SteamAPI_GetAPICallResult(miss, info, sizeof(info), 1332, &failed);
    memcpy(&eres, info + 8, 4);
    CHECK(eres == 9, "FileReadAsync of a missing file reports k_EResultFileNotFound");

    u64 sh = sopen(rs, "w2/stream.sav");
    CHECK(sh != 0 && sh != ~0ULL, "FileWriteStreamOpen returns a stream handle");
    CHECK(schunk(rs, sh, "abc", 3) == 1 && schunk(rs, sh, "def", 3) == 1, "stream chunks accepted");
    CHECK(sclose(rs, sh) == 1, "FileWriteStreamClose commits the stream");
    char sb[8] = {};
    CHECK(fr(rs, "w2/stream.sav", sb, 8) == 6 && memcmp(sb, "abcdef", 6) == 0, "streamed file reads back");
    u64 sh2 = sopen(rs, "w2/cancel.sav");
    schunk(rs, sh2, "zz", 2);
    CHECK(scancel(rs, sh2) == 1 && fex(rs, "w2/cancel.sav") == 0, "FileWriteStreamCancel discards the stream");
    CHECK(schunk(rs, sh2, "q", 1) == 0, "writing to a closed stream fails");

    CHECK(fdel(rs, "w2/a.sav") == 1 && fdel(rs, "w2/b.sav") == 1 && fdel(rs, "w2/stream.sav") == 1,
          "cleanup cloud files");
  }

  // ---- Apps ----
  {
    const u32 owned[2] = {480, 481};
    trt_steam_set_owned_appids(owned, 2);
    auto dlc = (ms_fn<int, void*, u32>)slot_of(g_steam_apps_obj, 7);
    CHECK(dlc(&g_steam_apps_obj, 481) == 1, "BIsDlcInstalled -> 1 for a DLC in the imported library");
    CHECK(dlc(&g_steam_apps_obj, 482) == 0, "BIsDlcInstalled -> 0 for a DLC not in the library");
    trt_steam_set_owned_appids(nullptr, 0);
    CHECK(dlc(&g_steam_apps_obj, 481) == 0, "BIsDlcInstalled -> 0 once the library is cleared");
    auto lang = (ms_fn<const char*, void*>)slot_of(g_steam_apps_obj, 4);
    auto langs = (ms_fn<const char*, void*>)slot_of(g_steam_apps_obj, 5);
    CHECK(strcmp(lang(&g_steam_apps_obj), "english") == 0, "GetCurrentGameLanguage english for english override");
    setenv("TIRAMISU_STEAM_LANGUAGE", "de_DE.UTF-8", 1);
    CHECK(strcmp(lang(&g_steam_apps_obj), "german") == 0, "GetCurrentGameLanguage follows a German locale");
    CHECK(strcmp(langs(&g_steam_apps_obj), "english,german") == 0, "GetAvailableGameLanguages lists english plus the locale language");
    setenv("TIRAMISU_STEAM_LANGUAGE", "zh_TW", 1);
    CHECK(strcmp(lang(&g_steam_apps_obj), "tchinese") == 0, "zh_TW maps to tchinese");
    setenv("TIRAMISU_STEAM_LANGUAGE", "english", 1);
    char dir[64] = {};
    auto inst = (ms_fn<u32, void*, u32, char*, u32>)slot_of(g_steam_apps_obj, 18);
    u32 n = inst(&g_steam_apps_obj, 999999, dir, sizeof(dir));
    CHECK(n >= 3 && strncmp(dir, "Z:\\", 3) == 0, "GetAppInstallDir returns a Z: path");
    auto beta = (ms_fn<int, void*, char*, int>)slot_of(g_steam_apps_obj, 15);
    char bn[8] = {'x', 'x', 0};
    CHECK(beta(&g_steam_apps_obj, bn, sizeof(bn)) == 0 && bn[0] == 0, "GetCurrentBetaName -> false with empty name (default branch)");
  }

  // ---- Friends / overlay / utils ----
  {
    auto setname = (ms_fn<u64, void*, const char*>)slot_of(g_steam_friends017_obj, 1);
    auto persona = (ms_fn<const char*, void*>)slot_of(g_steam_friends_obj, 0);
    u64 call = setname(&g_steam_friends017_obj, "RenamedPlayer");
    CHECK(call != 0, "SetPersonaName returns a completed call handle");
    CHECK(strcmp(persona(&g_steam_friends_obj), "RenamedPlayer") == 0, "GetPersonaName reports the locally set persona");
    unsigned char resp[8] = {};
    int failed = 1;
    CHECK(trt_SteamAPI_GetAPICallResult(call, resp, sizeof(resp), 347, &failed) == 1 && resp[0] == 1,
          "SetPersonaName result reports success");
    CHECK(setname(&g_steam_friends017_obj, "") == 0, "SetPersonaName rejects an empty name");
    auto state = (ms_fn<int, void*>)slot_of(g_steam_friends_obj, 1);
    CHECK(state(&g_steam_friends_obj) == 0, "GetPersonaState -> offline signed out (local only)");

    TestCb ov;
    cb_init(&ov);
    trt_SteamAPI_RegisterCallback(&ov, 331);
    auto activate = (ms_fn<void, void*, const char*>)slot_of(g_steam_friends_obj, 27);
    activate(&g_steam_friends_obj, "friends");
    trt_SteamAPI_RunCallbacks();
    CHECK(ov.hits == 2 && ov.last[0] == 0, "overlay activation reports opened then closed");
    trt_SteamAPI_UnregisterCallback(&ov);

    TestCb gp;
    cb_init(&gp);
    trt_SteamAPI_RegisterCallback(&gp, 714);
    auto show = (ms_fn<int, void*, int, int, const char*, u32, const char*>)slot_of(g_steam_utils_obj, 20);
    CHECK(show(&g_steam_utils_obj, 0, 0, "name", 16, "") == 0, "ShowGamepadTextInput -> false (no Steam keyboard)");
    trt_SteamAPI_RunCallbacks();
    CHECK(gp.hits == 1 && gp.last[0] == 0, "gamepad text input reports dismissed, not submitted");
    trt_SteamAPI_UnregisterCallback(&gp);
    auto appid = (ms_fn<u32, void*>)slot_of(g_steam_utils_obj, 9);
    (void)appid;
    auto overlay = (ms_fn<int, void*>)slot_of(g_steam_utils_obj, 17);
    CHECK(overlay(&g_steam_utils_obj) == 0, "IsOverlayEnabled -> false (no Steam overlay)");

    // Manual dispatch sees queued events too.
    unsigned char drain[32] = {};
    while (trt_SteamAPI_ManualDispatch_GetNextCallback(1, drain)) trt_SteamAPI_ManualDispatch_FreeLastCallback(1);
    activate(&g_steam_friends_obj, "friends");
    unsigned char msg[32] = {};
    int seen = 0, last_active = -1;
    while (trt_SteamAPI_ManualDispatch_GetNextCallback(1, msg)) {
      int id = 0;
      memcpy(&id, msg + 4, 4);
      if (id == 331) {
        ++seen;
        unsigned char* p = *(unsigned char**)(msg + 8);
        last_active = p ? p[0] : -1;
      }
      trt_SteamAPI_ManualDispatch_FreeLastCallback(1);
      if (seen > 8) break;
    }
    CHECK(seen == 2 && last_active == 0, "manual dispatch delivers the overlay open/close events");
  }

  // ---- Steam Input layouts ----
  {
    void* i1 = trt_SteamInternal_CreateInterface("SteamInput001");
    void* i2 = trt_SteamInternal_CreateInterface("SteamInput002");
    void* i5 = trt_SteamInternal_CreateInterface("SteamInput005");
    void* i6 = trt_SteamInternal_CreateInterface("SteamInput006");
    CHECK(i1 == &g_steam_input_legacy_obj && i2 == i1, "SteamInput001/002 use the legacy layout");
    CHECK(i5 == &g_steam_input_obj && i6 == i5, "SteamInput005 shares the SteamInput006 layout");
    auto set_legacy = (ms_fn<u64, void*, const char*>)slot_of(g_steam_input_legacy_obj, 4);
    auto set_modern = (ms_fn<u64, void*, const char*>)slot_of(g_steam_input_obj, 9);
    CHECK(slot_of(g_steam_input_legacy_obj, 4) == slot_of(g_steam_input_obj, 9), "legacy slot 4 is GetActionSetHandle");
    u64 a = set_legacy(i1, "MenuControls");
    CHECK(a != 0 && a == set_modern(i6, "MenuControls"), "legacy GetActionSetHandle matches the modern handle");
    CHECK(slot_of(g_steam_input_legacy_obj, 2) == slot_of(g_steam_input_obj, 3), "legacy slot 2 is RunFrame");
    CHECK(slot_of(g_steam_input_legacy_obj, 21) == slot_of(g_steam_input_obj, 30), "legacy slot 21 is TriggerVibration");
    CHECK(slot_of(g_steam_input_legacy_obj, 26) == slot_of(g_steam_input_obj, 37), "legacy slot 26 is GetInputTypeForHandle");
    auto conn = (ms_fn<int, void*, u64*>)slot_of(g_steam_input_legacy_obj, 3);
    u64 handles[4] = {};
    int nc = conn(i1, handles);
    CHECK(nc >= 0 && nc <= 4, "legacy GetConnectedControllers returns a count in 0..4");
    float motion[10];
    memset(motion, 0, sizeof(motion));
    auto gm = (ms_fn<void, void*, void*, u64>)slot_of(g_steam_input_legacy_obj, 20);
    gm(i1, motion, 0);
    CHECK(motion[3] == 1.0f, "legacy GetMotionData resolves its sret and returns identity rotation");
  }

  // ---- NVAPI: honest no-NVIDIA answers stay stable ----
  {
    auto nv_init = (ms_fn<int>)trt_resolve_module(nullptr, "nvapi64.dll", "NvAPI_Initialize", 0);
    auto nv_qi = (void*(TRT_GUEST_ABI*)(u32))trt_resolve_module(nullptr, "nvapi64.dll", "NvAPI_QueryInterface", 0);
    auto nv_unload = (ms_fn<int>)trt_resolve_module(nullptr, "nvapi.dll", "NvAPI_Unload", 0);
    CHECK(nv_init && nv_init() == -160, "NvAPI_Initialize -> NVAPI_NVIDIA_NOT_FOUND (-160)");
    CHECK(nv_qi && nv_qi(0x0150e828u) == nullptr, "NvAPI_QueryInterface -> NULL (no NVIDIA driver surface)");
    CHECK(nv_unload && nv_unload() == -178, "NvAPI_Unload -> NVAPI_API_NOT_INITIALIZED (-178)");
  }

  printf("\nRESULT: %d checks, %d failure(s)\n", checks, failures);
  return failures == 0 ? 0 : 1;
}

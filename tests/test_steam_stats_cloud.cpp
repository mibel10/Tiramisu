// tiramisu/tests/test_steam_stats_cloud.cpp
// Steam guest stats/achievements/cloud local depth + identity honesty:
// - Signed out, GetSteamID is a clearly-local invalid-universe placeholder
//   (never an invented real account), BLoggedOn/persona-state/universe/
//   account-cloud answer signed-out truthfully; signed in via a proved
//   identity they answer for that account.
// - Stats/achievements persist in the VFS per-app file across a simulated
//   restart (app switch forces reload), float stats round-trip exactly,
//   unlock timestamps are real, invalid names are refused, ResetAllStats
//   keeps achievements when asked to, StoreStats/UserStatsStored and
//   RequestCurrentStats/UserStatsReceived carry real result codes.
// - RequestUserStats/GetUser* for another user fail honestly instead of
//   returning the local user's data.
// - RemoteStorage write/read/delete/size/timestamp/quota are real local
//   values, the reported quota is enforced, and files survive reload.
#include "../src/trt/bridge_steam.h"
#include "../src/trt/trt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <unistd.h>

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
int trt_bridge_register_steam(void);
void trt_steam_set_identity(const char* steamid64, const char* persona);
void trt_steam_clear_identity(void);
u64 trt_steam_current_id(void);
int trt_SteamAPI_IsAPICallCompleted(u64 h, int* failed);
int trt_SteamAPI_GetAPICallResult(u64 h, void* buf, int cub, int expected,
                                  int* failed);
extern struct fake_steam_iface g_steam_userstats012_obj;
}

template <typename R, typename... A>
using ms_fn = R(__attribute__((ms_abi)) *)(A...);
static const void* slot_of(const fake_steam_iface& obj, int slot) {
  return obj.vtbl[slot];
}

struct TestCb {
  void** vtbl;
  int hits;
  unsigned char last[192];
};
static int TRT_GUEST_ABI cb_run(void* self, void* param) {
  TestCb* c = (TestCb*)self;
  ++c->hits;
  if (param) memcpy(c->last, param, sizeof(c->last));
  return 0;
}
static void* g_cb_vtbl[4] = {(void*)&cb_run, nullptr, nullptr, nullptr};
static void cb_init(TestCb* c) {
  memset(c, 0, sizeof(*c));
  c->vtbl = g_cb_vtbl;
}

int main() {
  trt_bridge_register_steam();
  char tmpdir[] = "/tmp/tiramisu_steam2_XXXXXX";
  if (!mkdtemp(tmpdir)) {
    printf("FAIL mkdtemp\n");
    return 1;
  }
  trt_vfs_mount("c:", tmpdir);
  trt_steam_set_appid(424242);
  trt_SteamAPI_Init();

  void* user = &g_steam_user_obj;
  void* utils = &g_steam_utils_obj;
  void* friends = &g_steam_friends_obj;
  void* st = &g_steam_userstats_obj;
  void* rs = &g_steam_rs_obj;

  auto logged_on = (ms_fn<int, void*>)slot_of(g_steam_user_obj, 1);
  auto get_id = (ms_fn<u64, void*, u64*>)slot_of(g_steam_user_obj, 2);
  auto persona_state = (ms_fn<int, void*>)slot_of(g_steam_friends_obj, 1);
  auto persona_name =
      (ms_fn<const char*, void*>)slot_of(g_steam_friends_obj, 0);
  auto universe = (ms_fn<int, void*>)slot_of(g_steam_utils_obj, 2);
  auto server_time = (ms_fn<u32, void*>)slot_of(g_steam_utils_obj, 3);
  auto ip_country =
      (ms_fn<const char*, void*>)slot_of(g_steam_utils_obj, 4);
  auto app_id = (ms_fn<u32, void*>)slot_of(g_steam_utils_obj, 9);
  auto overlay = (ms_fn<int, void*>)slot_of(g_steam_utils_obj, 17);

  // ---- identity honesty, signed out ----
  trt_steam_clear_identity();
  u64 anon = get_id(user, nullptr);
  CHECK(anon == 0x0000000100000001ull,
        "signed-out GetSteamID is the local invalid-universe placeholder");
  CHECK((anon >> 56) == 0 && ((anon >> 52) & 0xF) == 0,
        "placeholder is not a valid Steam account id");
  CHECK(trt_steam_current_id() == 0, "host current_id is 0 signed out");
  CHECK(logged_on(user) == 0, "BLoggedOn false signed out");
  CHECK(persona_state(friends) == 0, "persona state Offline signed out");
  CHECK(strcmp(persona_name(friends), "TiramisuPlayer") == 0,
        "persona name is the local label signed out");
  CHECK(universe(utils) == 0, "connected universe invalid signed out");
  u32 now = (u32)time(nullptr);
  u32 stime = server_time(utils);
  CHECK(stime + 5 >= now && stime <= now + 5,
        "GetServerRealTime is the real local clock, not a fixed stamp");
  CHECK(ip_country(utils) && ip_country(utils)[0] == 0,
        "GetIPCountry unknown (empty) offline");
  CHECK(app_id(utils) == 424242, "GetAppID reports the declared app");
  CHECK(overlay(utils) == 0, "IsOverlayEnabled honestly false");

  // ---- identity, signed in with a proved account ----
  trt_steam_set_identity("76561197960287930", "Tester");
  CHECK(get_id(user, nullptr) == 76561197960287930ull,
        "signed-in GetSteamID is the proved account");
  CHECK(logged_on(user) == 1, "BLoggedOn true signed in");
  CHECK(persona_state(friends) == 1, "persona state Online signed in");
  CHECK(strcmp(persona_name(friends), "Tester") == 0,
        "persona name is the proved account's");
  CHECK(universe(utils) == 1, "connected universe public signed in");
  trt_steam_clear_identity();
  CHECK(get_id(user, nullptr) == anon, "clearing identity returns to local");

  // ---- stats + achievements persistence ----
  auto get_i = (ms_fn<int, void*, const char*, i32*>)slot_of(
      g_steam_userstats_obj, 0);
  auto get_f = (ms_fn<int, void*, const char*, float*>)slot_of(
      g_steam_userstats_obj, 1);
  auto set_i = (ms_fn<int, void*, const char*, i32>)slot_of(
      g_steam_userstats_obj, 2);
  auto set_f = (ms_fn<int, void*, const char*, float>)slot_of(
      g_steam_userstats_obj, 3);
  auto get_ach = (ms_fn<int, void*, const char*, u8*>)slot_of(
      g_steam_userstats_obj, 5);
  auto set_ach = (ms_fn<int, void*, const char*>)slot_of(
      g_steam_userstats_obj, 6);
  auto get_ach_time =
      (ms_fn<int, void*, const char*, u8*, u32*>)slot_of(
          g_steam_userstats_obj, 8);
  auto store = (ms_fn<int, void*>)slot_of(g_steam_userstats_obj, 9);
  auto reset = (ms_fn<int, void*, int>)slot_of(g_steam_userstats_obj, 20);

  TestCb stored_cb, received_cb;
  cb_init(&stored_cb);
  cb_init(&received_cb);
  trt_SteamAPI_RegisterCallback(&stored_cb, 1102);
  trt_SteamAPI_RegisterCallback(&received_cb, 1101);
  trt_SteamAPI_RunCallbacks();
  stored_cb.hits = received_cb.hits = 0;

  const float precise = 0.123456789f;
  CHECK(set_i(st, "kills", 1234) == 1, "SetStat int");
  CHECK(set_f(st, "accuracy", precise) == 1, "SetStat float");
  CHECK(set_ach(st, "ACH_FIRST") == 1, "SetAchievement");
  CHECK(set_i(st, "bad=name", 1) == 0, "stat name with '=' refused");
  char long_name[200];
  memset(long_name, 'x', sizeof(long_name) - 1);
  long_name[sizeof(long_name) - 1] = 0;
  CHECK(set_i(st, long_name, 1) == 0, "over-long stat name refused");
  CHECK(set_ach(st, "bad\nname") == 0, "achievement name with newline refused");
  CHECK(store(st) == 1, "StoreStats stores locally");
  trt_SteamAPI_RunCallbacks();
  CHECK(stored_cb.hits == 1, "UserStatsStored delivered once");
  i32 sres = 0;
  memcpy(&sres, stored_cb.last + 8, 4);
  CHECK(sres == 1, "UserStatsStored result k_EResultOK");

  // Simulated restart: switching app forces a reload from the VFS file.
  trt_steam_set_appid(999999);
  i32 v = -1;
  CHECK(get_i(st, "kills", &v) == 1 && v == 0,
        "other app has its own (empty) stats");
  trt_steam_set_appid(424242);
  v = -1;
  CHECK(get_i(st, "kills", &v) == 1 && v == 1234,
        "int stat survives simulated restart");
  float fv = 0;
  CHECK(get_f(st, "accuracy", &fv) == 1 && fv == precise,
        "float stat round-trips exactly across restart");
  u8 ach = 0;
  u32 unlock = 0;
  CHECK(get_ach_time(st, "ACH_FIRST", &ach, &unlock) == 1 && ach == 1,
        "achievement survives simulated restart");
  CHECK(unlock != 0 && unlock <= (u32)time(nullptr) && unlock + 60 >= now,
        "unlock timestamp is the real unlock time");

  // RequestCurrentStats (legacy layout slot 0) + UserStatsReceived.
  void* st12 = &g_steam_userstats012_obj;
  auto req_current = (ms_fn<int, void*>)slot_of(g_steam_userstats012_obj, 0);
  received_cb.hits = 0;
  CHECK(req_current(st12) == 1, "RequestCurrentStats succeeds locally");
  trt_SteamAPI_RunCallbacks();
  CHECK(received_cb.hits >= 1, "UserStatsReceived delivered");
  i32 rres = 0;
  u64 rsid = 0;
  memcpy(&rres, received_cb.last + 8, 4);
  memcpy(&rsid, received_cb.last + 16, 8);
  CHECK(rres == 1, "UserStatsReceived result k_EResultOK");
  CHECK(rsid == anon, "UserStatsReceived carries the local identity");

  // ---- another user's stats: honest failure ----
  auto req_user = (ms_fn<u64, void*, u64>)slot_of(g_steam_userstats_obj, 15);
  auto get_user_i =
      (ms_fn<int, void*, u64, const char*, i32*>)slot_of(
          g_steam_userstats_obj, 16);
  const u64 other = 76561197960287930ull;
  u64 call = req_user(st, other);
  CHECK(call != 0, "RequestUserStats(other) returns a call handle");
  int failed = 1;
  CHECK(trt_SteamAPI_IsAPICallCompleted(call, &failed) == 1,
        "RequestUserStats(other) call completes");
  unsigned char ev[24] = {};
  failed = 1;
  CHECK(trt_SteamAPI_GetAPICallResult(call, ev, sizeof(ev), 1101, &failed) ==
            1,
        "RequestUserStats(other) result retrievable");
  i32 ores = 0;
  memcpy(&ores, ev + 8, 4);
  CHECK(ores == 2, "RequestUserStats(other) result k_EResultFail");
  v = -1;
  CHECK(get_user_i(st, other, "kills", &v) == 0,
        "GetUserStat(other) refuses instead of leaking local stats");
  v = -1;
  CHECK(get_user_i(st, anon, "kills", &v) == 1 && v == 1234,
        "GetUserStat(self) returns local stats");

  // ---- ResetAllStats keeps achievements unless told otherwise ----
  // Switch away and back so stats are NOT loaded when reset runs: the
  // old code wiped stored achievements in exactly this state.
  trt_steam_set_appid(999999);
  trt_steam_set_appid(424242);
  // Force unload by visiting another app, then reset without a prior get:
  trt_steam_set_appid(888888);
  trt_steam_set_appid(424242);
  CHECK(reset(st, 0) == 1, "ResetAllStats(keep achievements) succeeds");
  v = -1;
  CHECK(get_i(st, "kills", &v) == 1 && v == 0, "stats reset to default");
  ach = 0;
  CHECK(get_ach(st, "ACH_FIRST", &ach) == 1 && ach == 1,
        "achievement kept by ResetAllStats(false)");
  CHECK(reset(st, 1) == 1, "ResetAllStats(with achievements) succeeds");
  ach = 1;
  CHECK(get_ach(st, "ACH_FIRST", &ach) == 1 && ach == 0,
        "achievement cleared by ResetAllStats(true)");

  trt_SteamAPI_UnregisterCallback(&stored_cb);
  trt_SteamAPI_UnregisterCallback(&received_cb);

  // ---- RemoteStorage local depth ----
  auto fw = (ms_fn<int, void*, const char*, const void*, i32>)slot_of(
      g_steam_rs_obj, 0);
  auto fr = (ms_fn<i32, void*, const char*, void*, i32>)slot_of(
      g_steam_rs_obj, 1);
  auto fdel = (ms_fn<int, void*, const char*>)slot_of(g_steam_rs_obj, 6);
  auto fex = (ms_fn<int, void*, const char*>)slot_of(g_steam_rs_obj, 13);
  auto fsize = (ms_fn<i32, void*, const char*>)slot_of(g_steam_rs_obj, 15);
  auto ftime = (ms_fn<i64, void*, const char*>)slot_of(g_steam_rs_obj, 16);
  auto fcount = (ms_fn<i32, void*>)slot_of(g_steam_rs_obj, 18);
  auto quota = (ms_fn<int, void*, u64*, u64*>)slot_of(g_steam_rs_obj, 20);
  auto cloud_acct = (ms_fn<int, void*>)slot_of(g_steam_rs_obj, 21);
  auto cloud_app = (ms_fn<int, void*>)slot_of(g_steam_rs_obj, 22);

  CHECK(cloud_acct(rs) == 0, "IsCloudEnabledForAccount honestly false");
  CHECK(cloud_app(rs) == 1, "local cloud-save storage enabled for app");

  const char payload[] = "LOCAL-SAVE-DATA";
  const i32 plen = (i32)strlen(payload);
  CHECK(fw(rs, "slot1.sav", payload, plen) == 1, "FileWrite local save");
  CHECK(fex(rs, "slot1.sav") == 1, "FileExists after write");
  CHECK(fsize(rs, "slot1.sav") == plen, "GetFileSize real size");
  i64 ts = ftime(rs, "slot1.sav");
  CHECK(ts != 0 && ts <= (i64)time(nullptr) && ts + 60 >= (i64)now,
        "GetFileTimestamp is the real mtime");
  CHECK(ftime(rs, "missing.sav") == 0, "GetFileTimestamp missing is 0");
  char buf[64] = {};
  CHECK(fr(rs, "slot1.sav", buf, sizeof(buf)) == plen &&
            memcmp(buf, payload, plen) == 0,
        "FileRead round-trip");
  u64 total = 0, avail = 0;
  CHECK(quota(rs, &total, &avail) == 1 &&
            total == 100ULL * 1024 * 1024 && avail == total - (u64)plen,
        "GetQuota reflects real local usage");

  // Quota enforcement: a write that would exceed the reported quota is
  // refused and the existing save is left intact. (Per-file cap is
  // 64MB, so fill with two files, then try to grow past 100MB total.)
  static char big[40 * 1024 * 1024];
  memset(big, 'A', sizeof(big));
  CHECK(fw(rs, "big1.bin", big, (i32)sizeof(big)) == 1, "FileWrite 40MB");
  CHECK(fw(rs, "big2.bin", big, (i32)sizeof(big)) == 1, "FileWrite 40MB #2");
  CHECK(fw(rs, "big3.bin", big, (i32)sizeof(big)) == 0,
        "write past reported quota refused");
  CHECK(fex(rs, "big3.bin") == 0, "refused write created no file");
  CHECK(fw(rs, "big1.bin", big, (i32)sizeof(big)) == 1,
        "rewriting an existing file within quota still works");
  CHECK(fdel(rs, "big1.bin") == 1 && fdel(rs, "big2.bin") == 1,
        "FileDelete big files");
  CHECK(fdel(rs, "big1.bin") == 0, "FileDelete missing reports failure");

  // Persistence across simulated restart (index reload).
  trt_steam_set_appid(999999);
  CHECK(fcount(rs) == 0, "other app cloud dir is empty");
  trt_steam_set_appid(424242);
  CHECK(fex(rs, "slot1.sav") == 1, "cloud file survives simulated restart");
  CHECK(fcount(rs) >= 1, "file count survives simulated restart");
  memset(buf, 0, sizeof(buf));
  CHECK(fr(rs, "slot1.sav", buf, sizeof(buf)) == plen &&
            memcmp(buf, payload, plen) == 0,
        "cloud contents survive simulated restart");
  CHECK(fdel(rs, "slot1.sav") == 1, "FileDelete local save");
  CHECK(fex(rs, "slot1.sav") == 0, "deleted file no longer exists");

  trt_SteamAPI_Shutdown();
  printf("%s: %d checks, %d failures\n", failures ? "FAIL" : "PASS", checks,
         failures);
  return failures ? 1 : 0;
}

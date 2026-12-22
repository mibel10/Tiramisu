// tiramisu/tests/test_launch_verdict.cpp
// Offline checks for the pre-launch badge: every blocker flag must have plain
// words a player can read, the first blocker must be the one the badge shows,
// and the stored verdict in <game_dir>/.tiramisu/profile.json must be read back
// exactly as launch wrote it (including the "never checked" null case).
#include "../src/host/launch_failure.h"
#include "../src/host/launch_verdict.h"
#include "../src/trt/bridge_directplay.h"
#include "../src/trt/engine_synthesizer.h"
#include "../src/trt/trt.h"

extern "C" int __attribute__((ms_abi))
trt_dplay_DirectPlayCreate(void* guid, void** out, void* outer);

#include <cstdio>
#include <cstdlib>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstring>
#include <vector>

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

static bool contains(const std::string& hay, const char* needle) {
  return hay.find(needle) != std::string::npos;
}

// Minimal but structurally real PE64 whose import directory names the given
// modules, so the scan is exercised on an actual import table.
static void make_pe_with_imports(const std::string& path,
                                 const std::vector<std::string>& modules,
                                 const char* section_name = ".idata") {
  std::vector<unsigned char> buf(0x600, 0);
  buf[0] = 'M';
  buf[1] = 'Z';
  const uint32_t e_lfanew = 0x80;
  memcpy(&buf[0x3C], &e_lfanew, 4);
  buf[e_lfanew] = 'P';
  buf[e_lfanew + 1] = 'E';
  const uint16_t machine = 0x8664;  // x64
  const uint16_t nsec = 1;
  const uint16_t opt_size = 240;
  memcpy(&buf[e_lfanew + 4], &machine, 2);
  memcpy(&buf[e_lfanew + 6], &nsec, 2);
  memcpy(&buf[e_lfanew + 20], &opt_size, 2);
  const size_t opt = e_lfanew + 24;
  const uint16_t magic = 0x20b;  // PE32+
  memcpy(&buf[opt], &magic, 2);
  const size_t dirs = opt + 112;
  const uint32_t dir_count = 16;
  memcpy(&buf[dirs - 4], &dir_count, 4);
  const uint32_t imp_rva = 0x1000, imp_size = 3 * 20;
  memcpy(&buf[dirs + 8], &imp_rva, 4);
  memcpy(&buf[dirs + 12], &imp_size, 4);
  const size_t sec = opt + opt_size;
  memcpy(&buf[sec], section_name,
         strlen(section_name) < 8 ? strlen(section_name) : 8);
  const uint32_t vsize = 0x200, va = 0x1000, raw_size = 0x200, raw_ptr = 0x400;
  memcpy(&buf[sec + 8], &vsize, 4);
  memcpy(&buf[sec + 12], &va, 4);
  memcpy(&buf[sec + 16], &raw_size, 4);
  memcpy(&buf[sec + 20], &raw_ptr, 4);
  const uint32_t name_rva = 0x1050;
  for (size_t i = 0; i < modules.size() && i < 8; ++i) {
    const size_t d = 0x400 + i * 20;
    const uint32_t n = name_rva + static_cast<uint32_t>(i * 16);
    memcpy(&buf[d + 12], &n, 4);
    const size_t noff = 0x400 + (n - va);
    if (noff + modules[i].size() + 1 < buf.size())
      memcpy(&buf[noff], modules[i].c_str(), modules[i].size());
  }
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return;
  fwrite(buf.data(), 1, buf.size(), f);
  fclose(f);
}

// Write a profile.json beside a temp game dir. Returns the dir.
static std::string game_dir_with_profile(const char* body) {
  char root[] = "/tmp/tslv_test_XXXXXX";
  if (!mkdtemp(root)) return std::string();
  const std::string dir = root;
  mkdir((dir + "/.tiramisu").c_str(), 0755);
  const std::string path = dir + "/.tiramisu/profile.json";
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return std::string();
  fputs(body, f);
  fclose(f);
  return dir;
}

int main() {
  using longan::launch_verdict;
  using longan::launch_verdict_state;

  // --- plain words, one line per flag -------------------------------------
  struct flag_words {
    unsigned flag;
    const char* needle;
  } k_expected[] = {
      {TRT_PRE_NOT_A_PE, "Windows"},
      {TRT_PRE_PAYLOAD_MISSING, "game files"},
      {TRT_PRE_MANAGED_HOST, ".NET"},
      {TRT_PRE_NO_GFX_DEVICE, "graphics"},
      {TRT_PRE_GFX_NOT_EXECUTED, "can't draw yet"},
      {TRT_PRE_NO_COMPOSITOR, "screen"},
      {TRT_PRE_ANTI_CHEAT, "anti-cheat"},
      {TRT_PRE_STUB_MODULES, "stubbed"},
      {TRT_PRE_UNMET_NEEDS, "file that isn't here"},
      {TRT_PRE_COPY_PROTECTION, "copy protection"},
      {TRT_PRE_DIRECTPLAY, "DirectPlay"},
  };
  for (const auto& e : k_expected) {
    const char* words = longan::launch_verdict_flag_words(e.flag);
    char label[96];
    snprintf(label, sizeof(label), "flag 0x%x has plain words", e.flag);
    CHECK(words != nullptr && contains(words, e.needle), label);
  }
  CHECK(longan::launch_verdict_flag_words(1u << 20) == nullptr,
        "a flag this build does not know has no words");

  // --- the first blocker in bit order is the one shown ---------------------
  CHECK(longan::launch_verdict_reason(TRT_PRE_ANTI_CHEAT) ==
            longan::launch_verdict_flag_words(TRT_PRE_ANTI_CHEAT),
        "a single blocker is its own reason");
  CHECK(longan::launch_verdict_reason(TRT_PRE_ANTI_CHEAT | TRT_PRE_STUB_MODULES) ==
            longan::launch_verdict_flag_words(TRT_PRE_ANTI_CHEAT),
        "the lowest blocker bit wins when several are set");
  CHECK(longan::launch_verdict_reason(TRT_PRE_STUB_MODULES | TRT_PRE_UNMET_NEEDS) ==
            longan::launch_verdict_flag_words(TRT_PRE_STUB_MODULES),
        "bit order, not listing order, decides the reason");
  CHECK(longan::launch_verdict_reason(0).empty(), "no blockers means no reason");
  CHECK(!longan::launch_verdict_reason(1u << 20).empty(),
        "an unknown blocker still says something");

  // --- badge wording: SUPPORTED / PROBABLY SUPPORTED / NOT SUPPORTED -----
  using longan::launch_verdict_label;
  launch_verdict boot;
  boot.state = launch_verdict_state::should_boot;
  CHECK(contains(longan::launch_verdict_line(boot), "PROBABLY SUPPORTED"),
        "no known blocker and no clean run is only PROBABLY SUPPORTED");
  CHECK(!contains(longan::launch_verdict_line(boot), "SUPPORTED \xE2\x80\x94 booted"),
        "a scan alone never claims SUPPORTED boot proof");
  CHECK(contains(longan::launch_verdict_line(boot, true),
                 "SUPPORTED \xE2\x80\x94 booted clean here before"),
        "a clean run here is SUPPORTED");

  launch_verdict never;
  CHECK(longan::launch_verdict_line(never) == "Not checked yet",
        "no stored verdict says Not checked yet, never a guessed label");

  launch_verdict blocked;
  blocked.state = launch_verdict_state::may_not_boot;
  blocked.blockers = TRT_PRE_ANTI_CHEAT;
  blocked.reason = longan::launch_verdict_flag_words(TRT_PRE_ANTI_CHEAT);
  CHECK(longan::launch_verdict_line(blocked) ==
            "NOT SUPPORTED \xE2\x80\x94 uses anti-cheat the console can't run",
        "blocked says NOT SUPPORTED and the reason");
  CHECK(contains(longan::launch_verdict_line(blocked, true), "SUPPORTED"),
        "a clean run outranks a stale blocker");

  // --- the mapping itself, every state x clean-run combination ------------
  CHECK(longan::launch_verdict_label_of(launch_verdict_state::should_boot,
                                        false) ==
            launch_verdict_label::probably_supported,
        "should_boot without proof maps to PROBABLY SUPPORTED");
  CHECK(longan::launch_verdict_label_of(launch_verdict_state::should_boot,
                                        true) ==
            launch_verdict_label::supported,
        "should_boot with a clean run maps to SUPPORTED");
  CHECK(longan::launch_verdict_label_of(launch_verdict_state::may_not_boot,
                                        false) ==
            launch_verdict_label::not_supported,
        "may_not_boot maps to NOT SUPPORTED");
  CHECK(longan::launch_verdict_label_of(launch_verdict_state::may_not_boot,
                                        true) ==
            launch_verdict_label::supported,
        "may_not_boot with a clean run maps to SUPPORTED");
  CHECK(longan::launch_verdict_label_of(launch_verdict_state::unknown,
                                        false) ==
            launch_verdict_label::unknown,
        "unknown stays unknown, not dressed up as a guess");
  CHECK(std::string(longan::launch_verdict_label_name(
            launch_verdict_label::probably_supported)) == "probably_supported",
        "label machine name for the dashboard JSON");

  // --- the stored record --------------------------------------------------
  launch_verdict v;
  CHECK(!longan::launch_verdict_read("", &v),
        "no game directory means no verdict");
  CHECK(v.state == launch_verdict_state::unknown,
        "a missing record leaves the badge unknown");

  char empty_root[] = "/tmp/tslv_empty_XXXXXX";
  CHECK(mkdtemp(empty_root) != nullptr, "temp game dir created");
  CHECK(!longan::launch_verdict_read(empty_root, &v) &&
            v.state == launch_verdict_state::unknown,
        "a game with no profile.json is unknown");
  CHECK(!longan::launch_verdict_read("/nonexistent/tiramisu-game", &v),
        "an unreadable profile is unknown");

  const std::string unchecked = game_dir_with_profile(
      "{\n  \"game\": \"Celeste\",\n  \"preflight\": null\n}\n");
  CHECK(!unchecked.empty() && !longan::launch_verdict_read(unchecked, &v) &&
            v.state == launch_verdict_state::unknown,
        "\"preflight\": null is unknown, not should boot");

  const std::string no_member = game_dir_with_profile(
      "{\n  \"game\": \"Celeste\"\n}\n");
  CHECK(!no_member.empty() && !longan::launch_verdict_read(no_member, &v),
        "a profile without a preflight member is unknown");

  // The shape write_profile_json produces for a launchable title.
  const std::string runnable = game_dir_with_profile(
      "{\n  \"game\": \"Celeste\",\n"
      "  \"preflight\": {\n"
      "    \"runnable\": true,\n"
      "    \"blockers\": 0,\n"
      "    \"codes\": [],\n"
      "    \"lines\": [],\n"
      "    \"notes\": [\"no audio endpoint: the title runs silent (not fatal)\"]\n"
      "  }\n}\n");
  CHECK(!runnable.empty() && longan::launch_verdict_read(runnable, &v) &&
            v.state == launch_verdict_state::should_boot && v.blockers == 0,
        "runnable true reads as should boot");
  CHECK(v.reason.empty(), "should boot carries no reason");

  const unsigned two = TRT_PRE_ANTI_CHEAT | TRT_PRE_UNMET_NEEDS;
  const std::string blocked_body =
      "{\n  \"game\": \"Sekiro\",\n"
      "  \"synthesized_modules\": [\"binkw64.dll\"],\n"
      "  \"preflight\": {\n"
      "    \"runnable\": false,\n"
      "    \"blockers\": " + std::to_string(two) + ",\n"
      "    \"codes\": [\"anti_cheat\", \"unmet_needs\"],\n"
      "    \"lines\": [\"anti_cheat: anti-cheat imported (easyanticheat.dll): a note with a } brace\",\n"
      "               \"unmet_needs: game-needs database: no provider candidates\"],\n"
      "    \"notes\": []\n"
      "  }\n}\n";
  const std::string blocked_dir = game_dir_with_profile(blocked_body.c_str());
  CHECK(!blocked_dir.empty() && longan::launch_verdict_read(blocked_dir, &v),
        "a stored blocker verdict reads back");
  CHECK(v.state == launch_verdict_state::may_not_boot,
        "blockers read as may not boot");
  CHECK(v.blockers == two, "the blockers bitmask survives the round trip");
  CHECK(v.reason == longan::launch_verdict_flag_words(TRT_PRE_ANTI_CHEAT),
        "the badge shows the first blocker's plain words");
  CHECK(contains(longan::launch_verdict_line(v), "anti-cheat"),
        "the badge line names the reason");
  CHECK(!contains(longan::launch_verdict_line(v), "{"),
        "no raw JSON leaks into the badge line");

  // A blocker bit from a newer build: the badge still says something.
  const std::string future_body =
      "{\n  \"preflight\": {\n"
      "    \"runnable\": false,\n"
      "    \"blockers\": " + std::to_string(1u << 20) + ",\n"
      "    \"codes\": [],\n"
      "    \"lines\": [],\n"
      "    \"notes\": []\n"
      "  }\n}\n";
  const std::string future_dir = game_dir_with_profile(future_body.c_str());
  CHECK(!future_dir.empty() && longan::launch_verdict_read(future_dir, &v) &&
            v.state == launch_verdict_state::may_not_boot && !v.reason.empty(),
        "an unknown blocker bit still reads as may not boot with words");

  // Verdict with no numeric blockers: the codes array names the reason.
  const std::string codes_body =
      "{\n  \"preflight\": {\n"
      "    \"runnable\": false,\n"
      "    \"blockers\": 0,\n"
      "    \"codes\": [\"gfx_not_executed\"],\n"
      "    \"lines\": [],\n"
      "    \"notes\": []\n"
      "  }\n}\n";
  const std::string codes_dir = game_dir_with_profile(codes_body.c_str());
  CHECK(!codes_dir.empty() && longan::launch_verdict_read(codes_dir, &v) &&
            v.state == launch_verdict_state::may_not_boot &&
            contains(v.reason, "can't draw yet"),
        "codes name the reason when the bitmask is empty");

  // A verdict with neither member is not a verdict.
  const std::string hollow = game_dir_with_profile(
      "{\n  \"preflight\": {\n    \"notes\": []\n  }\n}\n");
  CHECK(!hollow.empty() && !longan::launch_verdict_read(hollow, &v) &&
            v.state == launch_verdict_state::unknown,
        "an empty preflight object is unknown");

  // --- the reason: named preflight line, crash history, honest generic ---
  using longan::launch_verdict_history;
  const std::string named_body =
      "{\n  \"preflight\": {\n"
      "    \"runnable\": false,\n"
      "    \"blockers\": " + std::to_string(TRT_PRE_UNMET_NEEDS) + ",\n"
      "    \"codes\": [\"unmet_needs\"],\n"
      "    \"lines\": [\"unmet_needs: game-needs database: no provider candidates for required runtimes (d3dx9_41.dll)\"],\n"
      "    \"notes\": []\n"
      "  }\n}\n";
  const std::string named_dir = game_dir_with_profile(named_body.c_str());
  launch_verdict named;
  CHECK(!named_dir.empty() && longan::launch_verdict_read(named_dir, &named) &&
            named.state == launch_verdict_state::may_not_boot,
        "named-blocker profile reads as may not boot");
  CHECK(contains(named.detail, "d3dx9_41.dll"),
        "the detail names the missing import");
  CHECK(contains(longan::launch_verdict_why(named, launch_verdict_history()),
                 "d3dx9_41.dll"),
        "reason names the missing import from the preflight line");

  // Preflight with a blocker but no lines array: the honest generic line,
  // never a fake specific reason.
  const std::string noline_body =
      "{\n  \"preflight\": {\n"
      "    \"runnable\": false,\n"
      "    \"blockers\": " + std::to_string(TRT_PRE_STUB_MODULES) + ",\n"
      "    \"codes\": [\"stub_modules\"],\n"
      "    \"lines\": [],\n"
      "    \"notes\": []\n"
      "  }\n}\n";
  const std::string noline_dir = game_dir_with_profile(noline_body.c_str());
  launch_verdict noline;
  CHECK(!noline_dir.empty() && longan::launch_verdict_read(noline_dir, &noline) &&
            noline.state == launch_verdict_state::may_not_boot,
        "no-lines profile reads as may not boot");
  CHECK(noline.detail.empty(), "no lines means no named detail");
  CHECK(contains(longan::launch_verdict_why(noline, launch_verdict_history()),
                 "no specific reason recorded yet"),
        "no named blocker gives the honest generic line, never a fake reason");

  // Crash history fills the gap when the preflight names nothing.
  launch_verdict_history crashed;
  crashed.same_game_failed = true;
  crashed.last_code = 127;
  CHECK(contains(longan::launch_verdict_why(noline, crashed),
                 "Crashed on launch the last time here"),
        "crash history is the reason when the preflight names nothing");
  CHECK(contains(longan::launch_verdict_why(noline, crashed), "127"),
        "crash history names the exit code");

  // Every verdict carries a plain-words reason, including unknown.
  launch_verdict unk;
  CHECK(!longan::launch_verdict_read(empty_root, &unk) &&
            unk.state == launch_verdict_state::unknown,
        "no profile is unknown (reason setup)");
  CHECK(contains(longan::launch_verdict_why(unk, launch_verdict_history()),
                 "Not checked yet"),
        "unknown verdict still explains itself in plain words");
  CHECK(contains(longan::launch_verdict_why(boot, launch_verdict_history()),
                 "no known blocker"),
        "probably supported explains the scan found no known blocker");
  CHECK(contains(longan::launch_verdict_why(boot, launch_verdict_history()),
                 "first launch is the proof"),
        "probably supported admits it is not boot proof");
  {
    launch_verdict_history clean;
    clean.ran_clean_before = true;
    CHECK(contains(longan::launch_verdict_why(blocked, clean),
                   "Booted clean on this console before"),
          "supported reason names the clean run");
  }

  // --- the support status: pure decision, tested directly ------------------
  using longan::launch_support_evidence;
  using longan::launch_support_status;
  {
    launch_support_evidence ev;
    ev.preflight = launch_verdict_state::may_not_boot;
    ev.same_fault_before = true;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::not_supported,
          "may_not_boot + same fault before is NOT SUPPORTED");
    CHECK(contains(longan::launch_support_line(
                       longan::launch_support_decide(ev), ev),
                   "Not supported"),
          "not-supported line says Not supported");
  }
  {
    launch_support_evidence ev;
    ev.ran_clean_before = true;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::supported,
          "prior clean run + one-off fault is SUPPORTED");
    CHECK(contains(longan::launch_support_line(
                       longan::launch_support_decide(ev), ev),
                   "booted clean before"),
          "supported line names the clean run");
  }
  {
    launch_support_evidence ev;
    ev.preflight = launch_verdict_state::should_boot;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::supported,
          "should_boot + one-off fault is SUPPORTED");
  }
  {
    launch_support_evidence ev;
    ev.missing_import = true;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::not_supported,
          "never clean + missing-import fault is NOT SUPPORTED");
  }
  {
    launch_support_evidence ev;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::probably_supported,
          "no evidence is PROBABLY SUPPORTED");
    CHECK(contains(longan::launch_support_line(
                       longan::launch_support_decide(ev), ev),
                   "no history yet"),
          "no-evidence line says no history yet");
  }
  {
    // A clean run outranks a stale may_not_boot preflight: the game can boot.
    launch_support_evidence ev;
    ev.preflight = launch_verdict_state::may_not_boot;
    ev.same_fault_before = true;
    ev.ran_clean_before = true;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::supported,
          "clean run outranks a stale may_not_boot preflight");
  }
  {
    // Probably supported when there is a fault but no known blocker.
    launch_support_evidence ev;
    ev.preflight = launch_verdict_state::may_not_boot;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::probably_supported,
          "may_not_boot alone (new fault, no match) is PROBABLY SUPPORTED");
  }

  // --- the support status survives a round trip through the record --------
  {
    const std::string dir = game_dir_with_profile("{\n}\n");
    CHECK(!dir.empty(), "temp dir for failure record");
    longan::launch_failure f;
    f.game = "Celeste";
    f.detail = "guest ExitProcess(127)";
    f.code = 127;
    f.support = launch_support_status::not_supported;
    f.support_why = "Not supported — a file it needs isn't here.";
    CHECK(longan::launch_failure_store(dir, longan::launch_failure_state::failed, f),
          "failure record with support status stores");
    longan::launch_failure_state st = longan::launch_failure_state::none;
    longan::launch_failure back;
    CHECK(longan::launch_failure_load(dir, &st, &back) &&
              st == longan::launch_failure_state::failed &&
              back.support == launch_support_status::not_supported &&
              back.support_why == f.support_why && back.code == 127,
          "support status and reason survive the on-disk record");
  }

  // --- a clean record is a prior clean run for that game only ------------
  {
    char root[] = "/tmp/tslv_clean_XXXXXX";
    CHECK(mkdtemp(root) != nullptr, "temp LocalState for clean evidence");
    const std::string local_state = root;
    longan::launch_failure clean;
    clean.game = "Cuphead";
    CHECK(longan::launch_record_return(local_state, clean.game, 1) &&
          longan::launch_has_clean_record(local_state, "cuphead"),
          "a return after a present stores clean evidence, compared without case");
    CHECK(longan::launch_has_clean_record(local_state, "Cuphead"),
          "a clean Cuphead record counts as a prior clean run for Cuphead");
    CHECK(!longan::launch_has_clean_record(local_state, "Celeste"),
          "a clean Cuphead record does NOT count for Celeste");
    longan::launch_failure failed;
    failed.game = "Cuphead";
    failed.code = 127;
    CHECK(longan::launch_failure_store(local_state,
                                       longan::launch_failure_state::failed, failed),
          "store a failed Cuphead record");
    CHECK(!longan::launch_has_clean_record(local_state, "Cuphead"),
          "a failed Cuphead record does NOT count as clean");
    longan::launch_failure running;
    running.game = "Cuphead";
    CHECK(longan::launch_failure_store(local_state,
                                       longan::launch_failure_state::clean, clean) &&
              longan::launch_failure_store(local_state,
                                           longan::launch_failure_state::running,
                                           running) &&
              !longan::launch_has_clean_record(local_state, "Cuphead"),
          "the next launch (running) supersedes the clean record");
    longan::launch_failure neutral;
    longan::launch_failure_state state = longan::launch_failure_state::running;
    CHECK(longan::launch_record_return(local_state, running.game, 0) &&
          !longan::launch_failure_load(local_state, &state, &neutral) &&
          state == longan::launch_failure_state::none &&
          !longan::launch_has_clean_record(local_state, running.game),
          "return with no frames clears running without manufacturing clean evidence");
  }

  // --- pre-first-launch scan: a real verdict before Play is pressed -------
  {
    // A scan before the host can judge must not stamp NOT SUPPORTED.
    trt_host_caps no_host{};
    CHECK(!longan::launch_verdict_scan_caps_ready(no_host),
          "caps without a device/compositor cannot judge a title");
    trt_host_caps full{};
    full.d3d11_device = 1;
    full.d3d12_device = 1;
    full.mono_host = 1;
    full.compositor = 1;
    full.audio_device = 1;
    CHECK(longan::launch_verdict_scan_caps_ready(full),
          "full caps can judge a title");

    char scan_root[] = "/tmp/tslv_scan_XXXXXX";
    CHECK(mkdtemp(scan_root) != nullptr, "temp scan game dir created");
    const std::string scan_dir = scan_root;
    make_pe_with_imports(scan_dir + "/Game.exe", {"d3d11.dll"});
    launch_verdict scanned;
    CHECK(!longan::launch_verdict_scan(scan_dir, "Game.exe", no_host,
                                       &scanned) &&
              scanned.state == launch_verdict_state::unknown,
          "scan with unready caps leaves the verdict unknown");
    CHECK(!longan::launch_verdict_read(scan_dir, &scanned),
          "unready scan stores no verdict to mislead the shelf");

    unsetenv("TRT_SYNTH_DRY_RUN");
    CHECK(longan::launch_verdict_scan(scan_dir, "Game.exe", full, &scanned),
          "pre-first-launch scan runs on metadata/imports alone");
    CHECK(scanned.state == launch_verdict_state::should_boot,
          "scan of a d3d11 title finds no known blocker");
    CHECK(contains(longan::launch_verdict_line(scanned),
                   "PROBABLY SUPPORTED"),
          "first launch already has a real verdict, not unknown");
    launch_verdict stored;
    CHECK(longan::launch_verdict_read(scan_dir, &stored) &&
              stored.state == launch_verdict_state::should_boot,
          "scan verdict is stored for the shelf to read back");

    char ac_root[] = "/tmp/tslv_scan_ac_XXXXXX";
    CHECK(mkdtemp(ac_root) != nullptr, "temp anti-cheat game dir created");
    const std::string ac_dir = ac_root;
    make_pe_with_imports(ac_dir + "/Game.exe",
                         {"d3d11.dll", "easyanticheat_x64.dll"});
    CHECK(longan::launch_verdict_scan(ac_dir, "Game.exe", full, &scanned) &&
              scanned.state == launch_verdict_state::may_not_boot,
          "scan finds the anti-cheat blocker before first launch");
    CHECK(contains(longan::launch_verdict_line(scanned), "NOT SUPPORTED") &&
              contains(longan::launch_verdict_line(scanned), "anti-cheat"),
          "anti-cheat scan verdict is NOT SUPPORTED with the reason");
    CHECK(!longan::launch_verdict_why(scanned, launch_verdict_history())
               .empty(),
          "scan verdict carries a plain-words reason");

    // --- staleness stamp: stored verdicts expire and rescan -------------
    launch_verdict stamped;
    CHECK(longan::launch_verdict_read(scan_dir, &stamped) &&
              stamped.stamp.present && stamped.stamp.exe == "Game.exe" &&
              stamped.stamp.exe_size > 0 && stamped.stamp.detector ==
                  trt_verdict_detector_version,
          "scan stamps the verdict with exe/build/feed/detector");
    // Offline the build version is "" and no live feed is loaded ("baked").
    CHECK(longan::launch_verdict_stamp_current(stamped, scan_dir, "",
                                               "baked"),
          "fresh stamp is current");
    CHECK(!longan::launch_verdict_stamp_current(stamped, scan_dir, "9.9.9.9",
                                                "baked"),
          "a new Tiramisu build expires the stored verdict");
    CHECK(!longan::launch_verdict_stamp_current(stamped, scan_dir, "",
                                                "feed-deadbeef-1"),
          "a new needs feed expires the stored verdict");
    {
      FILE* f = fopen((scan_dir + "/Game.exe").c_str(), "ab");
      if (f) { fputc(0, f); fclose(f); }
    }
    CHECK(!longan::launch_verdict_stamp_current(stamped, scan_dir, "",
                                                "baked"),
          "an updated game exe expires the stored verdict");
    CHECK(longan::launch_verdict_scan(scan_dir, "Game.exe", full, &scanned) &&
              longan::launch_verdict_stamp_current(scanned, scan_dir, "",
                                                   "baked"),
          "rescan after expiry stamps a current verdict again");
    launch_verdict unstamped;
    unstamped.state = launch_verdict_state::should_boot;
    CHECK(!longan::launch_verdict_stamp_current(unstamped, scan_dir, "",
                                                "baked"),
          "a verdict stored before stamping expires on first sight");

    // --- widened anti-cheat detection (tools list, runtime) -------------
    CHECK(trt_anti_cheat_module_name("vanguard.dll") &&
              trt_anti_cheat_module_name("Ricochet64.dll") &&
              trt_anti_cheat_module_name("xigncode3.dll") &&
              trt_anti_cheat_module_name("nprotect.dll") &&
              trt_anti_cheat_module_name("punkbuster.dll") &&
              trt_anti_cheat_module_name("fairfight.dll") &&
              trt_anti_cheat_module_name("EasyAntiCheat_x64.dll"),
          "anti-cheat import names match the tools list");
    CHECK(!trt_anti_cheat_module_name("vacuum.dll") &&
              !trt_anti_cheat_module_name("d3d11.dll") &&
              !trt_anti_cheat_file_name("Content/vanguard_level.pak"),
          "anti-cheat detection does not false-positive on lookalikes");
    CHECK(trt_anti_cheat_file_name("EasyAntiCheat/EasyAntiCheat_x64.dll") &&
              trt_anti_cheat_file_name("BEService.exe") &&
              trt_anti_cheat_file_name("vgc.exe") &&
              trt_anti_cheat_file_name("XIGNCODE3.xem"),
          "anti-cheat helper/driver files are detected in the folder");

    // Folder-marker scan: main exe imports nothing anti-cheat, the helper
    // beside it is the signal.
    char fm_root[] = "/tmp/tslv_scan_fm_XXXXXX";
    CHECK(mkdtemp(fm_root) != nullptr, "temp folder-marker game dir created");
    const std::string fm_dir = fm_root;
    make_pe_with_imports(fm_dir + "/Game.exe", {"d3d11.dll"});
    mkdir((fm_dir + "/EasyAntiCheat").c_str(), 0755);
    { FILE* f = fopen((fm_dir + "/EasyAntiCheat/EasyAntiCheat_x64.dll").c_str(), "wb"); if (f) fclose(f); }
    CHECK(longan::launch_verdict_scan(fm_dir, "Game.exe", full, &scanned) &&
              scanned.state == launch_verdict_state::may_not_boot &&
              (scanned.blockers & TRT_PRE_ANTI_CHEAT) != 0,
          "scan blocks on anti-cheat helper files in the folder");
    CHECK(contains(longan::launch_verdict_line(scanned), "NOT SUPPORTED") &&
              contains(longan::launch_verdict_line(scanned), "anti-cheat"),
          "folder anti-cheat verdict is NOT SUPPORTED plainly");

    // --- copy-protection detection (verdict only, no bypass) ------------
    CHECK(trt_copy_protection_section_name(".vmp0") &&
              trt_copy_protection_section_name(".themida") &&
              trt_copy_protection_section_name(".enigma1") &&
              !trt_copy_protection_section_name(".upx0") &&
              !trt_copy_protection_section_name(".text"),
          "protector sections detected, packer sections are not DRM");
    CHECK(trt_copy_protection_file_name("denuvo.dll") &&
              !trt_copy_protection_file_name("docs/denuvo-notes.txt"),
          "protector binaries detected, mentions in docs are not");
    char drm_root[] = "/tmp/tslv_scan_drm_XXXXXX";
    CHECK(mkdtemp(drm_root) != nullptr, "temp copy-protection game dir created");
    const std::string drm_dir = drm_root;
    make_pe_with_imports(drm_dir + "/Game.exe", {"d3d11.dll"}, ".vmp0");
    CHECK(longan::launch_verdict_scan(drm_dir, "Game.exe", full, &scanned) &&
              scanned.state == launch_verdict_state::may_not_boot &&
              (scanned.blockers & TRT_PRE_COPY_PROTECTION) != 0,
          "scan blocks on a protector section signature");
    CHECK(contains(longan::launch_verdict_line(scanned), "NOT SUPPORTED") &&
              contains(longan::launch_verdict_line(scanned),
                       "copy protection"),
          "copy-protection verdict is NOT SUPPORTED with the reason");

    // --- DirectPlay: verdict naming + honest-fail registration ----------
    CHECK(trt_directplay_module_name("dplayx.dll") &&
              trt_directplay_module_name("DPNET.DLL") &&
              !trt_directplay_module_name("dplay_helper.dll"),
          "DirectPlay module names are exact");
    char dp_root[] = "/tmp/tslv_scan_dp_XXXXXX";
    CHECK(mkdtemp(dp_root) != nullptr, "temp DirectPlay game dir created");
    const std::string dp_dir = dp_root;
    make_pe_with_imports(dp_dir + "/Game.exe", {"d3d11.dll", "dplayx.dll"});
    CHECK(longan::launch_verdict_scan(dp_dir, "Game.exe", full, &scanned) &&
              scanned.state == launch_verdict_state::may_not_boot &&
              (scanned.blockers & TRT_PRE_DIRECTPLAY) != 0,
          "scan blocks on DirectPlay imports");
    CHECK(contains(longan::launch_verdict_line(scanned), "NOT SUPPORTED") &&
              contains(longan::launch_verdict_line(scanned), "DirectPlay"),
          "DirectPlay verdict names DirectPlay multiplayer");
    CHECK(trt_bridge_register_directplay() == 0 &&
              trt_module_route("dplayx.dll") == TRT_ROUTE_BUILTIN &&
              trt_module_query("dplayx.dll", "DirectPlayCreate") == 1 &&
              trt_module_query("dpnet.dll", "DirectPlay8PeerCreate") == 1 &&
              trt_abi_arg_count("dplayx.dll", "DirectPlayCreate") == 3,
          "DirectPlay exports are registered honest-fail, ABI known");
    void* dp_out = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
    const int dp_hr = trt_dplay_DirectPlayCreate(nullptr, &dp_out, nullptr);
    CHECK(dp_hr == static_cast<int>(0x80004001u) && dp_out == nullptr,
          "DirectPlayCreate fails honestly (E_NOTIMPL, out nulled)");
  }

  printf("\n%d checks, %d failure(s)\n", checks, failures);
  return failures == 0 ? 0 : 1;
}

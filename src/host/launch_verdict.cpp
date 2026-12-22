// tiramisu/src/host/launch_verdict.cpp
// Reads the stored launch verdict and says it in plain words (see the header).
//
// The profile.json reader is deliberately narrow: it walks the one object the
// synthesizer writes under "preflight" and nothing else. A hand-written JSON
// parser would be a second implementation of a format this repo already owns
// in engine_synthesizer.cpp; this reads back exactly the members that file
// writes.
#include "launch_verdict.h"

#include "../trt/engine_synthesizer.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

namespace longan {
namespace {

#if defined(_WIN32)
constexpr const char* k_sep = "\\";
#else
constexpr const char* k_sep = "/";
#endif

// A profile.json is tens of KB; anything past this is not one we wrote.
constexpr long k_max_profile_bytes = 4 * 1024 * 1024;

std::string join_path(const std::string& base, const char* leaf) {
  if (base.empty()) return std::string();
  const char last = base.back();
  if (last == '/' || last == '\\') return base + leaf;
  return base + k_sep + leaf;
}

bool read_file(const std::string& path, std::string* out) {
  out->clear();
  FILE* file = fopen(path.c_str(), "rb");
  if (!file) return false;
  if (fseek(file, 0, SEEK_END) != 0) { fclose(file); return false; }
  const long size = ftell(file);
  if (size < 0 || size > k_max_profile_bytes) { fclose(file); return false; }
  if (fseek(file, 0, SEEK_SET) != 0) { fclose(file); return false; }
  out->resize(static_cast<size_t>(size));
  const size_t got = size > 0 ? fread(&(*out)[0], 1, static_cast<size_t>(size), file) : 0;
  fclose(file);
  out->resize(got);
  return got == static_cast<size_t>(size);
}

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

size_t skip_space(const std::string& text, size_t pos, size_t end) {
  while (pos < end && is_space(text[pos])) ++pos;
  return pos;
}

// `"key"` followed by ':' — returns the offset just past the colon.
bool find_member(const std::string& text, const char* key, size_t from, size_t to,
                 size_t* value_begin) {
  const std::string needle = std::string("\"") + key + "\"";
  size_t pos = from;
  while ((pos = text.find(needle, pos)) != std::string::npos && pos < to) {
    const size_t after = skip_space(text, pos + needle.size(), to);
    if (after < to && text[after] == ':') {
      if (value_begin) *value_begin = skip_space(text, after + 1, to);
      return true;
    }
    pos += needle.size();
  }
  return false;
}

// End of the object that starts at `open` (which must be '{'). String contents
// are skipped so a quote inside a message cannot swallow the closing brace.
bool object_end(const std::string& text, size_t open, size_t to, size_t* end) {
  if (open >= to || text[open] != '{') return false;
  int depth = 0;
  bool in_string = false, escaped = false;
  for (size_t i = open; i < to; ++i) {
    const char c = text[i];
    if (in_string) {
      if (escaped) escaped = false;
      else if (c == '\\') escaped = true;
      else if (c == '"') in_string = false;
      continue;
    }
    if (c == '"') in_string = true;
    else if (c == '{') ++depth;
    else if (c == '}') {
      if (--depth == 0) {
        *end = i + 1;
        return true;
      }
    }
  }
  return false;
}

bool member_bool(const std::string& text, const char* key, size_t from, size_t to,
                 bool* out) {
  size_t value = 0;
  if (!find_member(text, key, from, to, &value)) return false;
  if (text.compare(value, 4, "true") == 0) { *out = true; return true; }
  if (text.compare(value, 5, "false") == 0) { *out = false; return true; }
  return false;
}

bool member_string(const std::string& text, const char* key, size_t from,
                   size_t to, std::string* out) {
  size_t value = 0;
  if (!find_member(text, key, from, to, &value)) return false;
  if (value >= to || text[value] != '"') return false;
  std::string one;
  size_t pos = value + 1;
  while (pos < to && text[pos] != '"') {
    if (text[pos] == '\\' && pos + 1 < to) ++pos;
    one += text[pos++];
  }
  if (pos >= to) return false;
  *out = one;
  return true;
}

bool member_int64(const std::string& text, const char* key, size_t from,
                  size_t to, int64_t* out) {
  size_t value = 0;
  if (!find_member(text, key, from, to, &value)) return false;
  char* stop = nullptr;
  const long long parsed = strtoll(text.c_str() + value, &stop, 10);
  if (stop == text.c_str() + value) return false;
  *out = static_cast<int64_t>(parsed);
  return true;
}

bool member_uint(const std::string& text, const char* key, size_t from, size_t to,
                 unsigned* out) {
  size_t value = 0;
  if (!find_member(text, key, from, to, &value)) return false;
  char* stop = nullptr;
  const unsigned long parsed =
      strtoul(text.c_str() + value, &stop, 10);
  if (stop == text.c_str() + value) return false;
  *out = static_cast<unsigned>(parsed);
  return true;
}

// Strings of the "codes" array, which is the human-readable mirror of the
// blockers bitmask and the only usable signal if a future profile ever drops
// the numeric member.
void member_string_array(const std::string& text, const char* key, size_t from,
                         size_t to, std::vector<std::string>* out) {
  size_t value = 0;
  if (!find_member(text, key, from, to, &value)) return;
  if (value >= to || text[value] != '[') return;
  size_t pos = value + 1;
  while (pos < to && text[pos] != ']') {
    if (text[pos] == '"') {
      std::string one;
      ++pos;
      while (pos < to && text[pos] != '"') {
        if (text[pos] == '\\' && pos + 1 < to) ++pos;
        one += text[pos++];
      }
      if (pos < to) ++pos;
      out->push_back(one);
      continue;
    }
    if (text[pos] == ']') break;
    ++pos;
  }
}

unsigned flag_from_name(const std::string& name) {
  static const unsigned k_flags[] = {
      TRT_PRE_NOT_A_PE,     TRT_PRE_PAYLOAD_MISSING, TRT_PRE_MANAGED_HOST,
      TRT_PRE_NO_GFX_DEVICE, TRT_PRE_GFX_NOT_EXECUTED, TRT_PRE_NO_COMPOSITOR,
      TRT_PRE_ANTI_CHEAT,   TRT_PRE_STUB_MODULES,   TRT_PRE_UNMET_NEEDS,
      TRT_PRE_COPY_PROTECTION, TRT_PRE_DIRECTPLAY};
  static const char* k_names[] = {"not_a_pe",    "payload_missing", "no_managed_host",
                                  "no_gfx_device", "gfx_not_executed", "no_compositor",
                                  "anti_cheat",  "stub_modules",    "unmet_needs",
                                  "copy_protection", "directplay"};
  for (size_t i = 0; i < sizeof(k_flags) / sizeof(k_flags[0]); ++i) {
    if (name == k_names[i]) return k_flags[i];
  }
  return 0;
}

}  // namespace

const char* launch_verdict_flag_words(unsigned flag) {
  switch (flag) {
    case TRT_PRE_NOT_A_PE:
      return "isn't a Windows program the console can run";
    case TRT_PRE_PAYLOAD_MISSING:
      return "is missing game files it needs";
    case TRT_PRE_MANAGED_HOST:
      return "needs .NET, which this build can't run";
    case TRT_PRE_NO_GFX_DEVICE:
      return "asks for graphics the console can't give it";
    case TRT_PRE_GFX_NOT_EXECUTED:
      return "uses graphics the console can't draw yet";
    case TRT_PRE_NO_COMPOSITOR:
      return "can't get its picture onto the screen here";
    case TRT_PRE_ANTI_CHEAT:
      return "uses anti-cheat the console can't run";
    case TRT_PRE_STUB_MODULES:
      return "needs parts that are only stubbed in";
    case TRT_PRE_UNMET_NEEDS:
      return "needs a file that isn't here";
    case TRT_PRE_COPY_PROTECTION:
      return "uses copy protection the console can't run";
    case TRT_PRE_DIRECTPLAY:
      return "uses DirectPlay multiplayer, which isn't supported";
    default:
      return nullptr;
  }
}

std::string launch_verdict_reason(unsigned blockers) {
  for (unsigned bit = 1; bit != 0 && bit <= blockers; bit <<= 1) {
    if (!(blockers & bit)) continue;
    if (const char* words = launch_verdict_flag_words(bit)) return words;
  }
  if (blockers != 0) return "the console can't run it as it is";
  return std::string();
}

bool launch_verdict_read(const std::string& game_dir, launch_verdict* out) {
  if (out) *out = {};
  if (game_dir.empty() || !out) return false;
  const std::string path = join_path(join_path(game_dir, ".tiramisu"), "profile.json");
  std::string text;
  if (!read_file(path, &text)) return false;

  size_t value = 0;
  if (!find_member(text, "preflight", 0, text.size(), &value)) return false;
  if (text.compare(value, 4, "null") == 0) return false;  // never checked
  size_t region_end = 0;
  if (!object_end(text, value, text.size(), &region_end)) return false;

  bool runnable = false;
  const bool has_runnable = member_bool(text, "runnable", value, region_end, &runnable);
  unsigned blockers = 0;
  const bool has_blockers = member_uint(text, "blockers", value, region_end, &blockers);
  std::vector<std::string> codes;
  member_string_array(text, "codes", value, region_end, &codes);
  std::vector<std::string> lines;
  member_string_array(text, "lines", value, region_end, &lines);
  // The first line names the specific missing piece. Strip the "name: "
  // prefix; the reason already says which blocker it is.
  for (const auto& line : lines) {
    const size_t colon = line.find(": ");
    out->detail = (colon == std::string::npos) ? line : line.substr(colon + 2);
    if (!out->detail.empty()) break;
  }

  // Staleness stamp (absent in verdicts stored before stamping; those
  // expire and rescan). Parsed from the nested "stamp" object only.
  {
    size_t stamp_value = 0;
    if (find_member(text, "stamp", value, region_end, &stamp_value) &&
        stamp_value < region_end && text[stamp_value] == '{') {
      size_t stamp_end = 0;
      if (object_end(text, stamp_value, region_end, &stamp_end)) {
        launch_verdict_stamp stamp;
        int64_t exe_size = 0;
        member_string(text, "exe", stamp_value, stamp_end, &stamp.exe);
        if (member_int64(text, "exe_size", stamp_value, stamp_end, &exe_size) &&
            exe_size > 0)
          stamp.exe_size = static_cast<uint64_t>(exe_size);
        member_int64(text, "exe_mtime", stamp_value, stamp_end,
                     &stamp.exe_mtime);
        member_string(text, "build", stamp_value, stamp_end, &stamp.build);
        member_string(text, "feed", stamp_value, stamp_end, &stamp.feed);
        member_uint(text, "detector", stamp_value, stamp_end, &stamp.detector);
        stamp.present = !stamp.exe.empty();
        out->stamp = stamp;
      }
    }
  }

  out->blockers = blockers;
  if (has_runnable)
    out->state = runnable ? launch_verdict_state::should_boot
                          : launch_verdict_state::may_not_boot;
  else if (has_blockers)
    out->state = blockers == 0 ? launch_verdict_state::should_boot
                               : launch_verdict_state::may_not_boot;
  else
    return false;  // no verdict, only an empty object

  if (out->state == launch_verdict_state::may_not_boot) {
    out->reason = launch_verdict_reason(blockers);
    if (out->reason.empty()) {
      for (const auto& code : codes) {
        if (const char* words = launch_verdict_flag_words(flag_from_name(code))) {
          out->reason = words;
          break;
        }
      }
    }
    if (out->reason.empty()) out->reason = "the console can't run it as it is";
  }
  return true;
}

bool launch_verdict_stamp_current(const launch_verdict& verdict,
                                  const std::string& game_dir,
                                  const std::string& build,
                                  const std::string& feed) {
  const launch_verdict_stamp& stamp = verdict.stamp;
  if (!stamp.present || game_dir.empty()) return false;
  if (stamp.detector != trt_verdict_detector_version) return false;
  if (stamp.build != build || stamp.feed != feed) return false;
  if (stamp.exe_size == 0 || stamp.exe_mtime == 0) return false;
  // The stamp's exe is install-relative; separators follow the host that
  // wrote it. Forward slashes resolve on both, so normalize to them.
  std::string rel = stamp.exe;
  for (char& c : rel)
    if (c == '\\') c = '/';
  const std::string path = join_path(game_dir, rel.c_str());
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec || static_cast<uint64_t>(size) != stamp.exe_size) return false;
  const auto mtime = std::filesystem::last_write_time(path, ec);
  if (ec) return false;
  return static_cast<int64_t>(mtime.time_since_epoch().count()) ==
         stamp.exe_mtime;
}

launch_verdict_label launch_verdict_label_of(launch_verdict_state state,
                                             bool ran_clean_before) {
  // A clean run is proof; it outranks even a stale blocker. Without it, a
  // scan can only ever say PROBABLY — never claim boot proof from metadata.
  if (ran_clean_before) return launch_verdict_label::supported;
  switch (state) {
    case launch_verdict_state::may_not_boot:
      return launch_verdict_label::not_supported;
    case launch_verdict_state::should_boot:
      return launch_verdict_label::probably_supported;
    case launch_verdict_state::unknown:
      break;
  }
  return launch_verdict_label::unknown;
}

const char* launch_verdict_label_name(launch_verdict_label label) {
  switch (label) {
    case launch_verdict_label::supported:
      return "supported";
    case launch_verdict_label::probably_supported:
      return "probably_supported";
    case launch_verdict_label::not_supported:
      return "not_supported";
    case launch_verdict_label::unknown:
      break;
  }
  return "unknown";
}

bool launch_verdict_scan_caps_ready(const trt_host_caps& caps) {
  return caps.d3d11_device != 0 && caps.compositor != 0;
}

std::string launch_verdict_why(const launch_verdict& verdict,
                               const launch_verdict_history& history) {
  const launch_verdict_label label =
      launch_verdict_label_of(verdict.state, history.ran_clean_before);
  if (label == launch_verdict_label::supported)
    return "Booted clean on this console before.";
  // NOT SUPPORTED names the specific missing piece first.
  if (label == launch_verdict_label::not_supported && !verdict.detail.empty())
    return verdict.detail;
  if (history.same_game_failed) {
    if (history.last_code != 0) {
      char buf[160];
      if (history.last_code < 256)
        snprintf(buf, sizeof(buf),
                 "Crashed on launch the last time here (exit code %u).",
                 static_cast<unsigned>(history.last_code));
      else
        snprintf(buf, sizeof(buf),
                 "Crashed on launch the last time here (code 0x%08x).",
                 static_cast<unsigned>(history.last_code));
      return buf;
    }
    return "Crashed on launch the last time here.";
  }
  switch (label) {
    case launch_verdict_label::probably_supported:
      return "The check found no known blocker. It hasn't booted here yet, "
             "so the first launch is the proof.";
    case launch_verdict_label::not_supported:
      return "Not supported — no specific reason recorded yet. Launching "
             "will test it.";
    case launch_verdict_label::unknown:
    case launch_verdict_label::supported:
      break;
  }
  return "Not checked yet — no scan has run for this game. Launching will "
         "test it.";
}

std::string launch_verdict_line(const launch_verdict& v, bool ran_clean_before) {
  switch (launch_verdict_label_of(v.state, ran_clean_before)) {
    case launch_verdict_label::supported:
      return "SUPPORTED \xE2\x80\x94 booted clean here before";
    case launch_verdict_label::probably_supported:
      return "PROBABLY SUPPORTED \xE2\x80\x94 no known blocker found yet";
    case launch_verdict_label::not_supported:
      return std::string("NOT SUPPORTED \xE2\x80\x94 ") +
             (v.reason.empty() ? "the console can't run it as it is" : v.reason);
    case launch_verdict_label::unknown:
      break;
  }
  return "Not checked yet";
}

const char* launch_verdict_state_name(launch_verdict_state state) {
  switch (state) {
    case launch_verdict_state::should_boot:
      return "should_boot";
    case launch_verdict_state::may_not_boot:
      return "may_not_boot";
    case launch_verdict_state::unknown:
      break;
  }
  return "unknown";
}

}  // namespace longan

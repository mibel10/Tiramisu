// Live game-needs feed: parsed overlay over the baked needs table.
// See needs_live.h. The parser is a minimal reader for the flat feed
// schema only (objects with string / string-array / uint fields) — it is
// deliberately not a general JSON parser, and any malformed input yields
// "no live rows" instead of an error.
#include "needs_live.h"

#include "engine_synthesizer.h"
#include "../common/json_cursor.h"

#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace {
struct live_row {
  std::string key;
  std::string name;
  std::string engine_detail;
  std::string scripting;
  bool anticheat = false;
  std::string runtimes;
  std::string shims;
  std::string notes;
  std::string sources;
  std::string aliases;
  std::string dll_overrides;
  std::string env_flags;
  uint32_t appid = 0;
  bool tfx_upscale = false;
  std::string tfx_mode;
  uint32_t tfx_internal_width = 0;
  uint32_t tfx_internal_height = 0;
  bool tfx_fg_enabled = false;
  std::string tfx_fg_depth;
  std::string tfx_fg_reason;
};

std::string g_cache_path;
std::vector<live_row> g_rows;
std::mutex g_cache_lock;
std::filesystem::file_time_type g_mtime{};
uintmax_t g_size = 0;
bool g_loaded = false;
std::string g_generation = "baked";

std::string live_norm(const char* s) {
  std::string out;
  if (!s) return out;
  for (const char* p = s; *p; ++p) {
    char c = *p;
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += c;
  }
  return out;
}

bool alias_matches(const live_row& row, const std::string& key) {
  std::string_view list(row.aliases);
  while (!list.empty()) {
    const auto end = list.find(',');
    if (key == list.substr(0, end)) return true;
    if (end == std::string_view::npos) break;
    list.remove_prefix(end + 1);
  }
  return false;
}

bool parse_array(longan::detail::json_cursor& json, std::string& csv, bool aliases) {
  if (!json.consume('[')) return false;
  if (json.consume(']')) return true;
  do {
    std::string item;
    if (!json.read_string(&item) || item.find('\0') != std::string::npos ||
        item.find(',') != std::string::npos) return false;
    if (aliases) item = live_norm(item.c_str());
    if (item.empty()) continue;
    if (!csv.empty()) csv += ',';
    csv += item;
  } while (json.consume(','));
  return json.consume(']');
}

bool parse_uint32(longan::detail::json_cursor& json, uint32_t& out) {
  std::string number;
  if (!json.read_raw_number(&number) ||
      (number.size() > 1 && number.front() == '0')) return false;
  const auto end = number.data() + number.size();
  const auto parsed = std::from_chars(number.data(), end, out);
  return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool parse_row(longan::detail::json_cursor& json, live_row& row) {
  using field = std::pair<std::string_view, std::string live_row::*>;
  static constexpr field strings[] = {
      {"game", &live_row::name}, {"engine_detail", &live_row::engine_detail},
      {"scripting", &live_row::scripting}, {"notes", &live_row::notes},
      {"tfx_mode", &live_row::tfx_mode},
      {"tfx_fg_depth", &live_row::tfx_fg_depth},
      {"tfx_fg_reason", &live_row::tfx_fg_reason}};
  static constexpr field arrays[] = {
      {"runtimes", &live_row::runtimes}, {"shims", &live_row::shims},
      {"sources", &live_row::sources}, {"aliases", &live_row::aliases},
      {"dll_overrides", &live_row::dll_overrides}, {"env_flags", &live_row::env_flags}};
  if (!json.consume('{')) return false;
  std::unordered_set<std::string> seen;
  do {
    std::string key;
    if (!json.read_string(&key) || !json.consume(':') || !seen.insert(key).second)
      return false;
    bool handled = false;
    for (auto [name, member] : strings) {
      if (key != name) continue;
      auto& value = row.*member;
      if (!json.read_string(&value) || value.find('\0') != std::string::npos)
        return false;
      handled = true;
      break;
    }
    for (auto [name, member] : arrays) {
      if (key != name) continue;
      if (!parse_array(json, row.*member, name == "aliases")) return false;
      handled = true;
      break;
    }
    if (handled) continue;
    if (key == "steam_appid") {
      if (!parse_uint32(json, row.appid)) return false;
    } else if (key == "tfx_upscale") {
      if (!json.read_bool(&row.tfx_upscale)) return false;
    } else if (key == "tfx_fg_enabled") {
      if (!json.read_bool(&row.tfx_fg_enabled)) return false;
    } else if (key == "tfx_internal_width") {
      if (!parse_uint32(json, row.tfx_internal_width) ||
          row.tfx_internal_width > 3840u) return false;
    } else if (key == "tfx_internal_height") {
      if (!parse_uint32(json, row.tfx_internal_height) ||
          row.tfx_internal_height > 2160u) return false;
    } else if (key == "anticheat") {
      std::string value;
      if (!json.read_string(&value) || value.find('\0') != std::string::npos)
        return false;
      const auto state = live_norm(value.c_str());
      row.anticheat = !state.empty() && state != "none";
    } else if (!json.skip_value()) {
      return false;
    }
  } while (json.consume(','));
  if (!row.tfx_mode.empty() && row.tfx_mode != "auto" && row.tfx_mode != "fsr1" &&
      row.tfx_mode != "integer" && row.tfx_mode != "rcas") {
    return false;
  }
  if (!row.tfx_fg_depth.empty() && row.tfx_fg_depth != "depth" &&
      row.tfx_fg_depth != "flow-only" && row.tfx_fg_depth != "unknown") {
    return false;
  }
  row.key = live_norm(row.name.c_str());
  return !row.key.empty() && json.consume('}');
}

bool parse_feed(const std::string& text, std::vector<live_row>& rows) {
  if (text.size() > trt_needs_live_max_bytes) return false;
  longan::detail::json_cursor json{text, 0, true};
  if (!json.consume('[')) return false;
  std::unordered_set<std::string> keys;
  std::unordered_set<uint32_t> appids;
  do {
    live_row row;
    if (!parse_row(json, row) || !keys.insert(row.key).second ||
        (row.appid && !appids.insert(row.appid).second)) return false;
    std::string_view aliases = row.aliases;
    while (!aliases.empty()) {
      const auto end = aliases.find(',');
      if (!keys.emplace(aliases.substr(0, end)).second) return false;
      if (end == std::string_view::npos) break;
      aliases.remove_prefix(end + 1);
    }
    rows.push_back(std::move(row));
  } while (json.consume(','));
  if (!json.consume(']')) return false;
  json.skip_ws();
  return json.pos == text.size();
}

bool reload_if_changed() {
  if (g_cache_path.empty()) return false;
  std::error_code ec;
  const auto mt = std::filesystem::last_write_time(g_cache_path, ec);
  if (ec) {
    g_rows.clear();
    g_loaded = false;
    g_generation = "baked";
    return false;
  }
  const auto sz = std::filesystem::file_size(g_cache_path, ec);
  if (ec) {
    g_rows.clear();
    g_loaded = false;
    g_generation = "baked";
    return false;
  }
  if (g_loaded && mt == g_mtime && sz == g_size) return !g_rows.empty();
  std::vector<live_row> rows;
  std::string generation = "baked";
  if (sz <= trt_needs_live_max_bytes) {
    std::ifstream file(g_cache_path, std::ios::binary);
    std::string text(sz, '\0');
    if (!file.read(text.data(), static_cast<std::streamsize>(sz)) ||
        file.peek() != std::char_traits<char>::eof() || !parse_feed(text, rows)) {
      rows.clear();
    } else {
      // FNV-1a over the exact feed bytes: any edit is a new generation.
      uint64_t hash = 1469598103934665603ull;
      for (unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ull;
      }
      char buf[40];
      snprintf(buf, sizeof(buf), "feed-%016llx-%llu",
               static_cast<unsigned long long>(hash),
               static_cast<unsigned long long>(sz));
      generation = buf;
    }
  }
  g_rows.swap(rows);
  g_generation = generation;
  g_mtime = mt;
  g_size = sz;
  g_loaded = true;
  return !g_rows.empty();
}
}  // namespace

bool trt_needs_live_validate(const std::string& text) {
  std::vector<live_row> rows;
  return parse_feed(text, rows);
}

void trt_needs_live_set_cache_path(const char* path) {
  std::lock_guard<std::mutex> lock(g_cache_lock);
  g_cache_path = path ? path : "";
  g_rows.clear();
  g_loaded = false;
  g_generation = "baked";
}

std::string trt_needs_live_generation() {
  std::lock_guard<std::mutex> lock(g_cache_lock);
  reload_if_changed();
  return g_generation;
}

void trt_needs_live_reset_for_test() {
  trt_needs_live_set_cache_path(nullptr);
}

bool trt_needs_live_lookup(uint32_t appid, const char* game_name,
                           const char* exe_name, trt_game_needs* out) {
  if (!out) return false;
  std::lock_guard<std::mutex> lock(g_cache_lock);
  if (!reload_if_changed()) return false;
  const live_row* hit = nullptr;
  if (appid) {
    for (const auto& row : g_rows) {
      if (row.appid == appid) {
        hit = &row;
        break;
      }
    }
    if (!hit) return false;
  }
  std::string key = hit ? std::string{} : live_norm(game_name);
  if (!key.empty()) {
    for (const auto& row : g_rows) {
      if (row.key == key || alias_matches(row, key)) {
        hit = &row;
        break;
      }
    }
  }
  if (!hit && exe_name) {
    std::string stem = exe_name;
    size_t slash = stem.find_last_of("/\\");
    if (slash != std::string::npos) stem = stem.substr(slash + 1);
    size_t dot = stem.find_last_of('.');
    if (dot != std::string::npos) stem = stem.substr(0, dot);
    key = live_norm(stem.c_str());
    if (!key.empty()) {
      for (const auto& row : g_rows) {
        if (row.key == key || alias_matches(row, key)) {
          hit = &row;
          break;
        }
      }
    }
  }
  if (!hit) return false;
  static thread_local live_row snapshot;
  snapshot = *hit;
  hit = &snapshot;
  *out = trt_game_needs{};
  out->found = true;
  out->engine_detail = hit->engine_detail.c_str();
  out->scripting = hit->scripting.c_str();
  out->anticheat = hit->anticheat;
  out->runtimes = hit->runtimes.c_str();
  out->shims = hit->shims.c_str();
  out->notes = hit->notes.c_str();
  out->sources = hit->sources.c_str();
  out->dll_overrides = hit->dll_overrides.c_str();
  out->env_flags = hit->env_flags.c_str();
  out->tfx_upscale = hit->tfx_upscale;
  out->tfx_mode = hit->tfx_mode.empty() ? "auto" : hit->tfx_mode.c_str();
  out->tfx_internal_width = hit->tfx_internal_width;
  out->tfx_internal_height = hit->tfx_internal_height;
  out->tfx_fg_enabled = hit->tfx_fg_enabled;
  out->tfx_fg_depth = hit->tfx_fg_depth.empty() ? "flow-only" : hit->tfx_fg_depth.c_str();
  out->tfx_fg_reason = hit->tfx_fg_reason.c_str();
  return true;
}

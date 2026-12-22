// tiramisu/src/host/launch_guard.cpp
// See launch_guard.h. Portable on purpose: the offline gate exercises log
// routing/rotation, crash-loop detection, and the snapshot/conflict path
// on Linux; the console runs the same code.
#include "launch_guard.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <system_error>

namespace longan {
namespace {

namespace fs = std::filesystem;

#if defined(_WIN32)
constexpr char k_sep = '\\';
#else
constexpr char k_sep = '/';
#endif

char lower_ascii(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool iequals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (lower_ascii(a[i]) != lower_ascii(b[i])) return false;
  return true;
}

// FNV-1a, enough to separate titles that slugify identically.
uint32_t fnv1a(const std::string& s) {
  uint32_t h = 2166136261u;
  for (unsigned char c : s) {
    h ^= c;
    h *= 16777619u;
  }
  return h;
}

std::string json_escape(const std::string& s) {
  std::string out;
  for (char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += c;
        }
    }
  }
  return out;
}

const char* kind_name(save_conflict_kind k) {
  switch (k) {
    case save_conflict_kind::new_file: return "new";
    case save_conflict_kind::identical: return "identical";
    case save_conflict_kind::overwrite_newer: return "overwrite_newer";
    case save_conflict_kind::conflict_existing_newer: return "existing_newer";
    case save_conflict_kind::conflict_disagrees: return "disagrees";
  }
  return "new";
}

}  // namespace

std::string game_log_slug(const std::string& game) {
  std::string slug;
  bool last_dash = true;  // suppress a leading dash
  for (char raw : game) {
    const char c = lower_ascii(raw);
    const bool keep = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    if (keep) {
      slug += c;
      last_dash = false;
    } else if (!last_dash) {
      slug += '-';
      last_dash = true;
    }
    if (slug.size() >= 40) break;
  }
  while (!slug.empty() && slug.back() == '-') slug.pop_back();
  if (slug.empty()) slug = "game";
  char suffix[16];
  snprintf(suffix, sizeof(suffix), "-%06x", fnv1a(game) & 0xffffffu);
  return slug + suffix;
}

std::string game_log_rel_path(const std::string& game) {
  if (game.empty()) return std::string();
  return "logs/" + game_log_slug(game) + ".log";
}

std::string game_log_path(const std::string& local_state, const std::string& game) {
  if (local_state.empty() || game.empty()) return std::string();
  return local_state + k_sep + "logs" + k_sep + game_log_slug(game) + ".log";
}

bool log_rotate_if_needed(const std::string& path, uint64_t max_bytes, int keep) {
  if (path.empty() || max_bytes == 0 || keep < 1) return false;
  std::error_code ec;
  const uint64_t size = fs::file_size(path, ec);
  if (ec || size < max_bytes) return false;
  // Shift .keep-1 -> .keep ... .1 -> .2, dropping the oldest, then the
  // live file becomes .1. Renames that fail (missing backup) are fine;
  // the live rename is the one that must land.
  fs::remove(path + "." + std::to_string(keep), ec);
  for (int i = keep - 1; i >= 1; --i) {
    ec.clear();
    fs::rename(path + "." + std::to_string(i),
               path + "." + std::to_string(i + 1), ec);
  }
  ec.clear();
  fs::rename(path, path + ".1", ec);
  return !ec;
}

int game_logs_prune(const std::string& local_state, int keep_titles) {
  if (local_state.empty() || keep_titles < 0) return 0;
  const fs::path dir = fs::path(local_state) / "logs";
  std::error_code ec;
  if (!fs::is_directory(dir, ec)) return 0;
  struct title_log {
    fs::path base;
    fs::file_time_type mtime;
  };
  std::vector<title_log> titles;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end;
       it.increment(ec)) {
    const auto& e = *it;
    const std::string name = e.path().filename().string();
    // Title logs are <slug>.log; backups are <slug>.log.N and travel with
    // their title, so only the base file ranks the title.
    if (name.size() <= 4 || name.compare(name.size() - 4, 4, ".log") != 0)
      continue;
    std::error_code tec;
    if (!e.is_regular_file(tec)) continue;
    titles.push_back({e.path(), e.last_write_time(tec)});
  }
  if (static_cast<int>(titles.size()) <= keep_titles) return 0;
  std::sort(titles.begin(), titles.end(),
            [](const title_log& a, const title_log& b) {
              return a.mtime > b.mtime;  // newest first
            });
  int removed = 0;
  for (size_t i = static_cast<size_t>(keep_titles); i < titles.size(); ++i) {
    std::error_code rec;
    const bool gone = fs::remove(titles[i].base, rec);
    for (int b = 1; b <= k_game_log_backups; ++b) {
      rec.clear();
      fs::remove(titles[i].base.string() + "." + std::to_string(b), rec);
    }
    if (gone) ++removed;
  }
  return removed;
}

std::string crash_fault_key(uint32_t code, bool host_fault) {
  if (code != 0) {
    char buf[24];
    snprintf(buf, sizeof(buf), "code:%08x", static_cast<unsigned>(code));
    return buf;
  }
  return host_fault ? "host-fault" : "no-code";
}

crash_loop_decision crash_loop_on_failure(const crash_streak& prev,
                                          const std::string& game,
                                          uint32_t code, bool host_fault,
                                          bool was_safe_mode) {
  crash_loop_decision d;
  d.streak.game = game;
  d.streak.fault_key = crash_fault_key(code, host_fault);
  // A host death extends any streak of the same title: the fault that
  // took the app down cannot report its code, and a title that was
  // already failing identically has earned the safe-mode offer.
  const bool same = prev.count > 0 && iequals(prev.game, game) &&
                    (prev.fault_key == d.streak.fault_key || host_fault);
  d.streak.count = same ? prev.count + 1 : 1;
  d.streak.safe_mode_tried = was_safe_mode || (same && prev.safe_mode_tried);
  // The identical fault twice in a row is the loop signal. Keep offering
  // after a safe-mode failure too: the card wording changes ("safe mode
  // didn't fix this"), and a normal retry is still one shelf launch away.
  d.offer_safe_mode = d.streak.count >= 2;
  return d;
}

bool save_rel_path_safe(const std::string& rel) {
  if (rel.empty() || rel.size() > 512) return false;
  if (rel.front() == '/' || rel.back() == '/') return false;
  size_t pos = 0;
  while (pos < rel.size()) {
    const size_t slash = rel.find('/', pos);
    const std::string part = rel.substr(
        pos, slash == std::string::npos ? std::string::npos : slash - pos);
    if (part.empty() || part == "." || part == "..") return false;
    for (char c : part) {
      // No backslash (separator smuggling), no drive/ADS colon, no NUL or
      // control bytes. Everything else is a legal save filename.
      if (c == '\\' || c == ':' ||
          static_cast<unsigned char>(c) < 0x20)
        return false;
    }
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return true;
}

save_conflict_kind save_classify(const save_file_state& existing,
                                 const save_file_state& incoming) {
  if (!existing.exists) return save_conflict_kind::new_file;
  if (existing.mtime != 0 && incoming.mtime != 0) {
    // Zip timestamps have 2-second DOS granularity, so a backup of the
    // very file on the console can read up to 2 s older than it.
    const int64_t diff = incoming.mtime - existing.mtime;
    if (existing.size == incoming.size && diff >= -2 && diff <= 2)
      return save_conflict_kind::identical;
    if (diff > 2) return save_conflict_kind::overwrite_newer;
    if (diff < -2) return save_conflict_kind::conflict_existing_newer;
    // Same-ish mtime, different size: the copies disagree, a human decides.
    return save_conflict_kind::conflict_disagrees;
  }
  // Unknown mtime on a side: even equal size proves nothing about the
  // contents, and extraction would still replace the console copy.
  return save_conflict_kind::conflict_disagrees;
}

save_restore_plan save_restore_plan_build(
    const std::vector<save_file_state>& existing,
    const std::vector<save_file_state>& incoming) {
  save_restore_plan plan;
  for (const auto& inc : incoming) {
    if (!save_rel_path_safe(inc.rel)) continue;
    save_restore_entry entry;
    entry.incoming = inc;
    entry.incoming.exists = true;
    entry.existing.rel = inc.rel;
    for (const auto& ex : existing) {
      if (iequals(ex.rel, inc.rel)) {
        entry.existing = ex;
        break;
      }
    }
    entry.kind = save_classify(entry.existing, entry.incoming);
    switch (entry.kind) {
      case save_conflict_kind::new_file: ++plan.new_files; break;
      case save_conflict_kind::identical: ++plan.identical; break;
      case save_conflict_kind::overwrite_newer: ++plan.overwrites; break;
      case save_conflict_kind::conflict_existing_newer:
      case save_conflict_kind::conflict_disagrees:
        ++plan.overwrites;
        ++plan.conflicts;
        break;
    }
    plan.entries.push_back(std::move(entry));
  }
  return plan;
}

std::vector<std::string> save_restore_plan::overwrite_paths() const {
  std::vector<std::string> out;
  for (const auto& e : entries) {
    if (e.kind == save_conflict_kind::overwrite_newer ||
        e.kind == save_conflict_kind::conflict_existing_newer ||
        e.kind == save_conflict_kind::conflict_disagrees)
      out.push_back(e.existing.rel);
  }
  return out;
}

std::string save_restore_plan_json(const save_restore_plan& plan,
                                   const std::string& snapshot_dir) {
  std::string out = "{\"new_files\":" + std::to_string(plan.new_files) +
                    ",\"identical\":" + std::to_string(plan.identical) +
                    ",\"overwrites\":" + std::to_string(plan.overwrites) +
                    ",\"conflicts\":" + std::to_string(plan.conflicts) +
                    ",\"needs_confirm\":" +
                    (plan.needs_confirm() ? "true" : "false");
  if (!snapshot_dir.empty())
    out += ",\"snapshot\":\"" + json_escape(snapshot_dir) + "\"";
  out += ",\"conflict_files\":[";
  int listed = 0;
  for (const auto& e : plan.entries) {
    if (e.kind != save_conflict_kind::conflict_existing_newer &&
        e.kind != save_conflict_kind::conflict_disagrees)
      continue;
    if (listed >= 50) break;  // prompt data, not an inventory dump
    if (listed) out += ",";
    out += "{\"path\":\"" + json_escape(e.incoming.rel) +
           "\",\"kind\":\"" + kind_name(e.kind) +
           "\",\"existing_size\":" + std::to_string(e.existing.size) +
           ",\"existing_mtime\":" + std::to_string(e.existing.mtime) +
           ",\"incoming_size\":" + std::to_string(e.incoming.size) +
           ",\"incoming_mtime\":" + std::to_string(e.incoming.mtime) + "}";
    ++listed;
  }
  out += "]}";
  return out;
}

std::string save_snapshot_create(const std::string& root,
                                 const std::vector<std::string>& rel_paths,
                                 const std::string& stamp, int keep) {
  if (root.empty() || stamp.empty() || stamp.size() > 64) return std::string();
  for (char c : stamp) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                    (c >= 'A' && c <= 'Z') || c == '-';
    if (!ok) return std::string();
  }
  std::vector<std::string> paths;
  for (const auto& rel : rel_paths) {
    if (!save_rel_path_safe(rel)) return std::string();
    bool seen = false;
    for (const auto& kept : paths) seen = seen || iequals(kept, rel);
    if (!seen) paths.push_back(rel);  // duplicate zip entries snapshot once
  }

  const fs::path snap_root = fs::path(root) / "save-snapshots";
  const fs::path dest_dir = snap_root / stamp;
  std::error_code ec;
  if (fs::exists(dest_dir, ec)) return std::string();  // never merge snapshots
  fs::create_directories(dest_dir, ec);
  if (ec) return std::string();

  std::string manifest = "tiramisu pre-restore save snapshot\nstamp=" + stamp + "\n";
  bool ok = true;
  for (const auto& rel : paths) {
    const fs::path src = fs::path(root) / fs::path(rel);
    const fs::path dst = dest_dir / fs::path(rel);
    std::error_code fec;
    if (!fs::is_regular_file(src, fec)) { ok = false; break; }
    fs::create_directories(dst.parent_path(), fec);
    if (fec) { ok = false; break; }
    if (!fs::copy_file(src, dst, fs::copy_options::none, fec) || fec) {
      ok = false;
      break;
    }
    const uint64_t size = fs::file_size(src, fec);
    manifest += rel + "\t" + std::to_string(fec ? 0 : size) + "\n";
  }
  if (ok) {
    FILE* f = fopen((dest_dir / "manifest.txt").string().c_str(), "wb");
    if (!f) {
      ok = false;
    } else {
      ok = fwrite(manifest.data(), 1, manifest.size(), f) == manifest.size();
      ok = (fclose(f) == 0) && ok;
    }
  }
  if (!ok) {
    std::error_code rec;
    fs::remove_all(dest_dir, rec);  // no partial snapshot posing as a way back
    return std::string();
  }

  // Prune to the newest `keep` snapshots (stamp names sort chronologically
  // for the timestamp stamps the caller supplies).
  if (keep >= 1) {
    std::vector<fs::path> snaps;
    std::error_code iec;
    for (fs::directory_iterator it(snap_root, iec), end; !iec && it != end;
         it.increment(iec)) {
      std::error_code tec;
      if (it->is_directory(tec)) snaps.push_back(it->path());
    }
    std::sort(snaps.begin(), snaps.end());
    while (static_cast<int>(snaps.size()) > keep) {
      std::error_code rec;
      fs::remove_all(snaps.front(), rec);
      snaps.erase(snaps.begin());
    }
  }
  return dest_dir.string();
}

}  // namespace longan

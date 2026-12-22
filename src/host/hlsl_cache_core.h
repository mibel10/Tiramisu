// tiramisu/src/host/hlsl_cache_core.h
// Portable core of the HLSL -> DXBC disk cache (see shader_cache_util.h).
//
// Everything that does not need d3dcompiler lives here so the offline tests
// can exercise it on Linux: the cache key, the blob sanity check, the
// hit/miss/write/reject/evict counters, and the size-capped prune. The
// SPIR-V -> HLSL cache (src/trt/spirv_cache.cpp) is the model: version-tagged
// key, bounded entry, bounded directory, stats. Both caches share
// LocalState\cache\shaders, so this prune only ever touches hlsl_*.cso
// entries and never the SPIR-V cache's *.shc entries (and vice versa).
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

namespace longan {

// Bump when the compiler invocation or the emitted bytecode contract changes
// in a way that makes a stored entry stale. It is mixed into every key, so a
// bump orphans old entries (the prune then reclaims them) instead of serving
// bytecode compiled under the old rules. "-2" because the pre-hardening key
// was FNV(target + source) only: same source under a different entry point
// collided and served the wrong bytecode.
inline const char* hlsl_cache_format_tag() { return "tirahlsl-cache-2"; }

// A single DXBC blob is a few KB to a few hundred KB; anything past this is a
// corrupt or hostile file, not a cache entry.
inline constexpr size_t k_hlsl_cache_entry_cap = 4u << 20;
// Total on-disk budget for hlsl_*.cso. The SPIR-V cache in the same directory
// has its own 128MB cap, so the directory as a whole stays bounded.
inline constexpr size_t k_hlsl_cache_total_cap = 64u << 20;
// Pruning is checked every this many writes so a busy first run does not pay
// a directory scan per shader.
inline constexpr unsigned k_hlsl_cache_prune_period = 64;

// Key over everything the compiled bytecode depends on: format version,
// target profile, entry point, compile flags, and the source bytes. Fields
// are NUL-separated so ("ps_5_0", "main") cannot alias ("ps_5_0main", "").
// A null/empty entry means "main", matching D3DCompile's caller convention
// in shader_cache_util.h, so both spellings share one entry.
inline uint64_t hlsl_cache_key(const char* target, const char* entry,
                               uint32_t flags, const char* src, size_t len) {
  uint64_t h = 0xcbf29ce484222325ull;
  auto mix = [&h](const void* p, size_t n) {
    const unsigned char* b = static_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) {
      h ^= (uint64_t)b[i];
      h *= 0x100000001b3ull;
    }
  };
  auto mix_str = [&mix](const char* s) {
    if (s) mix(s, std::strlen(s));
    const unsigned char nul = 0;
    mix(&nul, 1);
  };
  mix_str(hlsl_cache_format_tag());
  mix_str(target);
  mix_str((entry && *entry) ? entry : "main");
  mix(&flags, sizeof(flags));
  if (src && len > 0) mix(src, len);
  return h;
}

inline std::string hlsl_cache_entry_name(uint64_t key) {
  char name[32];
  std::snprintf(name, sizeof(name), "hlsl_%016llx.cso",
                (unsigned long long)key);
  return name;
}

// Sanity check for a blob read back from disk before it is handed to
// Create*Shader: DXBC container magic, a plausible size, and the container's
// own total-size field agreeing with the file size. A half-written or stale
// entry fails here and is dropped instead of reaching the driver.
inline bool hlsl_cache_blob_valid(const void* data, size_t len) {
  if (!data || len < 32 || len > k_hlsl_cache_entry_cap) return false;
  const unsigned char* b = static_cast<const unsigned char*>(data);
  if (std::memcmp(b, "DXBC", 4) != 0) return false;
  // DXBC header: FourCC(4) + hash(16) + version(4) + total size(4) +
  // chunk count(4). Total size is little-endian, as is every DXBC field.
  const uint32_t total = (uint32_t)b[24] | ((uint32_t)b[25] << 8) |
                         ((uint32_t)b[26] << 16) | ((uint32_t)b[27] << 24);
  return total == len;
}

struct hlsl_cache_stats {
  uint64_t hits = 0;      // served from disk without compiling
  uint64_t misses = 0;    // no usable entry on disk
  uint64_t writes = 0;    // entries stored
  uint64_t rejected = 0;  // corrupt / truncated / oversized entries dropped
  uint64_t evicted = 0;   // entries removed to stay under the size cap
};

namespace hlsl_cache_detail {
inline std::atomic<uint64_t>& counter(int which) {
  static std::atomic<uint64_t> counters[5];
  return counters[which];
}
inline std::atomic<unsigned>& writes_since_prune() {
  static std::atomic<unsigned> n{0};
  return n;
}
}  // namespace hlsl_cache_detail

enum hlsl_cache_counter {
  k_hlsl_hits = 0,
  k_hlsl_misses = 1,
  k_hlsl_writes = 2,
  k_hlsl_rejected = 3,
  k_hlsl_evicted = 4,
};

inline void hlsl_cache_bump(hlsl_cache_counter which, uint64_t by = 1) {
  hlsl_cache_detail::counter((int)which).fetch_add(by,
                                                   std::memory_order_relaxed);
}

inline hlsl_cache_stats hlsl_cache_stats_get() {
  hlsl_cache_stats s;
  s.hits = hlsl_cache_detail::counter(k_hlsl_hits).load();
  s.misses = hlsl_cache_detail::counter(k_hlsl_misses).load();
  s.writes = hlsl_cache_detail::counter(k_hlsl_writes).load();
  s.rejected = hlsl_cache_detail::counter(k_hlsl_rejected).load();
  s.evicted = hlsl_cache_detail::counter(k_hlsl_evicted).load();
  return s;
}

inline void hlsl_cache_stats_reset() {
  for (int i = 0; i < 5; ++i) hlsl_cache_detail::counter(i).store(0);
  hlsl_cache_detail::writes_since_prune().store(0);
}

// One line for the host log, mirroring spirv_cache_stats_line().
inline std::string hlsl_cache_stats_line() {
  const hlsl_cache_stats s = hlsl_cache_stats_get();
  char buf[256];
  std::snprintf(buf, sizeof(buf),
                "hlsl shader cache: %llu hit(s), %llu miss(es), %llu "
                "write(s), %llu rejected, %llu evicted",
                (unsigned long long)s.hits, (unsigned long long)s.misses,
                (unsigned long long)s.writes, (unsigned long long)s.rejected,
                (unsigned long long)s.evicted);
  return buf;
}

// True every k_hlsl_cache_prune_period-th stored entry, so the caller prunes
// occasionally instead of scanning the directory on every write.
inline bool hlsl_cache_prune_due() {
  const unsigned n =
      hlsl_cache_detail::writes_since_prune().fetch_add(1) + 1;
  return (n % k_hlsl_cache_prune_period) == 0;
}

inline std::string hlsl_cache_join_path(const std::string& a, const char* b) {
  if (a.empty()) return b;
  const char last = a[a.size() - 1];
  if (last == '/' || last == '\\') return a + b;
  return a + "/" + b;
}

namespace hlsl_cache_detail {

inline bool is_hlsl_entry_name(const std::string& name) {
  // hlsl_<16 hex>.cso, exactly what hlsl_cache_entry_name() produces. The
  // strict shape keeps the prune away from the SPIR-V cache's *.shc entries
  // and from anything else a user dropped in the directory.
  if (name.size() != 5 + 16 + 4) return false;
  if (name.compare(0, 5, "hlsl_") != 0) return false;
  if (name.compare(name.size() - 4, 4, ".cso") != 0) return false;
  for (size_t i = 5; i < 5 + 16; ++i) {
    const char c = name[i];
    const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!hex) return false;
  }
  return true;
}

struct entry_meta {
  std::string path;
  unsigned long long size = 0;
  long long mtime = 0;
};

inline bool list_entries(const std::string& dir,
                         std::vector<entry_meta>* out) {
  out->clear();
#if defined(_WIN32)
  const std::string pattern = hlsl_cache_join_path(dir, "hlsl_*.cso");
  struct _finddata_t fd;
  intptr_t h = _findfirst(pattern.c_str(), &fd);
  if (h == -1) return false;
  do {
    if (!is_hlsl_entry_name(fd.name)) continue;
    entry_meta m;
    m.path = hlsl_cache_join_path(dir, fd.name);
    m.size = (unsigned long long)fd.size;
    m.mtime = (long long)fd.time_write;
    out->push_back(std::move(m));
  } while (_findnext(h, &fd) == 0);
  _findclose(h);
#else
  DIR* d = opendir(dir.c_str());
  if (!d) return false;
  while (struct dirent* e = readdir(d)) {
    const std::string name = e->d_name;
    if (!is_hlsl_entry_name(name)) continue;
    struct stat st;
    const std::string p = hlsl_cache_join_path(dir, e->d_name);
    if (stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
    entry_meta m;
    m.path = p;
    m.size = (unsigned long long)st.st_size;
    m.mtime = (long long)st.st_mtime;
    out->push_back(std::move(m));
  }
  closedir(d);
#endif
  return true;
}

}  // namespace hlsl_cache_detail

// Drop oldest hlsl_*.cso entries until the directory is under cap_bytes.
// Returns the number of files removed. keep_path (optional) is never
// removed: it is the entry the caller just wrote, and several entries often
// share a modification second, so age alone cannot tell them apart.
inline int hlsl_cache_prune(const std::string& dir, size_t cap_bytes,
                            const char* keep_path = nullptr) {
  if (dir.empty()) return 0;
  std::vector<hlsl_cache_detail::entry_meta> entries;
  if (!hlsl_cache_detail::list_entries(dir, &entries) || entries.empty())
    return 0;

  unsigned long long total = 0;
  for (const auto& e : entries) total += e.size;
  if (total <= cap_bytes) return 0;

  std::sort(entries.begin(), entries.end(),
            [](const hlsl_cache_detail::entry_meta& a,
               const hlsl_cache_detail::entry_meta& b) {
              if (a.mtime != b.mtime) return a.mtime < b.mtime;  // oldest 1st
              return a.path < b.path;  // stable when a second is shared
            });
  int removed = 0;
  for (const auto& e : entries) {
    if (total <= cap_bytes) break;
    if (keep_path && e.path == keep_path) continue;
    if (std::remove(e.path.c_str()) == 0) {
      total -= e.size;
      ++removed;
    }
  }
  if (removed > 0) hlsl_cache_bump(k_hlsl_evicted, (uint64_t)removed);
  return removed;
}

}  // namespace longan

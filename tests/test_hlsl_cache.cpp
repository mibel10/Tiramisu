// tiramisu/tests/test_hlsl_cache.cpp
// Offline checks for the HLSL -> DXBC disk cache core: the key must separate
// everything the bytecode depends on (the old key omitted the entry point,
// so the same source compiled for two entries served one entry's bytecode
// for both), corrupt blobs must be rejected before they reach the driver,
// and the directory must stay bounded without touching the SPIR-V cache's
// entries that share it.
#include "../src/host/hlsl_cache_core.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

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

static bool write_file(const std::string& path, size_t bytes, long mtime) {
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return false;
  std::string blob(bytes, 'x');
  const size_t wrote = fwrite(blob.data(), 1, blob.size(), f);
  if (fclose(f) != 0 || wrote != bytes) return false;
  struct utimbuf times;
  times.actime = mtime;
  times.modtime = mtime;
  return utime(path.c_str(), &times) == 0;
}

static bool exists(const std::string& path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0;
}

int main() {
  using namespace longan;
  const char* src = "float4 main() : SV_Target { return 1; }";
  const size_t len = strlen(src);

  // ---- key sensitivity ----------------------------------------------------
  const uint64_t base = hlsl_cache_key("ps_5_0", "main", 0, src, len);
  CHECK(base == hlsl_cache_key("ps_5_0", "main", 0, src, len),
        "same inputs give the same key");
  CHECK(base != hlsl_cache_key("ps_5_0", "other_entry", 0, src, len),
        "entry point is in the key");
  CHECK(base != hlsl_cache_key("vs_5_0", "main", 0, src, len),
        "target profile is in the key");
  CHECK(base != hlsl_cache_key("ps_5_0", "main", 0x8000, src, len),
        "compile flags are in the key");
  CHECK(base != hlsl_cache_key("ps_5_0", "main", 0, src, len - 1),
        "source length is in the key");
  CHECK(hlsl_cache_key("ps_5_0", nullptr, 0, src, len) == base,
        "null entry means main");
  CHECK(hlsl_cache_key("ps_5_0", "", 0, src, len) == base,
        "empty entry means main");
  CHECK(hlsl_cache_key("ps_5_0main", "", 0, src, len) !=
            hlsl_cache_key("ps_5_0", "main", 0, src, len),
        "field boundaries cannot alias");
  CHECK(std::string(hlsl_cache_format_tag()).size() > 0,
        "format version tag exists (mixed into every key)");
  CHECK(hlsl_cache_entry_name(base).rfind("hlsl_", 0) == 0 &&
            hlsl_cache_entry_name(base).size() == 25,
        "entry name is hlsl_<16 hex>.cso");

  // ---- blob validation ------------------------------------------------------
  {
    std::string blob(64, '\0');
    memcpy(&blob[0], "DXBC", 4);
    blob[24] = 64;  // total-size field, little-endian
    CHECK(hlsl_cache_blob_valid(blob.data(), blob.size()),
          "well-formed DXBC container accepted");
    blob[24] = 63;
    CHECK(!hlsl_cache_blob_valid(blob.data(), blob.size()),
          "truncated container rejected");
    blob[24] = 64;
    blob[0] = 'X';
    CHECK(!hlsl_cache_blob_valid(blob.data(), blob.size()),
          "bad magic rejected");
    CHECK(!hlsl_cache_blob_valid(blob.data(), 16),
          "undersized blob rejected");
    CHECK(!hlsl_cache_blob_valid(nullptr, 64), "null blob rejected");
    CHECK(!hlsl_cache_blob_valid(blob.data(), k_hlsl_cache_entry_cap + 1),
          "oversized blob rejected");
  }

  // ---- stats ----------------------------------------------------------------
  hlsl_cache_stats_reset();
  hlsl_cache_bump(k_hlsl_hits);
  hlsl_cache_bump(k_hlsl_hits);
  hlsl_cache_bump(k_hlsl_misses);
  hlsl_cache_bump(k_hlsl_rejected);
  hlsl_cache_bump(k_hlsl_evicted, 3);
  {
    const hlsl_cache_stats s = hlsl_cache_stats_get();
    CHECK(s.hits == 2 && s.misses == 1 && s.writes == 0 && s.rejected == 1 &&
              s.evicted == 3,
          "hit/miss/reject/evict counters track");
    CHECK(hlsl_cache_stats_line().find("2 hit(s)") != std::string::npos,
          "stats line reports the counters");
  }
  hlsl_cache_stats_reset();
  CHECK(hlsl_cache_stats_get().hits == 0, "stats reset clears counters");
  {
    bool due_once = false;
    for (unsigned i = 0; i < k_hlsl_cache_prune_period; ++i)
      due_once = hlsl_cache_prune_due() || due_once;
    CHECK(due_once, "prune comes due within one period of writes");
  }

  // ---- prune ------------------------------------------------------------------
  char tmpl[] = "/tmp/test_hlsl_cache_XXXXXX";
  const char* dir_c = mkdtemp(tmpl);
  CHECK(dir_c != nullptr, "temp cache dir created");
  if (!dir_c) return 1;
  const std::string dir = dir_c;

  const std::string oldest =
      hlsl_cache_join_path(dir, hlsl_cache_entry_name(1).c_str());
  const std::string middle =
      hlsl_cache_join_path(dir, hlsl_cache_entry_name(2).c_str());
  const std::string newest =
      hlsl_cache_join_path(dir, hlsl_cache_entry_name(3).c_str());
  const std::string spirv_entry =
      hlsl_cache_join_path(dir, "0123456789abcdef.shc");
  const std::string foreign = hlsl_cache_join_path(dir, "hlsl_nothex.cso");
  CHECK(write_file(oldest, 1000, 1000000), "oldest entry written");
  CHECK(write_file(middle, 1000, 2000000), "middle entry written");
  CHECK(write_file(newest, 1000, 3000000), "newest entry written");
  CHECK(write_file(spirv_entry, 5000, 500000), "spirv entry written");
  CHECK(write_file(foreign, 5000, 500000), "foreign file written");

  hlsl_cache_stats_reset();
  CHECK(hlsl_cache_prune(dir, 100000) == 0, "under cap prunes nothing");
  CHECK(exists(oldest) && exists(newest), "under cap keeps every entry");

  // Cap fits one hlsl entry: oldest two go, newest stays, and neither the
  // SPIR-V entry nor the foreign file counts toward (or is removed by) the
  // HLSL prune even though both are older and larger.
  const int removed = hlsl_cache_prune(dir, 1000);
  CHECK(removed == 2, "over cap removes down to the cap");
  CHECK(!exists(oldest) && !exists(middle), "oldest entries evicted first");
  CHECK(exists(newest), "newest entry survives the prune");
  CHECK(exists(spirv_entry), "spirv cache entry untouched by hlsl prune");
  CHECK(exists(foreign), "foreign file untouched by hlsl prune");
  CHECK(hlsl_cache_stats_get().evicted == 2, "evictions counted in stats");

  // keep_path protects the just-written entry even when it is the oldest.
  CHECK(write_file(oldest, 1000, 1000000), "old entry rewritten");
  const int removed2 = hlsl_cache_prune(dir, 1000, oldest.c_str());
  CHECK(removed2 == 1 && exists(oldest) && !exists(newest),
        "keep_path entry is never pruned");
  CHECK(hlsl_cache_prune("", 0) == 0, "empty dir prunes nothing");
  CHECK(hlsl_cache_prune(dir + "/missing", 0) == 0,
        "missing dir prunes nothing");

  remove(oldest.c_str());
  remove(spirv_entry.c_str());
  remove(foreign.c_str());
  rmdir(dir.c_str());

  printf("%s: %d check(s), %d failure(s)\n",
         failures ? "FAIL" : "ALL PASS", checks, failures);
  return failures ? 1 : 0;
}

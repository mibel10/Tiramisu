// tiramisu/src/trt/bridge_criware.cpp
// CriWare (CRI Middleware: ADX2 CriAtomEx audio + CriMana/Sofdec video +
// CriFs) honest shell.
//
// What this bridge is, and is not:
//   * Real handle objects with real lifecycles. Every player / ACB / binder
//     is its own heap object in a live registry; Destroy/Release invalidates
//     exactly that handle, double-destroy and bogus handles are rejected,
//     and two players never share state (the old stub returned the address
//     of one shared static for every player).
//   * LoadAcbFile actually opens the named .acb through the guest VFS and
//     parses its @UTF table header (columns, CueNameTable/CueTable nested
//     tables when present, so cue names/ids can be validated). A missing
//     file, a non-@UTF file, a truncated table, or a named-but-missing AWB
//     returns NULL -- the documented failure -- instead of a fake handle.
//   * Status state machines follow the documented transitions:
//       AtomEx player: STOP -> PREP -> PLAYING -> PLAYEND, or -> ERROR
//         (CRIATOMEXPLAYER_STATUS_* = 0/1/2/3/4, verified against CRI's
//         ADX manual; playback ids report PREP/PLAYING/REMOVED = 1/2/3).
//       Mana player:   STOP -> DECHDR -> PREP -> PLAYING -> PLAYEND, or
//         -> ERROR (CRIMANAPLAYER_STATUS_* = 0/1/3/4/5/6 in the native
//         ordering; CRI's Unity wrapper inserts a READY state the native
//         enum does not have, so native titles polling GetStatus see the
//         native values -- this ordering is from the native headers as
//         remembered, not re-verified against a shipped cri_mana.dll).
//     A title polling GetStatus therefore always terminates: playback ends
//     in PLAYEND or ERROR, never spins in PREP/PLAYING forever.
//   * No ADX/HCA audio decode and no Sofdec video decode (both are large
//     proprietary codecs; a game-shipped native CRI DLL still wins over
//     this bridge via try_native_override). Playback is SILENT / black for
//     a bounded duration, disclosed here and in the log: WAV and ADX files
//     report their real duration from their headers; cues and other files
//     use a disclosed nominal duration (see k_cue_nominal_ms and the
//     size-based estimates). Silence with an honest status is the Bink
//     bridge's black-frames bargain: cutscenes and voice sequencing
//     terminate instead of soft-locking, and nothing claims to have
//     decoded audio it did not decode.
//   * No fake success: Initialize returns CriBool (1 = CRI_TRUE; the old
//     stub returned 0, which a real caller reads as CRI_FALSE = failure),
//     Start with no/invalid source returns the invalid playback id 0 and
//     lands the player in ERROR, RegisterAcfFile returns CRI_FALSE for a
//     missing/non-@UTF ACF, and unknown cue names (when the ACB's cue
//     table was parsed) fail at Start instead of "playing".
//
// Export spellings are the real CRI ones (criAtomEx_Initialize,
// criAtomExPlayer_GetStatus, criAtomExAcb_LoadAcbFile with its real
// 6-argument signature, criManaPlayer_SetFile(player, binder, path), ...).
// The previous invented spellings (CriAtom_Initialize, CriMana_Initialize,
// CriFs_Initialize, ...) stay registered as aliases onto the same state so
// anything that bound to them keeps working, but with honest returns.
#include "bridge_criware.h"
#include "thunk.h"
#include "trt.h"

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {
namespace crilog { static void line(const char* s) { trt_core_log(s); } }
#define log_line(s_) crilog::line(s_)

// ---- status values (documented CRI enums, see header comment) ----
constexpr int kAtomStop = 0;
constexpr int kAtomPrep = 1;
constexpr int kAtomPlaying = 2;
constexpr int kAtomPlayEnd = 3;
constexpr int kAtomError = 4;

constexpr int kPlaybackPrep = 1;
constexpr int kPlaybackPlaying = 2;
constexpr int kPlaybackRemoved = 3;

constexpr int kManaStop = 0;
constexpr int kManaDecHdr = 1;
constexpr int kManaWaitPrep = 2;
constexpr int kManaPrep = 3;
constexpr int kManaPlaying = 4;
constexpr int kManaPlayEnd = 5;
constexpr int kManaError = 6;

// Disclosed nominal durations for silent playback whose real length this
// shell cannot know without decoding. A cue is short by default so voice /
// SE sequencing that waits for PLAYEND terminates promptly; looping BGM
// cues will cycle at this period (audibly silent either way).
constexpr long long k_cue_nominal_ms = 1500;
constexpr long long k_atom_prep_ms = 40;
constexpr long long k_mana_dechdr_ms = 40;
constexpr long long k_mana_prep_ms = 90;

constexpr unsigned k_magic_atom_player = 0x43524941u;  // 'CRIA'
constexpr unsigned k_magic_mana_player = 0x4352494du;  // 'CRIM'
constexpr unsigned k_magic_acb = 0x43524942u;          // 'CRIB'
constexpr unsigned k_magic_binder = 0x43524946u;       // 'CRIF'

long long now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

long long clamp_ll(long long v, long long lo, long long hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

// Same guest-path resolution every other file call uses (see bridge_bink).
FILE* open_guest_file(const char* name) {
  if (!name || !name[0]) return nullptr;
  u16 wpath[512] = {};
  size_t n = 0;
  for (; name[n] && n < 511u; ++n)
    wpath[n] = static_cast<u16>(static_cast<unsigned char>(name[n]));
  wpath[n] = 0;
  char resolved[1024] = {};
  const char* open_p = name;
  if (trt_vfs_resolve_utf16_rw(wpath, 0, resolved, sizeof(resolved)) == 0 &&
      resolved[0]) {
    open_p = resolved;
  }
  return fopen(open_p, "rb");
}

// Read up to `cap` bytes of a guest file. Returns false when the file
// cannot be opened at all; file_size_out always gets the true size.
bool read_guest_file(const char* name, size_t cap,
                     std::vector<unsigned char>* out,
                     unsigned long long* file_size_out) {
  out->clear();
  *file_size_out = 0;
  FILE* fp = open_guest_file(name);
  if (!fp) return false;
  if (fseek(fp, 0, SEEK_END) == 0) {
    long end = ftell(fp);
    if (end > 0) *file_size_out = static_cast<unsigned long long>(end);
    fseek(fp, 0, SEEK_SET);
  }
  size_t want = cap;
  if (*file_size_out > 0 && *file_size_out < want)
    want = static_cast<size_t>(*file_size_out);
  out->resize(want);
  size_t got = want ? fread(out->data(), 1, want, fp) : 0;
  out->resize(got);
  fclose(fp);
  return true;
}

bool guest_file_exists(const char* name, unsigned long long* size_out) {
  FILE* fp = open_guest_file(name);
  if (!fp) return false;
  *size_out = 0;
  if (fseek(fp, 0, SEEK_END) == 0) {
    long end = ftell(fp);
    if (end > 0) *size_out = static_cast<unsigned long long>(end);
  }
  fclose(fp);
  return true;
}

// ---- @UTF table parsing (ACB / ACF container) ----
// An ACB is one @UTF table whose single row holds nested @UTF sub-tables
// (CueNameTable, CueTable, WaveformTable, ...) as data-blob columns.
// Layout (all integers big-endian, offsets relative to byte 8):
//   0  "@UTF"          4  u32 table size (bytes after this field)
//   8  u16 version    10  u16 rows offset
//  12  u32 strings offset   16  u32 data offset
//  20  u32 table-name offset (into strings)
//  24  u16 column count     26  u16 row width     28  u32 row count
//  32  column definitions: u8 storage|type, u32 name offset, then the
//      constant value inline when storage == constant.
// Column types: 0 u8, 1 s8, 2 u16, 3 s16, 4 u32, 5 s32, 6 u64, 7 s64,
// 8 f32, 9 f64, 10 string (u32 offset into strings), 11 data (u32 offset
// into data section + u32 size). Storage: 0 = zero, 1 = constant,
// 2 = per-row. Everything is bounds-checked; a malformed table parses as
// "not ok" instead of reading out of bounds.
struct UtfColumn {
  std::string name;
  int type = 0;
  int storage = 0;
  size_t row_offset = 0;   // valid when storage == 2
  size_t const_offset = 0; // valid when storage == 1
};

struct UtfTable {
  bool ok = false;
  const unsigned char* base = nullptr;
  size_t len = 0;
  size_t rows_at = 0;
  size_t strings_at = 0;
  size_t data_at = 0;
  unsigned row_width = 0;
  unsigned row_count = 0;
  std::vector<UtfColumn> columns;
};

bool be16(const unsigned char* p, size_t len, size_t at, unsigned* out) {
  if (at + 2 > len) return false;
  *out = (static_cast<unsigned>(p[at]) << 8) | p[at + 1];
  return true;
}
bool be32(const unsigned char* p, size_t len, size_t at, unsigned* out) {
  if (at + 4 > len) return false;
  *out = (static_cast<unsigned>(p[at]) << 24) |
         (static_cast<unsigned>(p[at + 1]) << 16) |
         (static_cast<unsigned>(p[at + 2]) << 8) | p[at + 3];
  return true;
}

size_t utf_type_size(int type) {
  switch (type) {
    case 0: case 1: return 1;
    case 2: case 3: return 2;
    case 4: case 5: case 8: case 10: return 4;
    case 6: case 7: case 9: case 11: return 8;
    default: return 0;
  }
}

bool utf_string_at(const UtfTable& t, unsigned str_off, std::string* out) {
  size_t at = t.strings_at + str_off;
  if (at >= t.len) return false;
  size_t end = at;
  while (end < t.len && t.base[end] != 0) ++end;
  if (end >= t.len) return false;  // unterminated within the buffer
  out->assign(reinterpret_cast<const char*>(t.base + at), end - at);
  return true;
}

bool parse_utf(const unsigned char* buf, size_t len, UtfTable* t) {
  *t = UtfTable{};
  if (!buf || len < 32) return false;
  if (memcmp(buf, "@UTF", 4) != 0) return false;
  unsigned table_size = 0, rows_off = 0, strings_off = 0, data_off = 0;
  unsigned name_off = 0, col_count = 0, row_width = 0, row_count = 0;
  unsigned version = 0;
  if (!be32(buf, len, 4, &table_size)) return false;
  if (!be16(buf, len, 8, &version)) return false;
  if (!be16(buf, len, 10, &rows_off)) return false;
  if (!be32(buf, len, 12, &strings_off)) return false;
  if (!be32(buf, len, 16, &data_off)) return false;
  if (!be32(buf, len, 20, &name_off)) return false;
  if (!be16(buf, len, 24, &col_count)) return false;
  if (!be16(buf, len, 26, &row_width)) return false;
  if (!be32(buf, len, 28, &row_count)) return false;
  (void)version;
  (void)name_off;
  // The declared table must fit the buffer we actually read (a truncated
  // read of a huge ACB is allowed: then only the header is validated and
  // nested extraction below simply finds nothing in bounds).
  size_t declared_end = 8 + static_cast<size_t>(table_size);
  if (table_size < 24u || declared_end < 32u) return false;
  if (col_count == 0 || col_count > 1024u) return false;
  if (row_count > 1000000u) return false;
  t->base = buf;
  t->len = len;
  t->rows_at = 8 + rows_off;
  t->strings_at = 8 + strings_off;
  t->data_at = 8 + data_off;
  t->row_width = row_width;
  t->row_count = row_count;
  if (t->strings_at >= len && col_count > 0) return false;
  size_t at = 32;
  size_t row_cursor = 0;
  for (unsigned i = 0; i < col_count; ++i) {
    if (at + 5 > len) return false;
    unsigned flags = buf[at];
    unsigned col_name_off = 0;
    if (!be32(buf, len, at + 1, &col_name_off)) return false;
    at += 5;
    UtfColumn col;
    col.storage = static_cast<int>(flags >> 4);
    col.type = static_cast<int>(flags & 0x0f);
    size_t sz = utf_type_size(col.type);
    if (sz == 0) return false;
    if (!utf_string_at(*t, col_name_off, &col.name)) return false;
    if (col.storage == 1) {
      col.const_offset = at;
      at += sz;
      if (at > len) return false;
    } else if (col.storage == 2) {
      col.row_offset = row_cursor;
      row_cursor += sz;
    } else if (col.storage != 0) {
      return false;
    }
    t->columns.push_back(col);
  }
  if (row_cursor > row_width && row_count > 0) {
    // Row width disagrees with the column layout: trust neither for row
    // reads, but the header itself was coherent. Mark rows unreadable.
    t->row_width = 0;
  }
  t->ok = true;
  return true;
}

const UtfColumn* utf_find_column(const UtfTable& t, const char* name) {
  for (const UtfColumn& c : t.columns)
    if (c.name == name) return &c;
  return nullptr;
}

// Byte offset of a column's value in a row (or its constant), or SIZE_MAX.
size_t utf_value_at(const UtfTable& t, const UtfColumn& c, unsigned row) {
  if (c.storage == 1) return c.const_offset;
  if (c.storage != 2 || t.row_width == 0 || row >= t.row_count)
    return static_cast<size_t>(-1);
  return t.rows_at + static_cast<size_t>(row) * t.row_width + c.row_offset;
}

bool utf_row_string(const UtfTable& t, const UtfColumn& c, unsigned row,
                    std::string* out) {
  if (c.type != 10) return false;
  size_t at = utf_value_at(t, c, row);
  unsigned off = 0;
  if (at == static_cast<size_t>(-1) || !be32(t.base, t.len, at, &off))
    return false;
  return utf_string_at(t, off, out);
}

bool utf_row_uint(const UtfTable& t, const UtfColumn& c, unsigned row,
                  unsigned* out) {
  size_t at = utf_value_at(t, c, row);
  if (at == static_cast<size_t>(-1)) return false;
  unsigned v = 0;
  switch (c.type) {
    case 0: case 1:
      if (at + 1 > t.len) return false;
      v = t.base[at];
      break;
    case 2: case 3:
      if (!be16(t.base, t.len, at, &v)) return false;
      break;
    case 4: case 5:
      if (!be32(t.base, t.len, at, &v)) return false;
      break;
    default:
      return false;
  }
  *out = v;
  return true;
}

// Data-blob column value in a row: offset+size inside the buffer.
bool utf_row_blob(const UtfTable& t, const UtfColumn& c, unsigned row,
                  size_t* blob_at, size_t* blob_len) {
  if (c.type != 11) return false;
  size_t at = utf_value_at(t, c, row);
  unsigned off = 0, size = 0;
  if (at == static_cast<size_t>(-1) || !be32(t.base, t.len, at, &off) ||
      !be32(t.base, t.len, at + 4, &size))
    return false;
  size_t start = t.data_at + off;
  if (start > t.len || size > t.len - start) return false;
  *blob_at = start;
  *blob_len = size;
  return true;
}

// ---- handle objects ----
struct CriAcb {
  unsigned magic = k_magic_acb;
  std::string path;
  unsigned long long file_size = 0;
  int cue_count = -1;  // -1 = cue table not parsed / unknown
  std::vector<std::string> cue_names;  // empty when not extracted
  std::vector<unsigned> cue_ids;       // empty when not extracted
  bool has_waveform_table = false;
  bool released = false;
};

enum class AtomSource { kNone, kCueId, kCueName, kFile, kData };

struct CriAtomPlayer {
  unsigned magic = k_magic_atom_player;
  int status = kAtomStop;
  bool paused = false;
  bool prepared = false;  // Prepare() called, waiting for Start()
  AtomSource source = AtomSource::kNone;
  CriAcb* acb = nullptr;
  unsigned cue_id = 0;
  std::string cue_name;
  std::string file_path;
  unsigned long long data_size = 0;
  bool source_invalid = false;
  std::string invalid_reason;
  double volume = 1.0;
  double pitch = 0.0;  // cents, as CRI reports it
  unsigned playback_id = 0;
  long long start_ms = 0;
  long long pause_accum_ms = 0;
  long long pause_begin_ms = 0;
  long long duration_ms = 0;
};

struct CriManaPlayer {
  unsigned magic = k_magic_mana_player;
  int status = kManaStop;
  bool paused = false;
  bool prepared = false;
  std::string file_path;
  unsigned long long file_size = 0;
  bool source_invalid = false;
  std::string invalid_reason;
  double volume = 1.0;
  long long start_ms = 0;
  long long pause_accum_ms = 0;
  long long pause_begin_ms = 0;
  long long duration_ms = 0;
};

struct CriFsBinder {
  unsigned magic = k_magic_binder;
  int status = 0;  // CRIFSBINDER_STATUS_STOP
  std::string bound_path;
  unsigned bind_id = 0;
};

std::mutex g_mu;
bool g_atom_init = false;
bool g_atom_ever_init = false;
int g_atom_refcount = 0;
bool g_mana_init = false;
bool g_mana_ever_init = false;
int g_mana_refcount = 0;
bool g_fs_init = false;
int g_fs_refcount = 0;
std::unordered_set<CriAtomPlayer*> g_atom_players;
std::unordered_set<CriManaPlayer*> g_mana_players;
std::unordered_set<CriAcb*> g_acbs;
std::unordered_set<CriFsBinder*> g_binders;
std::map<unsigned, CriAtomPlayer*> g_playbacks;
unsigned g_next_playback_id = 1;
unsigned g_next_bind_id = 1;
std::string g_acf_path;  // empty = no ACF registered

// Callers hold g_mu. A title that never calls Initialize (the Unity plugin
// initializes CRI internally, so a title replacing that DLL may not import
// the init entry at all) gets an auto-initialized library, loudly logged.
// A title that explicitly Finalized gets honest failure instead.
bool ensure_atom_init_locked() {
  if (g_atom_init) return true;
  if (g_atom_ever_init) return false;
  g_atom_init = true;
  g_atom_ever_init = true;
  g_atom_refcount = 1;
  log_line("criware: Atom auto-initialized (title never called "
           "criAtomEx_Initialize; silent shell, no ADX/HCA decode)");
  return true;
}
bool ensure_mana_init_locked() {
  if (g_mana_init) return true;
  if (g_mana_ever_init) return false;
  g_mana_init = true;
  g_mana_ever_init = true;
  g_mana_refcount = 1;
  log_line("criware: Mana auto-initialized (title never called "
           "criMana_Initialize; silent shell, no Sofdec decode)");
  return true;
}

CriAtomPlayer* as_atom_player(void* h) {
  if (!h) return nullptr;
  std::lock_guard<std::mutex> lk(g_mu);
  CriAtomPlayer* p = static_cast<CriAtomPlayer*>(h);
  return g_atom_players.count(p) && p->magic == k_magic_atom_player ? p
                                                                      : nullptr;
}
CriManaPlayer* as_mana_player(void* h) {
  if (!h) return nullptr;
  std::lock_guard<std::mutex> lk(g_mu);
  CriManaPlayer* p = static_cast<CriManaPlayer*>(h);
  return g_mana_players.count(p) && p->magic == k_magic_mana_player ? p
                                                                      : nullptr;
}
CriAcb* as_acb(void* h) {
  if (!h) return nullptr;
  std::lock_guard<std::mutex> lk(g_mu);
  CriAcb* a = static_cast<CriAcb*>(h);
  return g_acbs.count(a) && a->magic == k_magic_acb ? a : nullptr;
}
CriFsBinder* as_binder(void* h) {
  if (!h) return nullptr;
  std::lock_guard<std::mutex> lk(g_mu);
  CriFsBinder* b = static_cast<CriFsBinder*>(h);
  return g_binders.count(b) && b->magic == k_magic_binder ? b : nullptr;
}

// Registry lookups for callers already holding g_mu (as_* above lock it).
CriAcb* as_acb_locked(void* h) {
  if (!h) return nullptr;
  CriAcb* a = static_cast<CriAcb*>(h);
  return g_acbs.count(a) && a->magic == k_magic_acb ? a : nullptr;
}

long long elapsed_ms(long long start_ms, long long pause_accum_ms,
                     long long pause_begin_ms, bool paused) {
  long long end = paused ? pause_begin_ms : now_ms();
  long long e = end - start_ms - pause_accum_ms;
  return e < 0 ? 0 : e;
}

// Advance one Atom player. Caller holds g_mu.
void advance_atom_locked(CriAtomPlayer* p) {
  if (p->status != kAtomPrep && p->status != kAtomPlaying) return;
  if (p->prepared) return;  // held in PREP until Start()
  long long e = elapsed_ms(p->start_ms, p->pause_accum_ms,
                           p->pause_begin_ms, p->paused);
  if (e >= p->duration_ms) {
    p->status = kAtomPlayEnd;
  } else if (p->status == kAtomPrep && e >= k_atom_prep_ms && !p->paused) {
    p->status = kAtomPlaying;
  }
}

// Advance one Mana player. Caller holds g_mu.
void advance_mana_locked(CriManaPlayer* p) {
  if (p->status == kManaStop || p->status == kManaPlayEnd ||
      p->status == kManaError)
    return;
  if (p->prepared && p->status == kManaWaitPrep) return;
  long long e = elapsed_ms(p->start_ms, p->pause_accum_ms,
                           p->pause_begin_ms, p->paused);
  if (e >= p->duration_ms) {
    p->status = kManaPlayEnd;
  } else if (p->paused) {
    // Frozen mid-progression; resume picks up from the same elapsed time.
  } else if (e >= k_mana_prep_ms) {
    p->status = kManaPlaying;
  } else if (e >= k_mana_dechdr_ms) {
    p->status = p->prepared ? kManaWaitPrep : kManaPrep;
  } else if (p->status != kManaPrep) {
    // Start-after-Prepare enters at PREP; do not regress to DECHDR.
    p->status = kManaDecHdr;
  }
}

// Real duration from a WAV header, or -1 when not a parseable WAV.
long long wav_duration_ms(const unsigned char* buf, size_t len) {
  if (len < 44 || memcmp(buf, "RIFF", 4) != 0 ||
      memcmp(buf + 8, "WAVE", 4) != 0)
    return -1;
  auto le32 = [](const unsigned char* p) -> unsigned {
    return static_cast<unsigned>(p[0]) |
           (static_cast<unsigned>(p[1]) << 8) |
           (static_cast<unsigned>(p[2]) << 16) |
           (static_cast<unsigned>(p[3]) << 24);
  };
  unsigned byte_rate = 0;
  unsigned data_bytes = 0;
  size_t at = 12;
  while (at + 8 <= len) {
    unsigned chunk_size = le32(buf + at + 4);
    if (memcmp(buf + at, "fmt ", 4) == 0 && chunk_size >= 12 &&
        at + 8 + 12 <= len) {
      byte_rate = le32(buf + at + 8 + 8);
    } else if (memcmp(buf + at, "data", 4) == 0) {
      data_bytes = chunk_size;
      break;
    }
    at += 8 + chunk_size + (chunk_size & 1u);
  }
  if (byte_rate == 0 || data_bytes == 0) return -1;
  return static_cast<long long>(
      (static_cast<unsigned long long>(data_bytes) * 1000u) / byte_rate);
}

// Real duration from an ADX header (0x8000 magic, sample rate at +8,
// total samples at +12, both big-endian), or -1.
long long adx_duration_ms(const unsigned char* buf, size_t len) {
  if (len < 16 || buf[0] != 0x80 || buf[1] != 0x00) return -1;
  unsigned rate = 0, samples = 0;
  if (!be32(buf, len, 8, &rate) || !be32(buf, len, 12, &samples))
    return -1;
  if (rate == 0 || samples == 0) return -1;
  return static_cast<long long>(
      (static_cast<unsigned long long>(samples) * 1000u) / rate);
}

// Disclosed size-based estimate for audio we cannot decode (~128 kbit/s).
long long estimated_audio_ms(unsigned long long bytes) {
  return clamp_ll(static_cast<long long>(bytes / 16u), 300, 120000);
}
// Disclosed size-based estimate for video we cannot decode (~2 Mbit/s).
long long estimated_video_ms(unsigned long long bytes) {
  return clamp_ll(static_cast<long long>(bytes / 250u), 500, 180000);
}

// Parse an ACB image into a CriAcb (not yet registered). Returns nullptr
// with a logged reason when the image is not a coherent @UTF table.
CriAcb* parse_acb_image(const unsigned char* buf, size_t len,
                        unsigned long long file_size, const char* path) {
  UtfTable top;
  if (!parse_utf(buf, len, &top)) {
    char msg[512];
    snprintf(msg, sizeof(msg),
             "criware: LoadAcbFile('%s') failed: not a parseable @UTF ACB "
             "(%llu bytes) -> NULL",
             path, file_size);
    log_line(msg);
    return nullptr;
  }
  CriAcb* acb = new CriAcb();
  acb->path = path;
  acb->file_size = file_size;
  acb->has_waveform_table = utf_find_column(top, "WaveformTable") != nullptr;
  // Nested CueNameTable -> cue names; nested CueTable -> cue ids/count.
  const UtfColumn* names_col = utf_find_column(top, "CueNameTable");
  size_t blob_at = 0, blob_len = 0;
  if (names_col && top.row_count > 0 &&
      utf_row_blob(top, *names_col, 0, &blob_at, &blob_len)) {
    UtfTable nested;
    if (parse_utf(buf + blob_at, blob_len, &nested)) {
      acb->cue_count = static_cast<int>(nested.row_count);
      const UtfColumn* name_col = utf_find_column(nested, "CueName");
      if (!name_col) name_col = utf_find_column(nested, "Name");
      if (name_col) {
        for (unsigned r = 0; r < nested.row_count && r < 65535u; ++r) {
          std::string name;
          if (utf_row_string(nested, *name_col, r, &name) && !name.empty())
            acb->cue_names.push_back(name);
        }
      }
    }
  }
  const UtfColumn* cue_col = utf_find_column(top, "CueTable");
  if (cue_col && top.row_count > 0 &&
      utf_row_blob(top, *cue_col, 0, &blob_at, &blob_len)) {
    UtfTable nested;
    if (parse_utf(buf + blob_at, blob_len, &nested)) {
      if (acb->cue_count < 0)
        acb->cue_count = static_cast<int>(nested.row_count);
      const UtfColumn* id_col = utf_find_column(nested, "CueId");
      if (id_col) {
        for (unsigned r = 0; r < nested.row_count && r < 65535u; ++r) {
          unsigned id = 0;
          if (utf_row_uint(nested, *id_col, r, &id))
            acb->cue_ids.push_back(id);
        }
      }
    }
  }
  char msg[512];
  snprintf(msg, sizeof(msg),
           "criware: LoadAcbFile('%s') parsed @UTF ACB: %llu bytes, "
           "cues=%d names=%zu ids=%zu waveform_table=%d (silent shell: "
           "cues report status, no ADX/HCA decode)",
           path, file_size, acb->cue_count, acb->cue_names.size(),
           acb->cue_ids.size(), acb->has_waveform_table ? 1 : 0);
  log_line(msg);
  return acb;
}

void atom_set_invalid(CriAtomPlayer* p, const char* reason) {
  p->source_invalid = true;
  p->invalid_reason = reason;
}

// Validate the player's source and compute its silent duration. Caller
// holds g_mu. Returns false (player lands in ERROR) when the source is
// missing or provably invalid.
bool atom_prepare_source_locked(CriAtomPlayer* p) {
  if (p->source_invalid) return false;
  switch (p->source) {
    case AtomSource::kNone:
      atom_set_invalid(p, "no cue/file/data set");
      return false;
    case AtomSource::kCueId:
    case AtomSource::kCueName: {
      if (!p->acb || p->acb->released) {
        atom_set_invalid(p, "ACB handle released or invalid");
        return false;
      }
      if (p->source == AtomSource::kCueName &&
          !p->acb->cue_names.empty()) {
        bool found = false;
        for (const std::string& n : p->acb->cue_names)
          if (n == p->cue_name) found = true;
        if (!found) {
          atom_set_invalid(p, "cue name not in ACB cue table");
          return false;
        }
      }
      if (p->source == AtomSource::kCueId && !p->acb->cue_ids.empty()) {
        bool found = false;
        for (unsigned id : p->acb->cue_ids)
          if (id == p->cue_id) found = true;
        if (!found) {
          atom_set_invalid(p, "cue id not in ACB cue table");
          return false;
        }
      }
      p->duration_ms = k_cue_nominal_ms;
      return true;
    }
    case AtomSource::kFile: {
      std::vector<unsigned char> head;
      unsigned long long size = 0;
      if (!read_guest_file(p->file_path.c_str(), 65536, &head, &size)) {
        atom_set_invalid(p, "audio file not found");
        return false;
      }
      long long real = wav_duration_ms(head.data(), head.size());
      if (real < 0) real = adx_duration_ms(head.data(), head.size());
      p->duration_ms = real > 0 ? clamp_ll(real, 50, 3600000)
                                : estimated_audio_ms(size);
      return true;
    }
    case AtomSource::kData:
      if (p->data_size == 0) {
        atom_set_invalid(p, "zero-size data");
        return false;
      }
      p->duration_ms = estimated_audio_ms(p->data_size);
      return true;
  }
  return false;
}

// Setting a source while PREP/PLAYING is documented as not allowed; the
// current playback keeps running and the new source is ignored, loudly.
bool atom_can_set_source(CriAtomPlayer* p, const char* what) {
  std::lock_guard<std::mutex> lk(g_mu);
  advance_atom_locked(p);
  if (p->status == kAtomPrep || p->status == kAtomPlaying) {
    char msg[256];
    snprintf(msg, sizeof(msg),
             "criware: %s ignored while player is %s (stop it first)",
             what, p->status == kAtomPrep ? "PREP" : "PLAYING");
    log_line(msg);
    return false;
  }
  return true;
}

// Shared Start/Prepare body. Caller does not hold g_mu.
unsigned atom_start(void* player, bool prepare_only) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return 0;
  std::lock_guard<std::mutex> lk(g_mu);
  advance_atom_locked(p);
  if (p->prepared && !prepare_only) {
    // Start after Prepare: release the held PREP into playback.
    p->prepared = false;
    p->start_ms = now_ms();
    p->pause_accum_ms = 0;
    p->paused = false;
    return p->playback_id;
  }
  if (p->status == kAtomPrep || p->status == kAtomPlaying) {
    log_line("criware: criAtomExPlayer_Start ignored while already "
             "PREP/PLAYING");
    return p->playback_id;
  }
  if (!atom_prepare_source_locked(p)) {
    p->status = kAtomError;
    p->prepared = false;
    char msg[512];
    snprintf(msg, sizeof(msg),
             "criware: criAtomExPlayer_Start failed: %s -> STATUS_ERROR, "
             "invalid playback id",
             p->invalid_reason.c_str());
    log_line(msg);
    return 0;
  }
  p->playback_id = g_next_playback_id++;
  if (g_next_playback_id == 0) g_next_playback_id = 1;
  g_playbacks[p->playback_id] = p;
  p->status = kAtomPrep;
  p->prepared = prepare_only;
  p->paused = false;
  p->start_ms = now_ms();
  p->pause_accum_ms = 0;
  p->pause_begin_ms = 0;
  return p->playback_id;
}
CriAtomPlayer* playback_player_locked(unsigned id) {
  auto it = g_playbacks.find(id);
  if (it == g_playbacks.end()) return nullptr;
  CriAtomPlayer* p = it->second;
  if (!g_atom_players.count(p) || p->playback_id != id) return nullptr;
  return p;
}
// Validate the movie file: must exist and carry a Sofdec container magic
// (USM starts with a CRID chunk; raw Sofdec streams carry @SFV/@SFA).
// Caller holds g_mu.
bool mana_prepare_source_locked(CriManaPlayer* p) {
  if (p->source_invalid) return false;
  if (p->file_path.empty()) {
    p->source_invalid = true;
    p->invalid_reason = "no file set";
    return false;
  }
  std::vector<unsigned char> head;
  unsigned long long size = 0;
  if (!read_guest_file(p->file_path.c_str(), 64, &head, &size)) {
    p->source_invalid = true;
    p->invalid_reason = "movie file not found";
    return false;
  }
  bool magic_ok = head.size() >= 4u &&
                  (memcmp(head.data(), "CRID", 4) == 0 ||
                   memcmp(head.data(), "@SFV", 4) == 0 ||
                   memcmp(head.data(), "@SFA", 4) == 0);
  if (!magic_ok) {
    p->source_invalid = true;
    p->invalid_reason = "not a Sofdec/USM container (bad magic)";
    return false;
  }
  p->file_size = size;
  p->duration_ms = estimated_video_ms(size);
  return true;
}
void mana_start(void* player, bool prepare_only) {
  CriManaPlayer* p = as_mana_player(player);
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_mu);
  advance_mana_locked(p);
  if (p->prepared && !prepare_only &&
      (p->status == kManaWaitPrep || p->status == kManaPrep ||
       p->status == kManaDecHdr)) {
    p->prepared = false;
    p->start_ms = now_ms();
    p->pause_accum_ms = 0;
    p->paused = false;
    p->status = kManaPrep;
    return;
  }
  if (p->status != kManaStop && p->status != kManaPlayEnd &&
      p->status != kManaError) {
    log_line("criware: criManaPlayer_Start ignored while already playing");
    return;
  }
  if (!mana_prepare_source_locked(p)) {
    p->status = kManaError;
    p->prepared = false;
    char msg[512];
    snprintf(msg, sizeof(msg),
             "criware: criManaPlayer_Start('%s') failed: %s -> "
             "STATUS_ERROR",
             p->file_path.c_str(), p->invalid_reason.c_str());
    log_line(msg);
    return;
  }
  p->status = kManaDecHdr;
  p->prepared = prepare_only;
  p->paused = false;
  p->start_ms = now_ms();
  p->pause_accum_ms = 0;
  p->pause_begin_ms = 0;
  char msg[512];
  snprintf(msg, sizeof(msg),
           "criware: criManaPlayer_Start('%s') %llu bytes, silent/black "
           "for estimated %lld ms then PLAYEND (no Sofdec decode)",
           p->file_path.c_str(), p->file_size, p->duration_ms);
  log_line(msg);
}
}  // namespace

extern "C" {

// ---- CriAtomEx library lifecycle ----
// Real signature: CriBool criAtomEx_Initialize(config, work, work_size).
// CRI_TRUE (1) on success -- returning 0 here (the old stub) reads as
// CRI_FALSE, i.e. initialization failure, to a real caller.
int TRT_GUEST_ABI cri_criAtomEx_Initialize(const void* /*config*/,
                                           void* /*work*/,
                                           int /*work_size*/) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_atom_init) {
    ++g_atom_refcount;
    return 1;
  }
  g_atom_init = true;
  g_atom_ever_init = true;
  g_atom_refcount = 1;
  log_line("criware: criAtomEx_Initialize -> CRI_TRUE (honest shell: real "
           "handles/status, silent playback, no ADX/HCA decode)");
  return 1;
}
void TRT_GUEST_ABI cri_criAtomEx_Finalize(void) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_atom_init) return;
  if (--g_atom_refcount > 0) return;
  g_atom_init = false;
  for (CriAtomPlayer* p : g_atom_players) {
    p->status = kAtomStop;
    p->prepared = false;
  }
  log_line("criware: criAtomEx_Finalize (live players stopped)");
}
int TRT_GUEST_ABI cri_criAtomEx_IsInitialized(void) {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_atom_init ? 1 : 0;
}
void TRT_GUEST_ABI cri_criAtomEx_ExecuteMain(void) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (CriAtomPlayer* p : g_atom_players) advance_atom_locked(p);
}
void TRT_GUEST_ABI cri_criAtomEx_UpdateAll(void) {
  cri_criAtomEx_ExecuteMain();
}

// Legacy invented spellings, kept as aliases with honest returns.
int TRT_GUEST_ABI cri_CriAtom_Initialize(const void* config) {
  return cri_criAtomEx_Initialize(config, nullptr, 0);
}
int TRT_GUEST_ABI cri_CriAtom_Finalize(void) {
  cri_criAtomEx_Finalize();
  return 0;
}
int TRT_GUEST_ABI cri_CriAtom_ExecuteMain(void) {
  cri_criAtomEx_ExecuteMain();
  return 0;
}

// ---- ACF registration ----
// Real: CriBool criAtomEx_RegisterAcfFile(binder, path, work, work_size).
// An ACF is an @UTF table; a missing or non-@UTF file is CRI_FALSE.
int TRT_GUEST_ABI cri_criAtomEx_RegisterAcfFile(void* /*binder*/,
                                                const char* path,
                                                void* /*work*/,
                                                int /*work_size*/) {
  if (!path || !path[0]) return 0;
  std::vector<unsigned char> head;
  unsigned long long size = 0;
  if (!read_guest_file(path, 65536, &head, &size)) {
    char msg[512];
    snprintf(msg, sizeof(msg),
             "criware: RegisterAcfFile('%s') failed: file not found -> "
             "CRI_FALSE",
             path);
    log_line(msg);
    return 0;
  }
  UtfTable top;
  if (!parse_utf(head.data(), head.size(), &top)) {
    char msg[512];
    snprintf(msg, sizeof(msg),
             "criware: RegisterAcfFile('%s') failed: not a parseable @UTF "
             "ACF -> CRI_FALSE",
             path);
    log_line(msg);
    return 0;
  }
  std::lock_guard<std::mutex> lk(g_mu);
  if (!ensure_atom_init_locked()) return 0;
  g_acf_path = path;
  char msg[512];
  snprintf(msg, sizeof(msg),
           "criware: RegisterAcfFile('%s') parsed @UTF ACF (%llu bytes) "
           "-> CRI_TRUE",
           path, size);
  log_line(msg);
  return 1;
}
int TRT_GUEST_ABI cri_criAtomEx_RegisterAcfData(const void* buffer,
                                                int size) {
  if (!buffer || size < 32) return 0;
  UtfTable top;
  if (!parse_utf(static_cast<const unsigned char*>(buffer),
                 static_cast<size_t>(size), &top))
    return 0;
  std::lock_guard<std::mutex> lk(g_mu);
  if (!ensure_atom_init_locked()) return 0;
  g_acf_path = "(memory)";
  return 1;
}
void TRT_GUEST_ABI cri_criAtomEx_UnregisterAcf(void) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_acf_path.clear();
}

// ---- CriAtomExPlayer ----
void* TRT_GUEST_ABI cri_criAtomExPlayer_Create(const void* /*config*/,
                                               void* /*work*/,
                                               int /*work_size*/) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!ensure_atom_init_locked()) {
    log_line("criware: criAtomExPlayer_Create after Finalize -> NULL");
    return nullptr;
  }
  CriAtomPlayer* p = new CriAtomPlayer();
  g_atom_players.insert(p);
  return p;
}
void TRT_GUEST_ABI cri_criAtomExPlayer_Destroy(void* player) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) {
    if (player)
      log_line("criware: criAtomExPlayer_Destroy on invalid/double handle "
               "(ignored)");
    return;
  }
  std::lock_guard<std::mutex> lk(g_mu);
  g_atom_players.erase(p);
  if (p->playback_id) g_playbacks.erase(p->playback_id);
  p->magic = 0;
  delete p;
}

void TRT_GUEST_ABI cri_criAtomExPlayer_SetCueId(void* player, void* acb_hn,
                                                unsigned cue_id) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return;
  if (!atom_can_set_source(p, "criAtomExPlayer_SetCueId")) return;
  std::lock_guard<std::mutex> lk(g_mu);
  p->source = AtomSource::kCueId;
  p->acb = as_acb_locked(acb_hn);
  p->cue_id = cue_id;
  p->source_invalid = false;
  p->invalid_reason.clear();
  if (!p->acb) atom_set_invalid(p, "SetCueId with invalid ACB handle");
}
void TRT_GUEST_ABI cri_criAtomExPlayer_SetCueName(void* player, void* acb_hn,
                                                  const char* name) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return;
  if (!atom_can_set_source(p, "criAtomExPlayer_SetCueName")) return;
  std::lock_guard<std::mutex> lk(g_mu);
  p->source = AtomSource::kCueName;
  p->acb = as_acb_locked(acb_hn);
  p->cue_name = name ? name : "";
  p->source_invalid = false;
  p->invalid_reason.clear();
  if (!p->acb)
    atom_set_invalid(p, "SetCueName with invalid ACB handle");
  else if (p->cue_name.empty())
    atom_set_invalid(p, "SetCueName with empty cue name");
}
void TRT_GUEST_ABI cri_criAtomExPlayer_SetFile(void* player,
                                               void* /*binder*/,
                                               const char* path) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return;
  if (!atom_can_set_source(p, "criAtomExPlayer_SetFile")) return;
  std::lock_guard<std::mutex> lk(g_mu);
  p->source = AtomSource::kFile;
  p->file_path = path ? path : "";
  p->source_invalid = false;
  p->invalid_reason.clear();
  if (p->file_path.empty())
    atom_set_invalid(p, "SetFile with empty path");
}
void TRT_GUEST_ABI cri_criAtomExPlayer_SetData(void* player,
                                               const void* buffer,
                                               int size) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return;
  if (!atom_can_set_source(p, "criAtomExPlayer_SetData")) return;
  std::lock_guard<std::mutex> lk(g_mu);
  p->source = AtomSource::kData;
  p->data_size = size > 0 ? static_cast<unsigned long long>(size) : 0;
  p->source_invalid = false;
  p->invalid_reason.clear();
  if (!buffer || size <= 0)
    atom_set_invalid(p, "SetData with null/empty buffer");
}

// Real: CriAtomExPlaybackId criAtomExPlayer_Start(player); 0 = invalid.
unsigned TRT_GUEST_ABI cri_criAtomExPlayer_Start(void* player) {
  return atom_start(player, false);
}
unsigned TRT_GUEST_ABI cri_criAtomExPlayer_Prepare(void* player) {
  return atom_start(player, true);
}
void TRT_GUEST_ABI cri_criAtomExPlayer_Stop(void* player) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_mu);
  p->status = kAtomStop;
  p->prepared = false;
  p->paused = false;
}
void TRT_GUEST_ABI cri_criAtomExPlayer_Pause(void* player, int sw) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_mu);
  advance_atom_locked(p);
  if (sw && !p->paused &&
      (p->status == kAtomPrep || p->status == kAtomPlaying)) {
    p->paused = true;
    p->pause_begin_ms = now_ms();
  } else if (!sw && p->paused) {
    p->pause_accum_ms += now_ms() - p->pause_begin_ms;
    p->paused = false;
  }
}
int TRT_GUEST_ABI cri_criAtomExPlayer_IsPaused(void* player) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return 0;
  std::lock_guard<std::mutex> lk(g_mu);
  return p->paused ? 1 : 0;
}
int TRT_GUEST_ABI cri_criAtomExPlayer_GetStatus(void* player) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return kAtomError;
  std::lock_guard<std::mutex> lk(g_mu);
  advance_atom_locked(p);
  return p->status;
}
void TRT_GUEST_ABI cri_criAtomExPlayer_Update(void* player) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_mu);
  advance_atom_locked(p);
}
void TRT_GUEST_ABI cri_criAtomExPlayer_UpdateAll(void) {
  cri_criAtomEx_ExecuteMain();
}
void TRT_GUEST_ABI cri_criAtomExPlayer_SetVolume(void* player, float vol) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_mu);
  p->volume = vol < 0.0f ? 0.0 : static_cast<double>(vol);
}
float TRT_GUEST_ABI cri_criAtomExPlayer_GetVolume(void* player) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return 0.0f;
  std::lock_guard<std::mutex> lk(g_mu);
  return static_cast<float>(p->volume);
}
void TRT_GUEST_ABI cri_criAtomExPlayer_SetPitch(void* player, float pitch) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_mu);
  p->pitch = static_cast<double>(pitch);
}
// Playback time in ms; -1 once the voice is gone (documented behavior
// for the playback-id form; the player form mirrors it).
long long TRT_GUEST_ABI cri_criAtomExPlayer_GetTime(void* player) {
  CriAtomPlayer* p = as_atom_player(player);
  if (!p) return -1;
  std::lock_guard<std::mutex> lk(g_mu);
  advance_atom_locked(p);
  if (p->status != kAtomPrep && p->status != kAtomPlaying) return -1;
  return elapsed_ms(p->start_ms, p->pause_accum_ms, p->pause_begin_ms,
                    p->paused);
}

// ---- CriAtomExPlayback (per-voice id returned by Start) ----
int TRT_GUEST_ABI cri_criAtomExPlayback_GetStatus(unsigned id) {
  std::lock_guard<std::mutex> lk(g_mu);
  CriAtomPlayer* p = playback_player_locked(id);
  if (!p) return kPlaybackRemoved;
  advance_atom_locked(p);
  if (p->status == kAtomPrep) return kPlaybackPrep;
  if (p->status == kAtomPlaying) return kPlaybackPlaying;
  return kPlaybackRemoved;
}
void TRT_GUEST_ABI cri_criAtomExPlayback_Stop(unsigned id) {
  std::lock_guard<std::mutex> lk(g_mu);
  CriAtomPlayer* p = playback_player_locked(id);
  if (!p) return;
  p->status = kAtomStop;
  p->prepared = false;
  p->paused = false;
}
void TRT_GUEST_ABI cri_criAtomExPlayback_Pause(unsigned id, int sw) {
  void* player = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    CriAtomPlayer* p = playback_player_locked(id);
    if (p) player = p;
  }
  if (player) cri_criAtomExPlayer_Pause(player, sw);
}
int TRT_GUEST_ABI cri_criAtomExPlayback_IsPaused(unsigned id) {
  std::lock_guard<std::mutex> lk(g_mu);
  CriAtomPlayer* p = playback_player_locked(id);
  return p && p->paused ? 1 : 0;
}
long long TRT_GUEST_ABI cri_criAtomExPlayback_GetTime(unsigned id) {
  std::lock_guard<std::mutex> lk(g_mu);
  CriAtomPlayer* p = playback_player_locked(id);
  if (!p) return -1;
  advance_atom_locked(p);
  if (p->status != kAtomPrep && p->status != kAtomPlaying) return -1;
  return elapsed_ms(p->start_ms, p->pause_accum_ms, p->pause_begin_ms,
                    p->paused);
}
void TRT_GUEST_ABI cri_criAtomExPlayback_SetVolume(unsigned id, float vol) {
  std::lock_guard<std::mutex> lk(g_mu);
  CriAtomPlayer* p = playback_player_locked(id);
  if (p) p->volume = vol < 0.0f ? 0.0 : static_cast<double>(vol);
}

// ---- CriAtomExAcb ----
// Real: CriAtomExAcbHn criAtomExAcb_LoadAcbFile(acb_binder, acb_path,
// awb_binder, awb_path, work, work_size); NULL on failure.
void* TRT_GUEST_ABI cri_criAtomExAcb_LoadAcbFile(void* /*acb_binder*/,
                                                 const char* acb_path,
                                                 void* /*awb_binder*/,
                                                 const char* awb_path,
                                                 void* /*work*/,
                                                 int /*work_size*/) {
  if (!acb_path || !acb_path[0]) {
    log_line("criware: LoadAcbFile with empty path -> NULL");
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!ensure_atom_init_locked()) {
      log_line("criware: LoadAcbFile after Finalize -> NULL");
      return nullptr;
    }
  }
  std::vector<unsigned char> image;
  unsigned long long size = 0;
  // ACB cue tables live inside the file; read up to 64 MiB so nested
  // tables parse. Larger banks still validate by header.
  if (!read_guest_file(acb_path, 64u << 20, &image, &size)) {
    char msg[512];
    snprintf(msg, sizeof(msg),
             "criware: LoadAcbFile('%s') failed: file not found -> NULL",
             acb_path);
    log_line(msg);
    return nullptr;
  }
  if (awb_path && awb_path[0]) {
    std::vector<unsigned char> awb_head;
    unsigned long long awb_size = 0;
    if (!read_guest_file(awb_path, 64, &awb_head, &awb_size) ||
        awb_head.size() < 4u || memcmp(awb_head.data(), "AFS2", 4) != 0) {
      char msg[512];
      snprintf(msg, sizeof(msg),
               "criware: LoadAcbFile('%s') failed: named AWB '%s' missing "
               "or not AFS2 -> NULL",
               acb_path, awb_path);
      log_line(msg);
      return nullptr;
    }
  }
  CriAcb* acb = parse_acb_image(image.data(), image.size(), size, acb_path);
  if (!acb) return nullptr;
  std::lock_guard<std::mutex> lk(g_mu);
  g_acbs.insert(acb);
  return acb;
}
void* TRT_GUEST_ABI cri_criAtomExAcb_LoadAcbData(const void* buffer,
                                                 int size,
                                                 const void* /*awb_buffer*/,
                                                 int /*awb_size*/,
                                                 void* /*work*/,
                                                 int /*work_size*/) {
  if (!buffer || size < 32) return nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!ensure_atom_init_locked()) return nullptr;
  }
  CriAcb* acb = parse_acb_image(
      static_cast<const unsigned char*>(buffer),
      static_cast<size_t>(size), static_cast<unsigned long long>(size),
      "(memory)");
  if (!acb) return nullptr;
  std::lock_guard<std::mutex> lk(g_mu);
  g_acbs.insert(acb);
  return acb;
}
void TRT_GUEST_ABI cri_criAtomExAcb_Release(void* acb_hn) {
  CriAcb* acb = as_acb(acb_hn);
  if (!acb) {
    if (acb_hn)
      log_line("criware: criAtomExAcb_Release on invalid/double handle "
               "(ignored)");
    return;
  }
  std::lock_guard<std::mutex> lk(g_mu);
  g_acbs.erase(acb);
  acb->released = true;
  acb->magic = 0;
  // Players still pointing at this ACB keep a dangling pointer value but
  // never dereference it without the registry check in as_acb... except
  // atom_prepare_source_locked, which reads acb->released. Keep the
  // object alive (leaked, marked released) rather than freeing memory a
  // live player may still reference; ACB count per title is small.
}
int TRT_GUEST_ABI cri_criAtomExAcb_GetNumCues(void* acb_hn) {
  CriAcb* acb = as_acb(acb_hn);
  if (!acb) return 0;
  std::lock_guard<std::mutex> lk(g_mu);
  return acb->cue_count > 0 ? acb->cue_count : 0;
}

// ---- CriMana (Sofdec video) ----
int TRT_GUEST_ABI cri_criMana_Initialize(const void* /*config*/,
                                         void* /*work*/,
                                         int /*work_size*/) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_mana_init) {
    ++g_mana_refcount;
    return 1;
  }
  g_mana_init = true;
  g_mana_ever_init = true;
  g_mana_refcount = 1;
  log_line("criware: criMana_Initialize -> CRI_TRUE (honest shell: real "
           "handles/status, black frames, no Sofdec decode)");
  return 1;
}
void TRT_GUEST_ABI cri_criMana_Finalize(void) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_mana_init) return;
  if (--g_mana_refcount > 0) return;
  g_mana_init = false;
  for (CriManaPlayer* p : g_mana_players) {
    p->status = kManaStop;
    p->prepared = false;
  }
  log_line("criware: criMana_Finalize (live players stopped)");
}
int TRT_GUEST_ABI cri_criMana_IsInitialized(void) {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_mana_init ? 1 : 0;
}
void TRT_GUEST_ABI cri_criMana_ExecuteMain(void) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (CriManaPlayer* p : g_mana_players) advance_mana_locked(p);
}
int TRT_GUEST_ABI cri_CriMana_Initialize(const void* config) {
  return cri_criMana_Initialize(config, nullptr, 0);
}
int TRT_GUEST_ABI cri_CriMana_Finalize(void) {
  cri_criMana_Finalize();
  return 0;
}

void* TRT_GUEST_ABI cri_criManaPlayer_Create(const void* /*config*/,
                                             void* /*work*/,
                                             int /*work_size*/) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!ensure_mana_init_locked()) {
    log_line("criware: criManaPlayer_Create after Finalize -> NULL");
    return nullptr;
  }
  CriManaPlayer* p = new CriManaPlayer();
  g_mana_players.insert(p);
  return p;
}
void TRT_GUEST_ABI cri_criManaPlayer_Destroy(void* player) {
  CriManaPlayer* p = as_mana_player(player);
  if (!p) {
    if (player)
      log_line("criware: criManaPlayer_Destroy on invalid/double handle "
               "(ignored)");
    return;
  }
  std::lock_guard<std::mutex> lk(g_mu);
  g_mana_players.erase(p);
  p->magic = 0;
  delete p;
}
// Real: void criManaPlayer_SetFile(player, binder, path). The file is
// validated at Start/Prepare, where failure surfaces as STATUS_ERROR --
// the documented error channel for this void function.
void TRT_GUEST_ABI cri_criManaPlayer_SetFile(void* player,
                                             void* /*binder*/,
                                             const char* path) {
  CriManaPlayer* p = as_mana_player(player);
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_mu);
  advance_mana_locked(p);
  if (p->status != kManaStop && p->status != kManaPlayEnd &&
      p->status != kManaError) {
    log_line("criware: criManaPlayer_SetFile ignored while playing "
             "(stop it first)");
    return;
  }
  p->file_path = path ? path : "";
  p->source_invalid = false;
  p->invalid_reason.clear();
  if (p->file_path.empty()) {
    p->source_invalid = true;
    p->invalid_reason = "SetFile with empty path";
  }
  p->status = kManaStop;
}
void TRT_GUEST_ABI cri_criManaPlayer_Start(void* player) {
  mana_start(player, false);
}
void TRT_GUEST_ABI cri_criManaPlayer_Prepare(void* player) {
  mana_start(player, true);
}
void TRT_GUEST_ABI cri_criManaPlayer_Stop(void* player) {
  CriManaPlayer* p = as_mana_player(player);
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_mu);
  p->status = kManaStop;
  p->prepared = false;
  p->paused = false;
}
void TRT_GUEST_ABI cri_criManaPlayer_Pause(void* player, int sw) {
  CriManaPlayer* p = as_mana_player(player);
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_mu);
  advance_mana_locked(p);
  if (sw && !p->paused && p->status != kManaStop &&
      p->status != kManaPlayEnd && p->status != kManaError) {
    p->paused = true;
    p->pause_begin_ms = now_ms();
  } else if (!sw && p->paused) {
    p->pause_accum_ms += now_ms() - p->pause_begin_ms;
    p->paused = false;
  }
}
int TRT_GUEST_ABI cri_criManaPlayer_IsPaused(void* player) {
  CriManaPlayer* p = as_mana_player(player);
  if (!p) return 0;
  std::lock_guard<std::mutex> lk(g_mu);
  return p->paused ? 1 : 0;
}
int TRT_GUEST_ABI cri_criManaPlayer_GetStatus(void* player) {
  CriManaPlayer* p = as_mana_player(player);
  if (!p) return kManaError;
  std::lock_guard<std::mutex> lk(g_mu);
  advance_mana_locked(p);
  return p->status;
}
void TRT_GUEST_ABI cri_criManaPlayer_Update(void* player) {
  CriManaPlayer* p = as_mana_player(player);
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_mu);
  advance_mana_locked(p);
}
void TRT_GUEST_ABI cri_criManaPlayer_ExecuteMain(void* player) {
  cri_criManaPlayer_Update(player);
}
long long TRT_GUEST_ABI cri_criManaPlayer_GetTime(void* player) {
  CriManaPlayer* p = as_mana_player(player);
  if (!p) return -1;
  std::lock_guard<std::mutex> lk(g_mu);
  advance_mana_locked(p);
  if (p->status == kManaStop || p->status == kManaPlayEnd ||
      p->status == kManaError)
    return -1;
  return elapsed_ms(p->start_ms, p->pause_accum_ms, p->pause_begin_ms,
                    p->paused);
}
void TRT_GUEST_ABI cri_criManaPlayer_SetVolume(void* player, float vol) {
  CriManaPlayer* p = as_mana_player(player);
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_mu);
  p->volume = vol < 0.0f ? 0.0 : static_cast<double>(vol);
}

// ---- CriFs (minimal honest binder lifecycle) ----
// Real spellings are criFs_* (the old CriFs_* aliases stay registered).
// CriError returns: 0 = CRIERR_OK, nonzero = failure. Binder status
// values follow CRIFSBINDER_STATUS_* (STOP=0, ANALYZE=1, COMPLETE=2,
// UNBIND=3, REMOVED=4, INVALID=5, ERROR=6) as remembered from the native
// headers; binding is synchronous here, so a bound file reports COMPLETE
// and a missing file reports ERROR with a nonzero CriError -- never a
// fake COMPLETE for a file that is not there.
void TRT_GUEST_ABI cri_criFs_Initialize(const void* /*config*/,
                                        void* /*work*/,
                                        int /*work_size*/) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_fs_init) {
    ++g_fs_refcount;
    return;
  }
  g_fs_init = true;
  g_fs_refcount = 1;
  log_line("criware: criFs_Initialize (honest shell)");
}
void TRT_GUEST_ABI cri_criFs_Finalize(void) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_fs_init) return;
  if (--g_fs_refcount > 0) return;
  g_fs_init = false;
}
void TRT_GUEST_ABI cri_criFs_ExecuteMain(void) {}
int TRT_GUEST_ABI cri_CriFs_Initialize(const void* config) {
  cri_criFs_Initialize(config, nullptr, 0);
  return 0;
}
int TRT_GUEST_ABI cri_CriFs_Finalize(void) {
  cri_criFs_Finalize();
  return 0;
}
void* TRT_GUEST_ABI cri_criFsBinder_Create(const void* /*config*/,
                                           void* /*work*/,
                                           int /*work_size*/) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_fs_init) {
    // Same auto-init bargain as Atom/Mana, logged.
    g_fs_init = true;
    g_fs_refcount = 1;
    log_line("criware: CriFs auto-initialized on binder create (title "
             "never called criFs_Initialize)");
  }
  CriFsBinder* b = new CriFsBinder();
  g_binders.insert(b);
  return b;
}
void TRT_GUEST_ABI cri_criFsBinder_Destroy(void* binder) {
  CriFsBinder* b = as_binder(binder);
  if (!b) return;
  std::lock_guard<std::mutex> lk(g_mu);
  g_binders.erase(b);
  b->magic = 0;
  delete b;
}
// Real: CriError criFsBinder_BindFile(binder, src_binder, path, work,
// work_size, &bind_id).
int TRT_GUEST_ABI cri_criFsBinder_BindFile(void* binder,
                                           void* /*src_binder*/,
                                           const char* path,
                                           void* /*work*/,
                                           int /*work_size*/,
                                           unsigned* bind_id_out) {
  CriFsBinder* b = as_binder(binder);
  if (!b || !path || !path[0]) return 1;
  unsigned long long size = 0;
  bool exists = guest_file_exists(path, &size);
  std::lock_guard<std::mutex> lk(g_mu);
  if (!exists) {
    b->status = 6;  // ERROR
    char msg[512];
    snprintf(msg, sizeof(msg),
             "criware: criFsBinder_BindFile('%s') failed: file not found "
             "-> CriError, binder STATUS_ERROR",
             path);
    log_line(msg);
    return 1;
  }
  b->bound_path = path;
  b->bind_id = g_next_bind_id++;
  b->status = 2;  // COMPLETE (synchronous bind of a real file)
  if (bind_id_out) *bind_id_out = b->bind_id;
  return 0;
}
int TRT_GUEST_ABI cri_criFsBinder_GetStatus(void* binder, int* status_out) {
  CriFsBinder* b = as_binder(binder);
  if (!b || !status_out) return 1;
  std::lock_guard<std::mutex> lk(g_mu);
  *status_out = b->status;
  return 0;
}
int TRT_GUEST_ABI cri_criFsBinder_Unbind(void* binder, unsigned bind_id) {
  CriFsBinder* b = as_binder(binder);
  if (!b) return 1;
  std::lock_guard<std::mutex> lk(g_mu);
  if (bind_id != 0 && bind_id != b->bind_id) return 1;
  b->bound_path.clear();
  b->bind_id = 0;
  b->status = 0;  // STOP
  return 0;
}

}  // extern "C"

extern "C" int trt_bridge_register_criware(void) {
  static const trt_named_fn k_fns[] = {
      // CriAtomEx library + legacy aliases
      {"criAtomEx_Initialize", (void*)&cri_criAtomEx_Initialize},
      {"criAtomEx_Finalize", (void*)&cri_criAtomEx_Finalize},
      {"criAtomEx_IsInitialized", (void*)&cri_criAtomEx_IsInitialized},
      {"criAtomEx_ExecuteMain", (void*)&cri_criAtomEx_ExecuteMain},
      {"criAtomEx_UpdateAll", (void*)&cri_criAtomEx_UpdateAll},
      {"CriAtom_Initialize", (void*)&cri_CriAtom_Initialize},
      {"CriAtom_Finalize", (void*)&cri_CriAtom_Finalize},
      {"CriAtom_ExecuteMain", (void*)&cri_CriAtom_ExecuteMain},
      {"criAtomEx_RegisterAcfFile", (void*)&cri_criAtomEx_RegisterAcfFile},
      {"criAtomEx_RegisterAcfData", (void*)&cri_criAtomEx_RegisterAcfData},
      {"criAtomEx_UnregisterAcf", (void*)&cri_criAtomEx_UnregisterAcf},
      // CriAtomExPlayer
      {"criAtomExPlayer_Create", (void*)&cri_criAtomExPlayer_Create},
      {"criAtomExPlayer_Destroy", (void*)&cri_criAtomExPlayer_Destroy},
      {"criAtomExPlayer_SetCueId", (void*)&cri_criAtomExPlayer_SetCueId},
      {"criAtomExPlayer_SetCueName", (void*)&cri_criAtomExPlayer_SetCueName},
      {"criAtomExPlayer_SetFile", (void*)&cri_criAtomExPlayer_SetFile},
      {"criAtomExPlayer_SetData", (void*)&cri_criAtomExPlayer_SetData},
      {"criAtomExPlayer_Start", (void*)&cri_criAtomExPlayer_Start},
      {"criAtomExPlayer_Prepare", (void*)&cri_criAtomExPlayer_Prepare},
      {"criAtomExPlayer_Stop", (void*)&cri_criAtomExPlayer_Stop},
      {"criAtomExPlayer_Pause", (void*)&cri_criAtomExPlayer_Pause},
      {"criAtomExPlayer_IsPaused", (void*)&cri_criAtomExPlayer_IsPaused},
      {"criAtomExPlayer_GetStatus", (void*)&cri_criAtomExPlayer_GetStatus},
      {"criAtomExPlayer_Update", (void*)&cri_criAtomExPlayer_Update},
      {"criAtomExPlayer_UpdateAll", (void*)&cri_criAtomExPlayer_UpdateAll},
      {"criAtomExPlayer_SetVolume", (void*)&cri_criAtomExPlayer_SetVolume},
      {"criAtomExPlayer_GetVolume", (void*)&cri_criAtomExPlayer_GetVolume},
      {"criAtomExPlayer_SetPitch", (void*)&cri_criAtomExPlayer_SetPitch},
      {"criAtomExPlayer_GetTime", (void*)&cri_criAtomExPlayer_GetTime},
      // CriAtomExPlayback
      {"criAtomExPlayback_GetStatus", (void*)&cri_criAtomExPlayback_GetStatus},
      {"criAtomExPlayback_Stop", (void*)&cri_criAtomExPlayback_Stop},
      {"criAtomExPlayback_Pause", (void*)&cri_criAtomExPlayback_Pause},
      {"criAtomExPlayback_IsPaused", (void*)&cri_criAtomExPlayback_IsPaused},
      {"criAtomExPlayback_GetTime", (void*)&cri_criAtomExPlayback_GetTime},
      {"criAtomExPlayback_SetVolume", (void*)&cri_criAtomExPlayback_SetVolume},
      // CriAtomExAcb
      {"criAtomExAcb_LoadAcbFile", (void*)&cri_criAtomExAcb_LoadAcbFile},
      {"criAtomExAcb_LoadAcbData", (void*)&cri_criAtomExAcb_LoadAcbData},
      {"criAtomExAcb_Release", (void*)&cri_criAtomExAcb_Release},
      {"criAtomExAcb_GetNumCues", (void*)&cri_criAtomExAcb_GetNumCues},
      // CriMana library + legacy aliases
      {"criMana_Initialize", (void*)&cri_criMana_Initialize},
      {"criMana_Finalize", (void*)&cri_criMana_Finalize},
      {"criMana_IsInitialized", (void*)&cri_criMana_IsInitialized},
      {"criMana_ExecuteMain", (void*)&cri_criMana_ExecuteMain},
      {"CriMana_Initialize", (void*)&cri_CriMana_Initialize},
      {"CriMana_Finalize", (void*)&cri_CriMana_Finalize},
      // CriManaPlayer
      {"criManaPlayer_Create", (void*)&cri_criManaPlayer_Create},
      {"criManaPlayer_Destroy", (void*)&cri_criManaPlayer_Destroy},
      {"criManaPlayer_SetFile", (void*)&cri_criManaPlayer_SetFile},
      {"criManaPlayer_Start", (void*)&cri_criManaPlayer_Start},
      {"criManaPlayer_Prepare", (void*)&cri_criManaPlayer_Prepare},
      {"criManaPlayer_Stop", (void*)&cri_criManaPlayer_Stop},
      {"criManaPlayer_Pause", (void*)&cri_criManaPlayer_Pause},
      {"criManaPlayer_IsPaused", (void*)&cri_criManaPlayer_IsPaused},
      {"criManaPlayer_GetStatus", (void*)&cri_criManaPlayer_GetStatus},
      {"criManaPlayer_Update", (void*)&cri_criManaPlayer_Update},
      {"criManaPlayer_ExecuteMain", (void*)&cri_criManaPlayer_ExecuteMain},
      {"criManaPlayer_GetTime", (void*)&cri_criManaPlayer_GetTime},
      {"criManaPlayer_SetVolume", (void*)&cri_criManaPlayer_SetVolume},
      // CriFs + legacy aliases
      {"criFs_Initialize", (void*)&cri_criFs_Initialize},
      {"criFs_Finalize", (void*)&cri_criFs_Finalize},
      {"criFs_ExecuteMain", (void*)&cri_criFs_ExecuteMain},
      {"CriFs_Initialize", (void*)&cri_CriFs_Initialize},
      {"CriFs_Finalize", (void*)&cri_CriFs_Finalize},
      {"criFsBinder_Create", (void*)&cri_criFsBinder_Create},
      {"criFsBinder_Destroy", (void*)&cri_criFsBinder_Destroy},
      {"criFsBinder_BindFile", (void*)&cri_criFsBinder_BindFile},
      {"criFsBinder_GetStatus", (void*)&cri_criFsBinder_GetStatus},
      {"criFsBinder_Unbind", (void*)&cri_criFsBinder_Unbind},
  };
  const int count = (int)(sizeof(k_fns) / sizeof(k_fns[0]));
  trt_module_register("criatom.dll", TRT_ROUTE_BUILTIN, k_fns, count);
  trt_module_register("criatomex.dll", TRT_ROUTE_BUILTIN, k_fns, count);
  trt_module_register("cri_mana.dll", TRT_ROUTE_BUILTIN, k_fns, count);
  // CRIWARE Unity plugin native library (Windows name as shipped in the
  // plugin package; the same criAtomEx*/criMana* surface is exported).
  trt_module_register("cri_ware_unity.dll", TRT_ROUTE_BUILTIN, k_fns, count);
  return 0;
}

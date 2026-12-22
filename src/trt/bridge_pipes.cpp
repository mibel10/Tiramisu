// tiramisu/src/trt/bridge_pipes.cpp
// In-process anonymous pipes, named pipes and mailslots.
//
// Before this TU: CreatePipe/CreateNamedPipeW honest-failed with
// ERROR_CALL_NOT_IMPLEMENTED (120), ConnectNamedPipe with
// ERROR_INVALID_HANDLE, and Peek/Transact/Wait/Call existed as named
// failures with nothing to operate on; mailslots were absent entirely
// (core-nt-loader-audit-2026-12-22 fixes 2 and 9).
//
// Model: a PipeCore is one bidirectional channel with two message queues
// (queue[side] holds bytes written BY that side, read by the other).
// Anonymous pipes create both ends at once; a named-pipe instance creates
// the server end and a client end is minted by CreateFileW claiming the
// instance; a mailslot server is a read-only side-0 end whose queue is fed
// by any number of write-only client ends. Byte mode reads/writes stream
// across message boundaries; message mode preserves them (partial reads
// report ERROR_MORE_DATA and keep the remainder). Blocking ends wait on a
// condition variable; overlapped ends pend and complete genuinely
// asynchronously through the same publish/event/IOCP/APC paths file I/O
// uses (trt_publish_overlapped_result + trt_iocp_notify_io).
//
// Honest limits (no fake success):
//  - Cross-process peers cannot exist in the AppContainer. A client open
//    or WaitNamedPipe for a name with no in-process server fails
//    ERROR_FILE_NOT_FOUND (remote \\server\pipe\...: ERROR_BAD_NETPATH);
//    Discord-RPC-style external pipes stay parked, named in the log.
//  - Handle inheritance is recorded and reported truthfully
//    (Get/SetHandleInformation, SECURITY_ATTRIBUTES, DuplicateHandle), but
//    there is no child process to inherit into; chainloaded children share
//    this same handle table, so inherited ends simply keep working.
//  - Security descriptors in SECURITY_ATTRIBUTES are not evaluated (one
//    process, one token); bInheritHandle is honored as state.
//  - NtCreateNamedPipeFile (bridge_ntdll) stays STATUS_NOT_SUPPORTED.
#include "bridge_pipes.h"
#include "bridge_thread.h"
#include "thunk.h"  // trt_core_log

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
void TRT_STDCALL trt_SetLastError(u32 e);
u32 TRT_STDCALL trt_GetCurrentProcessId(void);
int TRT_STDCALL trt_SetEvent(u64 handle);
}

namespace {

// Win32 error codes used below.
constexpr u32 kErrFileNotFound = 2;
constexpr u32 kErrAccessDenied = 5;
constexpr u32 kErrInvalidHandle = 6;
constexpr u32 kErrNotEnoughMemory = 8;
constexpr u32 kErrBadNetpath = 53;
constexpr u32 kErrInvalidParameter = 87;
constexpr u32 kErrBrokenPipe = 109;
constexpr u32 kErrSemTimeout = 121;
constexpr u32 kErrMoreData = 234;
constexpr u32 kErrNoData = 232;
constexpr u32 kErrPipeBusy = 231;
constexpr u32 kErrPipeNotConnected = 233;
constexpr u32 kErrBadPipe = 230;
constexpr u32 kErrPipeConnected = 535;
constexpr u32 kErrPipeListening = 536;
constexpr u32 kErrIoPending = 997;
constexpr u32 kErrOperationAborted = 995;

// NTSTATUS values published into OVERLAPPED.Internal; the dos-error mapping
// lives in bridge_ntdll.cpp (trt_ntstatus_to_dos_error).
constexpr u32 kStatusOk = 0x00000000u;
constexpr u32 kStatusPending = 0x00000103u;
constexpr u32 kStatusBufferOverflow = 0x80000005u;   // -> ERROR_MORE_DATA
constexpr u32 kStatusCancelled = 0xC0000120u;        // -> ERROR_OPERATION_ABORTED
constexpr u32 kStatusPipeBroken = 0xC000014Bu;       // -> ERROR_BROKEN_PIPE
constexpr u32 kStatusPipeDisconnected = 0xC00000B0u; // -> ERROR_PIPE_NOT_CONNECTED
constexpr u32 kStatusPipeEmpty = 0xC00000D9u;        // -> ERROR_NO_DATA

constexpr u32 kDefaultBuffer = 4096;
constexpr u32 kMaxBuffer = 16u << 20;
constexpr u32 kUnlimitedInstances = 255;  // PIPE_UNLIMITED_INSTANCES

struct Message {
  std::vector<u8> data;
  size_t off = 0;  // bytes already consumed (message-mode partial reads)
  size_t remaining() const { return data.size() - off; }
};

struct Queue {
  std::deque<Message> msgs;
  size_t bytes = 0;  // sum of remaining()
  void clear() { msgs.clear(); bytes = 0; }
};

enum class Kind { Anon, NamedServer, NamedClient, MailslotServer, MailslotClient };

struct PipeCore {
  Queue queue[2];            // queue[side]: written by side, read by 1-side
  bool end_open[2] = {false, false};
  bool message_type = false; // PIPE_TYPE_MESSAGE (mailslots: always true)
  u32 cap[2] = {kDefaultBuffer, kDefaultBuffer};  // queue[side] capacity
  // Named-pipe instance state.
  bool connected = false;    // a client end has claimed this instance
  bool listening = true;     // server instance awaiting a client claim
  bool ever_connected = false;
  u32 generation = 0;        // bumped by DisconnectNamedPipe; stale client
                             // ends (older generation) see a broken pipe
  std::string name;          // lowercased registry key (named/mailslot)
  u32 max_instances = 1;
  u32 default_timeout = 0;
  // Mailslot state.
  u32 max_msg_size = 0;      // 0 = any size (CreateMailslot 0)
  u32 read_timeout = 0xFFFFFFFFu;
};

struct End {
  std::shared_ptr<PipeCore> core;
  Kind kind = Kind::Anon;
  int side = 0;
  u32 generation = 0;        // core generation this end belongs to
  bool can_read = false;
  bool can_write = false;
  bool overlapped = false;   // FILE_FLAG_OVERLAPPED
  bool nowait = false;       // PIPE_NOWAIT
  bool msg_read = false;     // PIPE_READMODE_MESSAGE
  bool inherit = false;      // HANDLE_FLAG_INHERIT
  u32 refs = 1;              // DuplicateHandle refcount (same handle value)
  bool closed = false;
  u64 iocp_port = 0;
  u64 iocp_key = 0;
  u32 completion_modes = 0;  // FILE_SKIP_* bits
  u32 collect_count = 0;     // SetNamedPipeHandleState remote-collection knobs
  u32 collect_timeout = 0;   // (stored/reported; no remote peer to collect from)
};

struct NamedServer {
  u32 open_access = 0;       // PIPE_ACCESS_* bits of the first instance
  bool message_type = false;
  u32 max_instances = 1;
  u32 in_cap = kDefaultBuffer;
  u32 out_cap = kDefaultBuffer;
  u32 default_timeout = 0;
  std::vector<std::weak_ptr<PipeCore>> instances;
};

struct PendingOp {
  u32 end_idx = 0;
  enum class Op { Read, Write, Connect, Transact } op = Op::Read;
  void* buf = nullptr;       // read dest / write src / transact write src
  u32 bytes = 0;
  void* out_buf = nullptr;   // transact read dest
  u32 out_bytes = 0;
  bool transact_written = false;
  u32 done_bytes = 0;  // partial byte-mode write already landed
  void* overlapped = nullptr;
  void* apc_routine = nullptr;  // ReadFileEx/WriteFileEx completion routine
  std::thread::id thread;       // issuing thread (CancelIo scope)
  bool cancelled = false;
};

struct Completion {
  void* overlapped = nullptr;
  void* apc_routine = nullptr;
  u32 status = kStatusOk;
  u32 bytes = 0;
  u64 event = 0;       // OVERLAPPED.hEvent (low bit = skip-IOCP tag)
  u64 iocp_port = 0;
  u64 iocp_key = 0;
  u32 completion_modes = 0;
};

std::mutex g_mu;
std::condition_variable g_cv;
std::deque<std::shared_ptr<End>> g_ends;  // index = handle low bits; null = free
std::map<std::string, NamedServer> g_named;
std::map<std::string, std::weak_ptr<PipeCore>> g_mailslots;
std::deque<std::shared_ptr<PendingOp>> g_pending;

constexpr u32 kHandleTag = 0x779u;  // handle = (kHandleTag << 20) | index

void* handle_value(u32 idx) {
  return (void*)(uintptr_t)((kHandleTag << 20) | idx);
}

End* end_at_locked(void* h, u32* idx_out = nullptr) {
  const u64 hv = (u64)(uintptr_t)h;
  if ((hv >> 20) != kHandleTag) return nullptr;
  const u32 idx = (u32)(hv & 0xFFFFFu);
  if (idx >= g_ends.size() || !g_ends[idx] || g_ends[idx]->closed)
    return nullptr;
  if (idx_out) *idx_out = idx;
  return g_ends[idx].get();
}

u32 alloc_end_locked(const std::shared_ptr<End>& end) {
  for (size_t i = 0; i < g_ends.size(); ++i) {
    if (!g_ends[i]) {
      g_ends[i] = end;
      return (u32)i;
    }
  }
  if (g_ends.size() >= 0xFFFFFu) return 0xFFFFFFFFu;
  g_ends.push_back(end);
  return (u32)g_ends.size() - 1;
}

bool inherit_from_sec(void* sec) {
  // SECURITY_ATTRIBUTES { u32 nLength; void* lpSecurityDescriptor;
  // int bInheritHandle; } — only the inherit bit is state we can honor.
  if (!sec) return false;
  const u64* words = (const u64*)sec;
  return words[2] != 0;
}

std::string lower_ascii(const std::string& s) {
  std::string out = s;
  for (char& c : out)
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  return out;
}

std::string utf16_to_ascii(const u16* s) {
  std::string out;
  if (!s) return out;
  for (; *s; ++s) out.push_back(*s < 0x80 ? (char)*s : '?');
  return out;
}

std::vector<u16> ascii_to_utf16(const char* s) {
  std::vector<u16> out;
  if (s)
    for (; *s; ++s) out.push_back((u16)(u8)*s);
  out.push_back(0);
  return out;
}

// Parse \\.\pipe\<name> / \\?\pipe\<name> (also bare \pipe\<name>).
// Returns 1 = local pipe name in *key_out, 0 = not a pipe name,
// -1 = remote pipe name (\\server\pipe\...) — cross-process, parked.
int parse_pipe_name(const std::string& raw, std::string* key_out) {
  const std::string s = lower_ascii(raw);
  const std::string local1 = "\\\\.\\pipe\\";
  const std::string local2 = "\\\\?\\pipe\\";
  const std::string bare = "\\pipe\\";
  std::string rest;
  if (s.rfind(local1, 0) == 0) rest = s.substr(local1.size());
  else if (s.rfind(local2, 0) == 0) rest = s.substr(local2.size());
  else if (s.rfind(bare, 0) == 0) rest = s.substr(bare.size());
  else if (s.rfind("\\\\", 0) == 0 &&
           s.find("\\pipe\\") != std::string::npos) return -1;
  else return 0;
  if (rest.empty() || rest.find('\\') != std::string::npos) return 0;
  *key_out = rest;
  return 1;
}

// Parse \\.\mailslot\<name> similarly. -1 = remote (\\server / \\* broadcast).
int parse_mailslot_name(const std::string& raw, std::string* key_out) {
  const std::string s = lower_ascii(raw);
  const std::string local1 = "\\\\.\\mailslot\\";
  const std::string local2 = "\\\\?\\mailslot\\";
  const std::string bare = "\\mailslot\\";
  std::string rest;
  if (s.rfind(local1, 0) == 0) rest = s.substr(local1.size());
  else if (s.rfind(local2, 0) == 0) rest = s.substr(local2.size());
  else if (s.rfind(bare, 0) == 0) rest = s.substr(bare.size());
  else if (s.rfind("\\\\", 0) == 0 &&
           s.find("\\mailslot\\") != std::string::npos) return -1;
  else return 0;
  if (rest.empty()) return 0;
  *key_out = rest;  // mailslot names may contain backslash-separated parts
  return 1;
}

bool end_stale_locked(const End& end) {
  return end.kind == Kind::NamedClient &&
         end.generation != end.core->generation;
}

// The peer that feeds / drains this end is gone for good.
bool peer_gone_locked(const End& end) {
  if (end_stale_locked(end)) return true;
  if (end.kind == Kind::MailslotClient) return !end.core->end_open[0];
  if (end.kind == Kind::MailslotServer) return false;  // writers come and go
  return !end.core->end_open[1 - end.side];
}

u32 clamp_cap(u32 requested) {
  if (requested == 0) return kDefaultBuffer;
  return std::min(requested, kMaxBuffer);
}

// ---- queue primitives (g_mu held) ------------------------------------------
// Try to read now. Returns 1 = completed (*n_out bytes, *err_out dos error,
// 0 or ERROR_MORE_DATA), 0 = would block, -1 = hard error (*err_out set).
int try_read_locked(End& end, void* buf, u32 bytes, u32* n_out, u32* err_out) {
  *n_out = 0;
  *err_out = 0;
  PipeCore& core = *end.core;
  Queue& q = core.queue[1 - end.side];
  if (end_stale_locked(end)) { *err_out = kErrBrokenPipe; return -1; }
  if (q.bytes == 0) {
    if (end.kind == Kind::NamedServer && core.listening)
      return 0;  // awaiting a client: sync read blocks (NOWAIT: caller maps)
    if (peer_gone_locked(end)) { *err_out = kErrBrokenPipe; return -1; }
    return 0;
  }
  if (bytes == 0) return 1;
  if (end.msg_read && core.message_type) {
    Message& m = q.msgs.front();
    if (end.kind == Kind::MailslotServer && bytes < m.remaining()) {
      // Mailslot messages are consumed whole or not at all.
      *err_out = 122;  // ERROR_INSUFFICIENT_BUFFER
      return -1;
    }
    const size_t take = std::min<size_t>(m.remaining(), bytes);
    if (take) memcpy(buf, m.data.data() + m.off, take);
    m.off += take;
    q.bytes -= take;
    *n_out = (u32)take;
    if (m.remaining() == 0) q.msgs.pop_front();
    else *err_out = kErrMoreData;  // remainder stays for the next read
    return 1;
  }
  size_t want = bytes;
  size_t done = 0;
  while (want > 0 && !q.msgs.empty()) {
    Message& m = q.msgs.front();
    const size_t take = std::min(m.remaining(), want);
    if (take) memcpy((u8*)buf + done, m.data.data() + m.off, take);
    m.off += take;
    q.bytes -= take;
    done += take;
    want -= take;
    if (m.remaining() == 0) q.msgs.pop_front();
  }
  *n_out = (u32)done;
  return 1;
}

// Try to write now. Same return convention as try_read_locked. Byte-mode
// writes may complete partially (*n_out < bytes) when the queue is full;
// the caller decides whether to block for the rest.
int try_write_locked(End& end, const void* buf, u32 bytes, u32* n_out,
                     u32* err_out) {
  *n_out = 0;
  *err_out = 0;
  PipeCore& core = *end.core;
  if (end_stale_locked(end)) { *err_out = kErrBrokenPipe; return -1; }
  if (end.kind == Kind::MailslotClient) {
    if (!core.end_open[0]) { *err_out = 53; return -1; }  // ERROR_BAD_NETPATH
    if (core.max_msg_size && bytes > core.max_msg_size) {
      *err_out = kErrBadPipe;  // message larger than the mailslot accepts
      return -1;
    }
    Message m;
    m.data.assign((const u8*)buf, (const u8*)buf + bytes);
    core.queue[end.side].bytes += bytes;
    core.queue[end.side].msgs.push_back(std::move(m));
    *n_out = bytes;
    return 1;
  }
  if (peer_gone_locked(end)) {
    // Named-pipe server writing after the client left: ERROR_NO_DATA.
    // Anonymous / client ends: ERROR_BROKEN_PIPE.
    *err_out = (end.kind == Kind::NamedServer) ? kErrNoData : kErrBrokenPipe;
    return -1;
  }
  if (end.kind == Kind::NamedServer && !core.connected) {
    *err_out = kErrPipeNotConnected;
    return -1;
  }
  Queue& q = core.queue[end.side];
  const size_t cap = core.cap[end.side];
  if (core.message_type) {
    // Whole message or nothing; a message larger than the buffer is
    // admitted once the queue is empty (buffer size is advisory).
    if (q.bytes > 0 && q.bytes + bytes > cap) return 0;
    Message m;
    m.data.assign((const u8*)buf, (const u8*)buf + bytes);
    q.bytes += bytes;
    q.msgs.push_back(std::move(m));
    *n_out = bytes;
    return 1;
  }
  if (bytes == 0) return 1;
  if (q.bytes >= cap) return 0;
  const size_t take = std::min<size_t>(cap - q.bytes, bytes);
  Message m;
  m.data.assign((const u8*)buf, (const u8*)buf + take);
  q.bytes += take;
  q.msgs.push_back(std::move(m));
  *n_out = (u32)take;
  return 1;
}

u32 dos_to_status(u32 err) {
  switch (err) {
    case 0: return kStatusOk;
    case kErrMoreData: return kStatusBufferOverflow;
    case kErrOperationAborted: return kStatusCancelled;
    case kErrBrokenPipe: return kStatusPipeBroken;
    case kErrPipeNotConnected: return kStatusPipeDisconnected;
    case kErrNoData: return kStatusPipeEmpty;
    default: return 0x80070000u | err;  // HRESULT-style; dos map unwraps it
  }
}

u32 status_to_dos(u32 status) {
  switch (status) {
    case kStatusOk: return 0;
    case kStatusBufferOverflow: return kErrMoreData;
    case kStatusCancelled: return kErrOperationAborted;
    case kStatusPipeBroken: return kErrBrokenPipe;
    case kStatusPipeDisconnected: return kErrPipeNotConnected;
    case kStatusPipeEmpty: return kErrNoData;
    default: return status & 0xFFFFu;
  }
}

// Fire collected completions outside g_mu (SetEvent / IOCP take their own
// locks in bridge_thread).
void fire_completions(const std::vector<Completion>& done) {
  for (const Completion& c : done) {
    if (!c.overlapped) continue;
    trt_publish_overlapped_result(c.overlapped, c.status, c.bytes);
    const u64 event = c.event & ~1ull;
    if (event) trt_SetEvent(event);
    if (c.apc_routine) {
      // ReadFileEx/WriteFileEx: APC carries the dos error, hEvent is a
      // guest cookie and must not be signaled.
      const u32 err = status_to_dos(c.status);
      trt_queue_io_apc(c.apc_routine, err, c.bytes, c.overlapped);
    } else if (c.iocp_port && !(c.completion_modes & 1u) &&
               !(c.event & 1ull)) {
      trt_iocp_notify_io(c.iocp_port, c.iocp_key, c.bytes, c.overlapped);
    }
  }
}

Completion make_completion_locked(const PendingOp& op, const End& end,
                                  u32 status, u32 bytes) {
  Completion c;
  c.overlapped = op.overlapped;
  c.apc_routine = op.apc_routine;
  c.status = status;
  c.bytes = bytes;
  c.event = op.overlapped ? ((const u64*)op.overlapped)[3] : 0;
  c.iocp_port = end.iocp_port;
  c.iocp_key = end.iocp_key;
  c.completion_modes = end.completion_modes;
  return c;
}

// Attempt every pending op; completed ones are removed and returned.
// Caller fires them after dropping g_mu, then re-runs until no progress
// (a completed write may unblock a pending read and vice versa).
std::vector<Completion> pump_locked() {
  std::vector<Completion> done;
  bool progress = true;
  while (progress) {
    progress = false;
    for (auto it = g_pending.begin(); it != g_pending.end();) {
      PendingOp& op = **it;
      End* end = (op.end_idx < g_ends.size() && g_ends[op.end_idx])
                     ? g_ends[op.end_idx].get() : nullptr;
      bool finished = false;
      u32 status = kStatusOk;
      u32 n = 0;
      if (op.cancelled) {
        finished = true;
        status = kStatusCancelled;
      } else if (!end || end->closed) {
        finished = true;
        status = kStatusCancelled;
      } else if (op.op == PendingOp::Op::Connect) {
        if (end->core->connected) { finished = true; }
        else if (end_stale_locked(*end)) {
          finished = true; status = kStatusPipeDisconnected;
        }
      } else if (op.op == PendingOp::Op::Read) {
        u32 err = 0;
        const int r = try_read_locked(*end, op.buf, op.bytes, &n, &err);
        if (r != 0) { finished = true; status = dos_to_status(err); }
      } else if (op.op == PendingOp::Op::Write) {
        u32 err = 0;
        const int r = try_write_locked(*end, op.buf, op.bytes, &n, &err);
        if (r < 0) { finished = true; status = dos_to_status(err); n = 0; }
        else if (r > 0 && n == op.bytes) {
          finished = true;
          n += op.done_bytes;  // report the whole write, not the last chunk
        } else if (r > 0) {
          // Partial byte-mode write: advance and stay pending for the rest.
          op.buf = (u8*)op.buf + n;
          op.bytes -= n;
          op.done_bytes += n;
          progress = true;
        }
      } else if (op.op == PendingOp::Op::Transact) {
        if (!op.transact_written) {
          u32 err = 0;
          const int r = try_write_locked(*end, op.buf, op.bytes, &n, &err);
          if (r < 0) { finished = true; status = dos_to_status(err); n = 0; }
          else if (r > 0) { op.transact_written = true; progress = true; }
        }
        if (!finished && op.transact_written) {
          u32 err = 0;
          const int r = try_read_locked(*end, op.out_buf, op.out_bytes, &n, &err);
          if (r != 0) { finished = true; status = dos_to_status(err); }
        }
      }
      if (finished) {
        End fallback;
        done.push_back(make_completion_locked(op, end ? *end : fallback,
                                              status, n));
        it = g_pending.erase(it);
        progress = true;
      } else {
        ++it;
      }
    }
  }
  return done;
}

// State changed: wake sync waiters and complete what overlapped ops can.
void after_change(std::unique_lock<std::mutex>& lk) {
  std::vector<Completion> done = pump_locked();
  g_cv.notify_all();
  if (!done.empty()) {
    lk.unlock();
    fire_completions(done);
    lk.lock();
  }
}

void log_line(const std::string& s) { trt_core_log(s.c_str()); }

}  // namespace

extern "C" {

// ---- anonymous pipes ---------------------------------------------------------
int TRT_STDCALL trt_CreatePipe(void** read_pipe, void** write_pipe,
                               void* sec_attrs, u32 size) {
  if (!read_pipe || !write_pipe) {
    trt_SetLastError(kErrInvalidParameter);
    return 0;
  }
  *read_pipe = nullptr;
  *write_pipe = nullptr;
  auto core = std::make_shared<PipeCore>();
  core->message_type = false;  // anonymous pipes are byte-mode on Windows
  core->cap[0] = core->cap[1] = clamp_cap(size);
  core->end_open[0] = core->end_open[1] = true;
  core->connected = true;
  const bool inherit = inherit_from_sec(sec_attrs);
  auto rd = std::make_shared<End>();
  rd->core = core; rd->kind = Kind::Anon; rd->side = 0;
  rd->can_read = true; rd->inherit = inherit;
  auto wr = std::make_shared<End>();
  wr->core = core; wr->kind = Kind::Anon; wr->side = 1;
  wr->can_write = true; wr->inherit = inherit;
  std::lock_guard<std::mutex> lk(g_mu);
  const u32 ri = alloc_end_locked(rd);
  const u32 wi = alloc_end_locked(wr);
  if (ri == 0xFFFFFFFFu || wi == 0xFFFFFFFFu) {
    if (ri != 0xFFFFFFFFu) g_ends[ri].reset();
    trt_SetLastError(kErrNotEnoughMemory);
    return 0;
  }
  *read_pipe = handle_value(ri);
  *write_pipe = handle_value(wi);
  return 1;
}

// ---- named pipes: server side ------------------------------------------------
void* TRT_STDCALL trt_CreateNamedPipeW(const u16* name, u32 open_mode,
                                       u32 pipe_mode, u32 max_inst, u32 out_sz,
                                       u32 in_sz, u32 timeout, void* sec) {
  std::string key;
  const int parsed = name ? parse_pipe_name(utf16_to_ascii(name), &key) : 0;
  if (parsed == 0) {
    trt_SetLastError(kErrInvalidParameter);
    return (void*)(uintptr_t)-1;
  }
  if (parsed < 0) {
    log_line("kernel32: CreateNamedPipeW remote name -> ERROR_BAD_NETPATH "
             "(cross-process pipes parked; no peer process in AppContainer)");
    trt_SetLastError(kErrBadNetpath);
    return (void*)(uintptr_t)-1;
  }
  // open_mode: PIPE_ACCESS_INBOUND 1 / OUTBOUND 2 / DUPLEX 3,
  // FILE_FLAG_OVERLAPPED 0x40000000, FILE_FLAG_WRITE_THROUGH 0x80000000,
  // FILE_FLAG_FIRST_PIPE_INSTANCE 0x00080000.
  const u32 access = open_mode & 3u;
  if (access == 0 || (pipe_mode & ~0xFFu) != 0) {
    trt_SetLastError(kErrInvalidParameter);
    return (void*)(uintptr_t)-1;
  }
  const bool message_type = (pipe_mode & 0x4u) != 0;  // PIPE_TYPE_MESSAGE
  const u32 max_instances =
      max_inst == 0 ? 1 : std::min(max_inst, kUnlimitedInstances);
  std::unique_lock<std::mutex> lk(g_mu);
  NamedServer& srv = g_named[key];
  // Prune dead instances before counting.
  srv.instances.erase(
      std::remove_if(srv.instances.begin(), srv.instances.end(),
                     [](const std::weak_ptr<PipeCore>& w) { return w.expired(); }),
      srv.instances.end());
  const bool first = srv.instances.empty();
  if (!first && (open_mode & 0x00080000u)) {
    trt_SetLastError(kErrAccessDenied);  // FILE_FLAG_FIRST_PIPE_INSTANCE
    return (void*)(uintptr_t)-1;
  }
  if (!first && (srv.open_access != access ||
                 srv.message_type != message_type)) {
    trt_SetLastError(kErrAccessDenied);
    return (void*)(uintptr_t)-1;
  }
  if (srv.instances.size() >= srv.max_instances && !first) {
    trt_SetLastError(kErrPipeBusy);
    return (void*)(uintptr_t)-1;
  }
  if (first) {
    srv.open_access = access;
    srv.message_type = message_type;
    srv.max_instances = max_instances;
    srv.in_cap = clamp_cap(in_sz);
    srv.out_cap = clamp_cap(out_sz);
    srv.default_timeout = timeout ? timeout : 50;  // 0 = 50ms default
  }
  auto core = std::make_shared<PipeCore>();
  core->message_type = message_type;
  core->name = key;
  core->max_instances = srv.max_instances;
  core->default_timeout = srv.default_timeout;
  core->cap[0] = srv.out_cap;  // server writes -> out buffer
  core->cap[1] = srv.in_cap;   // client writes -> in buffer
  core->end_open[0] = true;
  srv.instances.push_back(core);
  auto end = std::make_shared<End>();
  end->core = core;
  end->kind = Kind::NamedServer;
  end->side = 0;
  end->can_read = (access & 1u) != 0;
  end->can_write = (access & 2u) != 0;
  end->overlapped = (open_mode & 0x40000000u) != 0;
  end->nowait = (pipe_mode & 0x1u) != 0;       // PIPE_NOWAIT
  end->msg_read = (pipe_mode & 0x2u) != 0;     // PIPE_READMODE_MESSAGE
  end->inherit = inherit_from_sec(sec);
  const u32 idx = alloc_end_locked(end);
  if (idx == 0xFFFFFFFFu) {
    trt_SetLastError(kErrNotEnoughMemory);
    return (void*)(uintptr_t)-1;
  }
  return handle_value(idx);
}

void* TRT_STDCALL trt_CreateNamedPipeA(const char* name, u32 open_mode,
                                       u32 pipe_mode, u32 max_inst, u32 out_sz,
                                       u32 in_sz, u32 timeout, void* sec) {
  if (!name) {
    trt_SetLastError(kErrInvalidParameter);
    return (void*)(uintptr_t)-1;
  }
  auto w = ascii_to_utf16(name);
  return trt_CreateNamedPipeW(w.data(), open_mode, pipe_mode, max_inst,
                              out_sz, in_sz, timeout, sec);
}

int TRT_STDCALL trt_ConnectNamedPipe(void* pipe, void* overlapped) {
  std::unique_lock<std::mutex> lk(g_mu);
  u32 idx = 0;
  End* end = end_at_locked(pipe, &idx);
  if (!end || end->kind != Kind::NamedServer) {
    trt_SetLastError(kErrInvalidHandle);
    return 0;
  }
  if (end->core->connected) {
    trt_SetLastError(kErrPipeConnected);  // client already claimed it
    return 0;
  }
  if (!end->core->listening && !end->core->end_open[1]) {
    // Previous client left without DisconnectNamedPipe: reset the
    // instance to listening (queues discarded, stale ends broken).
    PipeCore& core = *end->core;
    core.listening = true;
    core.queue[0].clear();
    core.queue[1].clear();
    ++core.generation;
    end->generation = core.generation;
  }
  if (overlapped && end->overlapped) {
    auto op = std::make_shared<PendingOp>();
    op->end_idx = idx;
    op->op = PendingOp::Op::Connect;
    op->overlapped = overlapped;
    op->thread = std::this_thread::get_id();
    ((u64*)overlapped)[0] = kStatusPending;
    ((u64*)overlapped)[1] = 0;
    g_pending.push_back(op);
    trt_SetLastError(kErrIoPending);
    return 0;
  }
  if (end->nowait) {
    trt_SetLastError(kErrPipeListening);
    return 0;
  }
  // Blocking connect: wait for a client claim or handle close. The end is
  // kept alive by the table slot; re-resolve after each wake.
  while (true) {
    End* cur = end_at_locked(pipe);
    if (!cur) { trt_SetLastError(kErrInvalidHandle); return 0; }
    if (cur->core->connected) return 1;
    g_cv.wait(lk);
  }
}

int TRT_STDCALL trt_DisconnectNamedPipe(void* pipe) {
  std::unique_lock<std::mutex> lk(g_mu);
  End* end = end_at_locked(pipe);
  if (!end || end->kind != Kind::NamedServer) {
    trt_SetLastError(kErrInvalidHandle);
    return 0;
  }
  PipeCore& core = *end->core;
  if (!core.connected && core.listening) {
    trt_SetLastError(kErrPipeNotConnected);  // never connected
    return 0;
  }
  // Also succeeds when the client already left: this is the reset step
  // of the Connect -> serve -> Disconnect -> Connect server loop.
  // Sever: unread data is discarded, the client end goes stale (broken
  // pipe), and this instance can ConnectNamedPipe for the next client.
  core.connected = false;
  core.listening = true;
  core.end_open[1] = false;
  core.queue[0].clear();
  core.queue[1].clear();
  ++core.generation;
  end->generation = core.generation;
  after_change(lk);
  return 1;
}

// ---- named pipes: client open via CreateFileW --------------------------------
int trt_pipe_try_open_client(const u16* name, u32 access, u32 flags,
                             void** handle_out) {
  if (!name || !handle_out) return 0;
  const std::string raw = utf16_to_ascii(name);
  std::string key;
  const int pipe_parsed = parse_pipe_name(raw, &key);
  const int slot_parsed = pipe_parsed == 0 ? parse_mailslot_name(raw, &key) : 0;
  if (pipe_parsed == 0 && slot_parsed == 0) return 0;
  *handle_out = (void*)(uintptr_t)-1;
  if (pipe_parsed < 0 || slot_parsed < 0) {
    log_line("kernel32: CreateFileW remote pipe/mailslot -> ERROR_BAD_NETPATH "
             "(cross-process IPC parked; Discord RPC has no peer here)");
    trt_SetLastError(kErrBadNetpath);
    return 1;
  }
  const bool want_read = (access & 0x80000000u) != 0 || (access & 1u) != 0;
  const bool want_write = (access & 0x40000000u) != 0 || (access & 2u) != 0;
  std::unique_lock<std::mutex> lk(g_mu);
  if (slot_parsed == 1) {
    auto it = g_mailslots.find(key);
    std::shared_ptr<PipeCore> core =
        it == g_mailslots.end() ? nullptr : it->second.lock();
    if (!core || !core->end_open[0]) {
      log_line("kernel32: CreateFileW mailslot '" + key +
               "' -> ERROR_FILE_NOT_FOUND (no in-process mailslot server)");
      trt_SetLastError(kErrFileNotFound);
      return 1;
    }
    if (want_read) {  // mailslot clients are write-only
      trt_SetLastError(kErrAccessDenied);
      return 1;
    }
    auto end = std::make_shared<End>();
    end->core = core;
    end->kind = Kind::MailslotClient;
    end->side = 1;
    end->can_write = true;
    end->overlapped = (flags & 0x40000000u) != 0;
    const u32 idx = alloc_end_locked(end);
    if (idx == 0xFFFFFFFFu) { trt_SetLastError(kErrNotEnoughMemory); return 1; }
    *handle_out = handle_value(idx);
    return 1;
  }
  auto it = g_named.find(key);
  if (it == g_named.end()) {
    log_line("kernel32: CreateFileW pipe '" + key +
             "' -> ERROR_FILE_NOT_FOUND (no in-process pipe server; "
             "external pipes parked)");
    trt_SetLastError(kErrFileNotFound);
    return 1;
  }
  NamedServer& srv = it->second;
  // Client access must complement the server's PIPE_ACCESS_* direction.
  if ((want_read && !(srv.open_access & 2u)) ||
      (want_write && !(srv.open_access & 1u))) {
    trt_SetLastError(kErrAccessDenied);
    return 1;
  }
  for (auto& weak : srv.instances) {
    std::shared_ptr<PipeCore> core = weak.lock();
    if (!core || !core->end_open[0] || core->connected || !core->listening)
      continue;  // client-left instances stay busy until Disconnect+Connect
    core->connected = true;
    core->listening = false;
    core->ever_connected = true;
    core->end_open[1] = true;
    auto end = std::make_shared<End>();
    end->core = core;
    end->kind = Kind::NamedClient;
    end->side = 1;
    end->generation = core->generation;
    end->can_read = want_read;
    end->can_write = want_write;
    end->overlapped = (flags & 0x40000000u) != 0;
    // SECURITY_SQOS_PRESENT (0x00100000) + impersonation level in flags is
    // accepted and recorded nowhere: one process, one token.
    const u32 idx = alloc_end_locked(end);
    if (idx == 0xFFFFFFFFu) {
      core->connected = false;
      core->listening = true;
      core->end_open[1] = false;
      trt_SetLastError(kErrNotEnoughMemory);
      return 1;
    }
    *handle_out = handle_value(idx);
    after_change(lk);  // completes a pending ConnectNamedPipe
    return 1;
  }
  trt_SetLastError(kErrPipeBusy);  // every instance claimed; WaitNamedPipe
  return 1;
}

int TRT_STDCALL trt_WaitNamedPipeW(const u16* name, u32 timeout) {
  std::string key;
  const int parsed = name ? parse_pipe_name(utf16_to_ascii(name), &key) : 0;
  if (parsed == 0) { trt_SetLastError(kErrInvalidParameter); return 0; }
  if (parsed < 0) { trt_SetLastError(kErrBadNetpath); return 0; }
  std::unique_lock<std::mutex> lk(g_mu);
  auto available = [&]() -> int {
    auto it = g_named.find(key);
    if (it == g_named.end()) return -1;
    bool any_live = false;
    for (auto& weak : it->second.instances) {
      std::shared_ptr<PipeCore> core = weak.lock();
      if (!core || !core->end_open[0]) continue;
      any_live = true;
      if (!core->connected && core->listening) return 1;
    }
    return any_live ? 0 : -1;
  };
  // NMPWAIT_USE_DEFAULT_WAIT 0, NMPWAIT_NOWAIT 1, NMPWAIT_WAIT_FOREVER ~0.
  u32 wait_ms = timeout;
  if (timeout == 0) {
    auto it = g_named.find(key);
    wait_ms = it == g_named.end() ? 0 : it->second.default_timeout;
  }
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(wait_ms);
  while (true) {
    const int state = available();
    if (state > 0) return 1;
    if (state < 0) { trt_SetLastError(kErrFileNotFound); return 0; }
    if (timeout == 1 || (timeout != 0xFFFFFFFFu &&
                         std::chrono::steady_clock::now() >= deadline)) {
      trt_SetLastError(kErrSemTimeout);
      return 0;
    }
    if (timeout == 0xFFFFFFFFu) g_cv.wait(lk);
    else g_cv.wait_until(lk, deadline);
  }
}

int TRT_STDCALL trt_WaitNamedPipeA(const char* name, u32 timeout) {
  if (!name) { trt_SetLastError(kErrInvalidParameter); return 0; }
  auto w = ascii_to_utf16(name);
  return trt_WaitNamedPipeW(w.data(), timeout);
}

// ---- ReadFile / WriteFile dispatch -------------------------------------------
int trt_pipe_xfer(void* h, void* buf, u32 bytes, int is_write,
                  void* overlapped, void* apc_routine, int* result_out,
                  u32* n_out) {
  if (n_out) *n_out = 0;
  std::unique_lock<std::mutex> lk(g_mu);
  u32 idx = 0;
  End* end = end_at_locked(h, &idx);
  if (!end) return 0;
  auto fail = [&](u32 err) {
    trt_SetLastError(err);
    *result_out = 0;
    return 1;
  };
  if (is_write && !end->can_write) return fail(kErrAccessDenied);
  if (!is_write && !end->can_read) return fail(kErrAccessDenied);
  if (!buf && bytes > 0) return fail(kErrInvalidParameter);

  const bool async = overlapped && end->overlapped;
  if (async || apc_routine) {
    // Try immediate completion first; pend only if it would block.
    u32 n = 0, err = 0;
    const int r = is_write ? try_write_locked(*end, buf, bytes, &n, &err)
                           : try_read_locked(*end, buf, bytes, &n, &err);
    if (r != 0 && (!is_write || r < 0 || n == bytes)) {
      Completion c;
      c.overlapped = overlapped;
      c.apc_routine = apc_routine;
      c.status = dos_to_status(err);
      c.bytes = r < 0 ? 0 : n;
      c.event = overlapped ? ((const u64*)overlapped)[3] : 0;
      c.iocp_port = end->iocp_port;
      c.iocp_key = end->iocp_key;
      c.completion_modes = end->completion_modes;
      if (n_out) *n_out = c.bytes;
      lk.unlock();
      fire_completions({c});
      if (apc_routine) { *result_out = 1; return 1; }  // Ex: queued = TRUE
      if (err == 0) { *result_out = 1; return 1; }
      return fail(err);
    }
    if (end->nowait) return fail(is_write ? kErrNoData : kErrNoData);
    auto op = std::make_shared<PendingOp>();
    op->end_idx = idx;
    op->op = is_write ? PendingOp::Op::Write : PendingOp::Op::Read;
    op->buf = is_write ? (u8*)buf + n : buf;  // n = partial byte write done
    op->bytes = bytes - (is_write ? n : 0);
    op->done_bytes = is_write ? n : 0;  // initial partial write
    op->overlapped = overlapped;
    op->apc_routine = apc_routine;
    op->thread = std::this_thread::get_id();
    if (overlapped) {
      ((u64*)overlapped)[0] = kStatusPending;
      ((u64*)overlapped)[1] = 0;
    }
    g_pending.push_back(op);
    if (apc_routine) { *result_out = 1; return 1; }
    return fail(kErrIoPending);
  }

  // Synchronous (also the overlapped-pointer-on-sync-handle case: perform
  // the transfer, then publish like the VFS file path does).
  u32 total = 0;
  const auto read_deadline =
      end->kind == Kind::MailslotServer &&
              end->core->read_timeout != 0xFFFFFFFFu
          ? std::chrono::steady_clock::now() +
                std::chrono::milliseconds(end->core->read_timeout)
          : std::chrono::steady_clock::time_point::max();
  while (true) {
    End* cur = end_at_locked(h);
    if (!cur) return fail(kErrInvalidHandle);
    u32 n = 0, err = 0;
    const int r = is_write
        ? try_write_locked(*cur, (const u8*)buf + total, bytes - total, &n, &err)
        : try_read_locked(*cur, buf, bytes, &n, &err);
    if (r < 0) {
      if (total > 0 && is_write) break;  // partial write already landed
      return fail(err);
    }
    if (r > 0) {
      total += n;
      if (!is_write || total >= bytes) {
        if (overlapped) {
          Completion c;
          c.overlapped = overlapped;
          c.status = dos_to_status(err);
          c.bytes = total;
          c.event = ((const u64*)overlapped)[3];
          c.iocp_port = cur->iocp_port;
          c.iocp_key = cur->iocp_key;
          c.completion_modes = cur->completion_modes;
          after_change(lk);
          lk.unlock();
          fire_completions({c});
          lk.lock();
        } else {
          after_change(lk);
        }
        if (n_out) *n_out = total;
        if (err != 0) return fail(err);  // ERROR_MORE_DATA partial message
        *result_out = 1;
        return 1;
      }
      after_change(lk);  // partial write freed/filled space for peers
      continue;
    }
    // Would block.
    if (cur->nowait) {
      if (total > 0) break;
      return fail(cur->kind == Kind::NamedServer && !cur->core->connected
                      ? kErrPipeListening
                      : kErrNoData);
    }
    if (read_deadline != std::chrono::steady_clock::time_point::max()) {
      if (std::chrono::steady_clock::now() >= read_deadline)
        return fail(kErrSemTimeout);  // mailslot read timeout
      g_cv.wait_until(lk, read_deadline);
    } else {
      g_cv.wait(lk);
    }
  }
  after_change(lk);
  if (n_out) *n_out = total;
  *result_out = 1;
  return 1;
}

int TRT_STDCALL trt_PeekNamedPipe(void* h, void* buf, u32 bytes, u32* read,
                                  u32* avail, u32* left) {
  std::lock_guard<std::mutex> lk(g_mu);
  End* end = end_at_locked(h);
  if (read) *read = 0;
  if (avail) *avail = 0;
  if (left) *left = 0;
  if (!end || end->kind == Kind::MailslotClient) {
    trt_SetLastError(kErrInvalidHandle);
    return 0;
  }
  if (!end->can_read) { trt_SetLastError(kErrAccessDenied); return 0; }
  PipeCore& core = *end->core;
  Queue& q = core.queue[1 - end->side];
  if (q.bytes == 0 && peer_gone_locked(*end)) {
    trt_SetLastError(kErrBrokenPipe);
    return 0;
  }
  if (avail) *avail = (u32)std::min<size_t>(q.bytes, 0xFFFFFFFFu);
  if (buf && bytes > 0 && q.bytes > 0) {
    size_t want = std::min<size_t>(bytes, q.bytes);
    if (end->msg_read && core.message_type)
      want = std::min(want, q.msgs.front().remaining());
    size_t done = 0;
    for (const Message& m : q.msgs) {
      if (done >= want) break;
      const size_t take = std::min(m.remaining(), want - done);
      memcpy((u8*)buf + done, m.data.data() + m.off, take);
      done += take;
    }
    if (read) *read = (u32)done;
    if (left && core.message_type && !q.msgs.empty()) {
      const size_t in_msg = q.msgs.front().remaining();
      *left = (u32)(in_msg > done ? in_msg - done : 0);
    }
  } else if (left && core.message_type && !q.msgs.empty()) {
    *left = (u32)q.msgs.front().remaining();
  }
  return 1;
}

int TRT_STDCALL trt_TransactNamedPipe(void* pipe, void* in_buf, u32 in_sz,
                                      void* out_buf, u32 out_sz, u32* read,
                                      void* overlapped) {
  if (read) *read = 0;
  std::unique_lock<std::mutex> lk(g_mu);
  u32 idx = 0;
  End* end = end_at_locked(pipe, &idx);
  if (!end || (end->kind != Kind::NamedServer &&
               end->kind != Kind::NamedClient)) {
    trt_SetLastError(kErrInvalidHandle);
    return 0;
  }
  if (!end->core->message_type || !end->msg_read) {
    trt_SetLastError(kErrBadPipe);  // transact requires message mode
    return 0;
  }
  if ((!in_buf && in_sz > 0) || (!out_buf && out_sz > 0)) {
    trt_SetLastError(kErrInvalidParameter);
    return 0;
  }
  if (overlapped && end->overlapped) {
    auto op = std::make_shared<PendingOp>();
    op->end_idx = idx;
    op->op = PendingOp::Op::Transact;
    op->buf = in_buf;
    op->bytes = in_sz;
    op->out_buf = out_buf;
    op->out_bytes = out_sz;
    op->overlapped = overlapped;
    op->thread = std::this_thread::get_id();
    ((u64*)overlapped)[0] = kStatusPending;
    ((u64*)overlapped)[1] = 0;
    g_pending.push_back(op);
    after_change(lk);  // may complete immediately via the pump
    // If the pump finished it, the overlapped status is no longer pending
    // and the completion already fired; report success like an immediate
    // overlapped completion. Otherwise it is genuinely pending.
    if (((const u64*)overlapped)[0] != kStatusPending) {
      if (read) *read = (u32)((const u64*)overlapped)[1];
      const u32 status = (u32)((const u64*)overlapped)[0];
      if (status == kStatusOk) return 1;
      trt_SetLastError(status_to_dos(status));
      return 0;
    }
    trt_SetLastError(kErrIoPending);
    return 0;
  }
  // Synchronous transact: write the request, then read one reply message.
  bool written = false;
  while (true) {
    End* cur = end_at_locked(pipe);
    if (!cur) { trt_SetLastError(kErrInvalidHandle); return 0; }
    u32 n = 0, err = 0;
    if (!written) {
      const int r = try_write_locked(*cur, in_buf, in_sz, &n, &err);
      if (r < 0) { trt_SetLastError(err); return 0; }
      if (r > 0) { written = true; after_change(lk); continue; }
    } else {
      const int r = try_read_locked(*cur, out_buf, out_sz, &n, &err);
      if (r < 0) { trt_SetLastError(err); return 0; }
      if (r > 0) {
        if (read) *read = n;
        after_change(lk);
        if (err != 0) { trt_SetLastError(err); return 0; }
        return 1;
      }
    }
    if (cur->nowait) { trt_SetLastError(kErrNoData); return 0; }
    g_cv.wait(lk);
  }
}

int TRT_STDCALL trt_CallNamedPipeW(const u16* pipe_name, void* in_buf,
                                   u32 in_size, void* out_buf, u32 out_size,
                                   u32* bytes_read, u32 timeout) {
  if (bytes_read) *bytes_read = 0;
  if (!pipe_name || !pipe_name[0]) {
    trt_SetLastError(kErrInvalidParameter);
    return 0;
  }
  if (!trt_WaitNamedPipeW(pipe_name, timeout)) return 0;
  void* handle = nullptr;
  // GENERIC_READ | GENERIC_WRITE, no overlapped flag (sync transact).
  if (!trt_pipe_try_open_client(pipe_name, 0xC0000000u, 0, &handle))
    return 0;
  if (handle == (void*)(uintptr_t)-1) return 0;  // error already set
  u32 mode = 0x2u;  // PIPE_READMODE_MESSAGE
  trt_SetNamedPipeHandleState(handle, &mode, nullptr, nullptr);
  const int ok = trt_TransactNamedPipe(handle, in_buf, in_size, out_buf,
                                       out_size, bytes_read, nullptr);
  trt_pipe_close(handle);
  return ok;  // last error already set by transact on failure
}

int TRT_STDCALL trt_CallNamedPipeA(const char* pipe_name, void* in_buf,
                                   u32 in_size, void* out_buf, u32 out_size,
                                   u32* bytes_read, u32 timeout) {
  if (!pipe_name) { trt_SetLastError(kErrInvalidParameter); return 0; }
  auto w = ascii_to_utf16(pipe_name);
  return trt_CallNamedPipeW(w.data(), in_buf, in_size, out_buf, out_size,
                            bytes_read, timeout);
}

// ---- info / state --------------------------------------------------------------
int TRT_STDCALL trt_GetNamedPipeInfo(void* pipe, u32* flags, u32* out_size,
                                     u32* in_size, u32* max_inst) {
  std::lock_guard<std::mutex> lk(g_mu);
  End* end = end_at_locked(pipe);
  if (!end || end->kind == Kind::Anon ||
      end->kind == Kind::MailslotServer || end->kind == Kind::MailslotClient) {
    trt_SetLastError(kErrInvalidHandle);
    return 0;
  }
  if (flags) {
    *flags = (end->kind == Kind::NamedServer ? 1u : 2u) |  // SERVER/CLIENT_END
             (end->core->message_type ? 4u : 0u);          // PIPE_TYPE_MESSAGE
  }
  if (out_size) *out_size = end->core->cap[0];
  if (in_size) *in_size = end->core->cap[1];
  if (max_inst) *max_inst = end->core->max_instances;
  return 1;
}

static int get_handle_state(void* h, u32* state, u32* inst, u32* max_cnt,
                            u32* timeout, void* user, u32 user_len,
                            bool wide) {
  std::lock_guard<std::mutex> lk(g_mu);
  End* end = end_at_locked(h);
  if (!end || end->kind == Kind::Anon ||
      end->kind == Kind::MailslotServer || end->kind == Kind::MailslotClient) {
    trt_SetLastError(kErrInvalidHandle);
    return 0;
  }
  if (state) {
    *state = (end->nowait ? 1u : 0u) |          // PIPE_NOWAIT
             (end->msg_read ? 2u : 0u);         // PIPE_READMODE_MESSAGE
  }
  if (inst) {
    u32 count = 0;
    auto it = g_named.find(end->core->name);
    if (it != g_named.end())
      for (auto& weak : it->second.instances)
        if (auto core = weak.lock(); core && core->end_open[0]) ++count;
    *inst = count;
  }
  if (max_cnt) *max_cnt = end->collect_count;
  if (timeout) *timeout = end->collect_timeout;
  if (user && user_len > 0) {
    // Same-process peer: no distinct user name to report.
    if (wide) ((u16*)user)[0] = 0;
    else ((char*)user)[0] = 0;
  }
  return 1;
}

int TRT_STDCALL trt_GetNamedPipeHandleStateW(void* h, u32* state, u32* inst,
                                             u32* max_cnt, u32* timeout,
                                             u16* user, u32 user_len) {
  return get_handle_state(h, state, inst, max_cnt, timeout, user, user_len,
                          true);
}

int TRT_STDCALL trt_GetNamedPipeHandleStateA(void* h, u32* state, u32* inst,
                                             u32* max_cnt, u32* timeout,
                                             char* user, u32 user_len) {
  return get_handle_state(h, state, inst, max_cnt, timeout, user, user_len,
                          false);
}

int TRT_STDCALL trt_SetNamedPipeHandleState(void* h, const u32* mode,
                                            const u32* max_cnt,
                                            const u32* timeout) {
  std::lock_guard<std::mutex> lk(g_mu);
  End* end = end_at_locked(h);
  if (!end || end->kind == Kind::MailslotServer ||
      end->kind == Kind::MailslotClient) {
    trt_SetLastError(kErrInvalidHandle);
    return 0;
  }
  if (mode) {
    // PIPE_READMODE_BYTE 0 / MESSAGE 2, PIPE_WAIT 0 / NOWAIT 1.
    if (*mode & ~0x3u) { trt_SetLastError(kErrInvalidParameter); return 0; }
    const bool msg = (*mode & 0x2u) != 0;
    if (msg && !end->core->message_type) {
      trt_SetLastError(kErrInvalidParameter);
      return 0;
    }
    end->msg_read = msg;
    end->nowait = (*mode & 0x1u) != 0;
  }
  if (max_cnt) end->collect_count = *max_cnt;
  if (timeout) end->collect_timeout = *timeout;
  return 1;
}

static int pipe_peer_id(void* pipe, u32* out, bool client, bool session) {
  if (!out) { trt_SetLastError(kErrInvalidParameter); return 0; }
  std::lock_guard<std::mutex> lk(g_mu);
  End* end = end_at_locked(pipe);
  if (!end || end->kind == Kind::Anon ||
      end->kind == Kind::MailslotServer || end->kind == Kind::MailslotClient) {
    trt_SetLastError(kErrInvalidHandle);
    return 0;
  }
  if (client && end->kind == Kind::NamedServer && !end->core->connected) {
    trt_SetLastError(kErrPipeNotConnected);
    return 0;
  }
  // Both ends are this process/session by construction.
  *out = session ? 1u : trt_GetCurrentProcessId();
  return 1;
}

int TRT_STDCALL trt_GetNamedPipeClientProcessId(void* pipe, u32* pid) {
  return pipe_peer_id(pipe, pid, true, false);
}
int TRT_STDCALL trt_GetNamedPipeServerProcessId(void* pipe, u32* pid) {
  return pipe_peer_id(pipe, pid, false, false);
}
int TRT_STDCALL trt_GetNamedPipeClientSessionId(void* pipe, u32* session_id) {
  return pipe_peer_id(pipe, session_id, true, true);
}
int TRT_STDCALL trt_GetNamedPipeServerSessionId(void* pipe, u32* session_id) {
  return pipe_peer_id(pipe, session_id, false, true);
}

// ---- mailslots -----------------------------------------------------------------
void* TRT_STDCALL trt_CreateMailslotW(const u16* name, u32 max_msg_size,
                                      u32 read_timeout, void* sec) {
  std::string key;
  const int parsed = name ? parse_mailslot_name(utf16_to_ascii(name), &key) : 0;
  if (parsed == 0) {
    trt_SetLastError(kErrInvalidParameter);
    return (void*)(uintptr_t)-1;
  }
  if (parsed < 0) {
    log_line("kernel32: CreateMailslotW remote name -> ERROR_BAD_NETPATH "
             "(cross-process mailslots parked)");
    trt_SetLastError(kErrBadNetpath);
    return (void*)(uintptr_t)-1;
  }
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_mailslots.find(key);
  if (it != g_mailslots.end()) {
    if (auto existing = it->second.lock(); existing && existing->end_open[0]) {
      trt_SetLastError(kErrAccessDenied);  // one server per mailslot name
      return (void*)(uintptr_t)-1;
    }
  }
  auto core = std::make_shared<PipeCore>();
  core->message_type = true;
  core->name = key;
  core->max_msg_size = max_msg_size;
  core->read_timeout = read_timeout;
  core->cap[0] = core->cap[1] = kMaxBuffer;  // mailslots do not flow-control
  core->end_open[0] = true;
  g_mailslots[key] = core;
  auto end = std::make_shared<End>();
  end->core = core;
  end->kind = Kind::MailslotServer;
  end->side = 0;
  end->can_read = true;
  end->msg_read = true;
  end->inherit = inherit_from_sec(sec);
  const u32 idx = alloc_end_locked(end);
  if (idx == 0xFFFFFFFFu) {
    trt_SetLastError(kErrNotEnoughMemory);
    return (void*)(uintptr_t)-1;
  }
  return handle_value(idx);
}

void* TRT_STDCALL trt_CreateMailslotA(const char* name, u32 max_msg_size,
                                      u32 read_timeout, void* sec) {
  if (!name) {
    trt_SetLastError(kErrInvalidParameter);
    return (void*)(uintptr_t)-1;
  }
  auto w = ascii_to_utf16(name);
  return trt_CreateMailslotW(w.data(), max_msg_size, read_timeout, sec);
}

int TRT_STDCALL trt_GetMailslotInfo(void* h, u32* max_msg_size,
                                    u32* next_size, u32* msg_count,
                                    u32* read_timeout) {
  std::lock_guard<std::mutex> lk(g_mu);
  End* end = end_at_locked(h);
  if (!end || end->kind != Kind::MailslotServer) {
    trt_SetLastError(kErrInvalidHandle);
    return 0;
  }
  PipeCore& core = *end->core;
  const Queue& q = core.queue[1];
  if (max_msg_size) *max_msg_size = core.max_msg_size;
  if (next_size)
    *next_size = q.msgs.empty() ? 0xFFFFFFFFu  // MAILSLOT_NO_MESSAGE
                                : (u32)q.msgs.front().remaining();
  if (msg_count) *msg_count = (u32)q.msgs.size();
  if (read_timeout) *read_timeout = core.read_timeout;
  return 1;
}

// ---- integration hooks ---------------------------------------------------------
int trt_pipe_is_handle(void* h) {
  std::lock_guard<std::mutex> lk(g_mu);
  return end_at_locked(h) ? 1 : 0;
}

int trt_pipe_close(void* h) {
  std::unique_lock<std::mutex> lk(g_mu);
  u32 idx = 0;
  End* end = end_at_locked(h, &idx);
  if (!end) return 0;
  if (end->refs > 1) {
    --end->refs;
    return 1;
  }
  end->closed = true;
  PipeCore& core = *end->core;
  if (end->kind == Kind::MailslotClient) {
    // Other client ends keep the slot fed; nothing to tear down.
  } else if (end->kind == Kind::MailslotServer) {
    core.end_open[0] = false;
    auto it = g_mailslots.find(core.name);
    if (it != g_mailslots.end() && it->second.lock() == end->core)
      g_mailslots.erase(it);
  } else {
    core.end_open[end->side] = false;
    if (end->kind == Kind::NamedClient && !end_stale_locked(*end)) {
      core.connected = false;  // server reads drain, then BROKEN_PIPE;
      core.end_open[1] = false;  // instance busy until Disconnect+Connect
    }
    if (end->kind == Kind::NamedServer) {
      core.connected = false;
      auto it = g_named.find(core.name);
      if (it != g_named.end()) {
        auto& inst = it->second.instances;
        inst.erase(std::remove_if(inst.begin(), inst.end(),
                                  [&](const std::weak_ptr<PipeCore>& w) {
                                    auto c = w.lock();
                                    return !c || c == end->core;
                                  }),
                   inst.end());
        if (inst.empty()) g_named.erase(it);
      }
    }
  }
  g_ends[idx].reset();
  after_change(lk);  // pending ops on this end cancel; peers see EOF/broken
  return 1;
}

u32 trt_pipe_bind_iocp(void* h, u64 port, u64 key) {
  std::lock_guard<std::mutex> lk(g_mu);
  End* end = end_at_locked(h);
  if (!end) return kErrInvalidHandle;
  if (end->iocp_port) return kErrInvalidParameter;
  end->iocp_port = port;
  end->iocp_key = key;
  return 0;
}

int trt_pipe_set_completion_modes(void* h, u8 flags, int* result_out) {
  std::lock_guard<std::mutex> lk(g_mu);
  End* end = end_at_locked(h);
  if (!end) return 0;
  end->completion_modes = flags;
  *result_out = 1;
  return 1;
}

int trt_pipe_cancel_io(void* h, void* overlapped, int this_thread_only,
                       int* result_out) {
  std::unique_lock<std::mutex> lk(g_mu);
  u32 idx = 0;
  if (!end_at_locked(h, &idx)) return 0;
  bool found = false;
  for (auto& op : g_pending) {
    if (op->end_idx != idx || op->cancelled) continue;
    if (overlapped && op->overlapped != overlapped) continue;
    if (this_thread_only && op->thread != std::this_thread::get_id())
      continue;
    op->cancelled = true;
    found = true;
    if (overlapped) break;
  }
  if (!found) {
    trt_SetLastError(1168);  // ERROR_NOT_FOUND
    *result_out = 0;
    return 1;
  }
  after_change(lk);  // pump completes cancelled ops with STATUS_CANCELLED
  *result_out = 1;
  return 1;
}

int trt_pipe_flush(void* h, int* result_out) {
  std::unique_lock<std::mutex> lk(g_mu);
  End* end = end_at_locked(h);
  if (!end) return 0;
  if (!end->can_write) {
    trt_SetLastError(kErrAccessDenied);
    *result_out = 0;
    return 1;
  }
  // FlushFileBuffers on a pipe waits until the peer has read everything
  // this end wrote (or the peer goes away).
  while (true) {
    End* cur = end_at_locked(h);
    if (!cur) { trt_SetLastError(kErrInvalidHandle); *result_out = 0; return 1; }
    if (cur->core->queue[cur->side].bytes == 0 || peer_gone_locked(*cur))
      break;
    g_cv.wait(lk);
  }
  *result_out = 1;
  return 1;
}

void* trt_pipe_dup(void* h, int inherit) {
  std::lock_guard<std::mutex> lk(g_mu);
  End* end = end_at_locked(h);
  if (!end) {
    trt_SetLastError(kErrInvalidHandle);
    return nullptr;
  }
  ++end->refs;
  end->inherit = inherit != 0;
  return h;  // same value, refcounted, like VFS file handles
}

int trt_pipe_get_handle_info(void* h, u32* flags_out) {
  std::lock_guard<std::mutex> lk(g_mu);
  End* end = end_at_locked(h);
  if (!end) return 0;
  if (flags_out) *flags_out = end->inherit ? 1u : 0u;  // HANDLE_FLAG_INHERIT
  return 1;
}

int trt_pipe_set_handle_info(void* h, u32 mask, u32 flags) {
  std::lock_guard<std::mutex> lk(g_mu);
  End* end = end_at_locked(h);
  if (!end) return 0;
  if (mask & 1u) end->inherit = (flags & 1u) != 0;
  // HANDLE_FLAG_PROTECT_FROM_CLOSE (2) is not enforced anywhere in the
  // bridge; recording it would be a lie, so it is accepted and ignored
  // exactly like the gap-file implementation for other handles.
  return 1;
}

}  // extern "C"

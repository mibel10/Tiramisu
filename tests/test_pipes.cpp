// tiramisu/tests/test_pipes.cpp
// In-process anonymous/named pipes + mailslots, standalone (no libtrt):
// the bridge translation unit is included directly and its runtime
// dependencies are stubbed, so the real entry points run exactly as a
// guest's IAT would call them (TRT_STDCALL = Win64 ABI).
#include "../src/trt/bridge_pipes.cpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// ---- stubs for the runtime services the bridge consumes --------------------
static thread_local u32 g_last_error = 0;
static std::atomic<int> g_events_signaled{0};
static std::atomic<int> g_iocp_packets{0};
static std::atomic<int> g_apcs{0};

extern "C" {
void TRT_STDCALL trt_SetLastError(u32 e) { g_last_error = e; }
u32 TRT_STDCALL trt_GetCurrentProcessId(void) { return 4242; }
int TRT_STDCALL trt_SetEvent(u64) { ++g_events_signaled; return 1; }
void trt_core_log(const char*) {}
void trt_queue_io_apc(void*, u64, u64, void*) { ++g_apcs; }
void trt_iocp_notify_io(u64, u64, u32, void*) { ++g_iocp_packets; }
void trt_publish_overlapped_result(void* overlapped, u32 status, u64 bytes) {
  u64* ov = (u64*)overlapped;
  ov[1] = bytes;
  __atomic_store_n(ov, (u64)status, __ATOMIC_RELEASE);
}
}

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { \
  printf("FAIL line %d: %s (lasterr=%u)\n", __LINE__, #c, g_last_error); \
  ++g_fail; } } while (0)

static std::vector<u16> W(const char* s) {
  std::vector<u16> out;
  for (; *s; ++s) out.push_back((u16)(u8)*s);
  out.push_back(0);
  return out;
}

// Synchronous ReadFile/WriteFile through the dispatch hook.
static int xfer(void* h, void* buf, u32 bytes, int is_write, u32* n) {
  int result = 0;
  u32 got = 0;
  const int handled = trt_pipe_xfer(h, buf, bytes, is_write, nullptr, nullptr,
                                    &result, &got);
  if (n) *n = got;
  return handled && result;
}
static int write_all(void* h, const char* s, u32* n = nullptr) {
  return xfer(h, (void*)s, (u32)strlen(s), 1, n);
}
static int read_some(void* h, char* buf, u32 bytes, u32* n) {
  return xfer(h, buf, bytes, 0, n);
}

static void test_anon() {
  void *rd = nullptr, *wr = nullptr;
  u64 sa[3] = {24, 0, 1};  // SECURITY_ATTRIBUTES, bInheritHandle=TRUE
  CHECK(trt_CreatePipe(&rd, &wr, sa, 64));
  CHECK(rd && wr && rd != wr);
  u32 flags = 0;
  CHECK(trt_pipe_get_handle_info(rd, &flags) && flags == 1);
  CHECK(trt_pipe_set_handle_info(rd, 1, 0));
  CHECK(trt_pipe_get_handle_info(rd, &flags) && flags == 0);

  u32 n = 0;
  CHECK(write_all(wr, "hello", &n) && n == 5);
  u32 avail = 0, peeked = 0, left = 99;
  char buf[32] = {};
  CHECK(trt_PeekNamedPipe(rd, buf, 3, &peeked, &avail, &left));
  CHECK(peeked == 3 && avail == 5 && memcmp(buf, "hel", 3) == 0);
  memset(buf, 0, sizeof(buf));
  CHECK(read_some(rd, buf, sizeof(buf), &n) && n == 5);
  CHECK(memcmp(buf, "hello", 5) == 0);

  // Write end closes: buffered data drains, then ERROR_BROKEN_PIPE.
  CHECK(write_all(wr, "bye"));
  CHECK(trt_pipe_close(wr));
  memset(buf, 0, sizeof(buf));
  CHECK(read_some(rd, buf, sizeof(buf), &n) && n == 3);
  CHECK(!read_some(rd, buf, sizeof(buf), &n) && g_last_error == 109);
  CHECK(trt_pipe_close(rd));
  CHECK(!trt_pipe_is_handle(rd));

  // Read end closes first: writes fail ERROR_BROKEN_PIPE.
  CHECK(trt_CreatePipe(&rd, &wr, nullptr, 0));
  CHECK(trt_pipe_close(rd));
  CHECK(!write_all(wr, "x") && g_last_error == 109);
  CHECK(trt_pipe_close(wr));
}

static void test_anon_blocking_and_dup() {
  void *rd = nullptr, *wr = nullptr;
  CHECK(trt_CreatePipe(&rd, &wr, nullptr, 64));  // 64-byte buffer
  std::string payload(200, 'a');
  std::atomic<bool> write_done{false};
  std::thread writer([&] {
    u32 n = 0;
    const int ok = xfer(wr, payload.data(), 200, 1, &n);
    write_done = ok && n == 200;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(!write_done);  // blocked on the full buffer
  char buf[256];
  u32 total = 0;
  while (total < 200) {
    u32 n = 0;
    CHECK(read_some(rd, buf, sizeof(buf), &n) && n > 0);
    total += n;
  }
  writer.join();
  CHECK(write_done);

  // DuplicateHandle: same value, refcounted close.
  void* dup = trt_pipe_dup(wr, 1);
  CHECK(dup == wr);
  CHECK(trt_pipe_close(wr));       // drops one ref, end stays open
  CHECK(write_all(dup, "z"));
  char c = 0;
  u32 n = 0;
  CHECK(read_some(rd, &c, 1, &n) && n == 1 && c == 'z');
  CHECK(trt_pipe_close(dup));
  CHECK(trt_pipe_close(rd));
}

static void test_named_message_transact() {
  auto name = W("\\\\.\\pipe\\tiramisu-test-echo");
  // No server yet: honest cross-process failure, not fake success.
  CHECK(!trt_WaitNamedPipeW(name.data(), 1) && g_last_error == 2);
  void* client = nullptr;
  CHECK(trt_pipe_try_open_client(name.data(), 0xC0000000u, 0, &client));
  CHECK(client == (void*)(uintptr_t)-1 && g_last_error == 2);

  // Duplex message pipe, one instance.
  void* server = trt_CreateNamedPipeW(name.data(), 3, 0x6 /*TYPE_MESSAGE|
      READMODE_MESSAGE*/, 1, 4096, 4096, 5000, nullptr);
  CHECK(server != (void*)(uintptr_t)-1);
  CHECK(trt_WaitNamedPipeW(name.data(), 1));
  u32 info_flags = 0, out_sz = 0, in_sz = 0, max_inst = 0;
  CHECK(trt_GetNamedPipeInfo(server, &info_flags, &out_sz, &in_sz, &max_inst));
  CHECK(info_flags == (1u | 4u) && max_inst == 1);

  std::thread echo([&] {
    char buf[64] = {};
    u32 n = 0;
    // Blocking read waits for the client claim + first message.
    if (read_some(server, buf, sizeof(buf), &n)) {
      xfer(server, buf, n, 1, &n);
    }
  });
  char reply[64] = {};
  u32 reply_n = 0;
  CHECK(trt_CallNamedPipeW(name.data(), (void*)"ping", 4, reply,
                           sizeof(reply), &reply_n, 5000));
  CHECK(reply_n == 4 && memcmp(reply, "ping", 4) == 0);
  echo.join();

  // CallNamedPipe's close left the instance disconnected: it stays busy
  // until the server Disconnect+Connect cycle, then a fresh client can
  // claim it and a second concurrent claim gets PIPE_BUSY.
  CHECK(trt_pipe_try_open_client(name.data(), 0xC0000000u, 0, &client));
  CHECK(client == (void*)(uintptr_t)-1 && g_last_error == 231);
  CHECK(trt_DisconnectNamedPipe(server));
  std::thread connector([&] { trt_ConnectNamedPipe(server, nullptr); });
  CHECK(trt_pipe_try_open_client(name.data(), 0xC0000000u, 0, &client));
  connector.join();
  CHECK(client != (void*)(uintptr_t)-1);
  CHECK(!trt_ConnectNamedPipe(server, nullptr) && g_last_error == 535);
  void* second = nullptr;
  CHECK(trt_pipe_try_open_client(name.data(), 0xC0000000u, 0, &second));
  CHECK(second == (void*)(uintptr_t)-1 && g_last_error == 231);
  u32 pid = 0;
  CHECK(trt_GetNamedPipeClientProcessId(server, &pid) && pid == 4242);
  CHECK(trt_GetNamedPipeServerProcessId(client, &pid) && pid == 4242);

  // Disconnect severs the client; the instance serves the next client.
  CHECK(write_all(client, "data"));
  CHECK(trt_DisconnectNamedPipe(server));
  char buf[16];
  u32 n = 0;
  CHECK(!read_some(client, buf, sizeof(buf), &n) && g_last_error == 109);
  CHECK(trt_pipe_close(client));
  std::thread connector2([&] { trt_ConnectNamedPipe(server, nullptr); });
  CHECK(trt_pipe_try_open_client(name.data(), 0xC0000000u, 0, &client));
  connector2.join();
  CHECK(client != (void*)(uintptr_t)-1);
  CHECK(write_all(client, "again"));
  memset(buf, 0, sizeof(buf));
  CHECK(read_some(server, buf, sizeof(buf), &n) && n == 5);
  CHECK(trt_pipe_close(client));
  CHECK(trt_pipe_close(server));
}

static void test_named_overlapped() {
  auto name = W("\\\\.\\pipe\\tiramisu-test-ovl");
  void* server = trt_CreateNamedPipeW(
      name.data(), 3u | 0x40000000u /*FILE_FLAG_OVERLAPPED*/, 0x2, 1, 4096,
      4096, 0, nullptr);
  CHECK(server != (void*)(uintptr_t)-1);
  CHECK(trt_pipe_bind_iocp(server, 0x1234, 0x77) == 0);
  CHECK(trt_pipe_bind_iocp(server, 0x1234, 0x77) == 87);  // already bound

  // Overlapped connect pends, then completes on client claim.
  u64 connect_ov[4] = {0, 0, 0, 0xABCD};  // hEvent = fake event handle
  const int events_before = g_events_signaled;
  CHECK(!trt_ConnectNamedPipe(server, connect_ov) && g_last_error == 997);
  CHECK(connect_ov[0] == 0x103);  // STATUS_PENDING
  void* client = nullptr;
  CHECK(trt_pipe_try_open_client(name.data(), 0xC0000000u, 0, &client));
  CHECK(client != (void*)(uintptr_t)-1);
  CHECK(connect_ov[0] == 0);  // completed
  CHECK(g_events_signaled > events_before);

  // Overlapped read pends with no data, completes on client write,
  // posts an IOCP packet, and reports through the overlapped struct.
  char buf[16] = {};
  u64 read_ov[4] = {0, 0, 0, 0};
  int result = -1;
  u32 n = 0;
  const int packets_before = g_iocp_packets;
  CHECK(trt_pipe_xfer(server, buf, sizeof(buf), 0, read_ov, nullptr,
                      &result, &n));
  CHECK(result == 0 && g_last_error == 997 && read_ov[0] == 0x103);
  CHECK(write_all(client, "async"));
  CHECK(read_ov[0] == 0 && read_ov[1] == 5);
  CHECK(memcmp(buf, "async", 5) == 0);
  CHECK(g_iocp_packets > packets_before);

  // CancelIoEx on a pending read completes it STATUS_CANCELLED.
  u64 cancel_ov[4] = {0, 0, 0, 0};
  CHECK(trt_pipe_xfer(server, buf, sizeof(buf), 0, cancel_ov, nullptr,
                      &result, &n));
  CHECK(result == 0 && g_last_error == 997);
  int cancel_result = 0;
  CHECK(trt_pipe_cancel_io(server, cancel_ov, 0, &cancel_result));
  CHECK(cancel_result == 1 && cancel_ov[0] == 0xC0000120u);
  CHECK(trt_pipe_cancel_io(server, cancel_ov, 0, &cancel_result));
  CHECK(cancel_result == 0 && g_last_error == 1168);  // ERROR_NOT_FOUND

  CHECK(trt_pipe_close(client));
  CHECK(trt_pipe_close(server));
}

static void test_nowait_and_state() {
  auto name = W("\\\\.\\pipe\\tiramisu-test-nowait");
  void* server = trt_CreateNamedPipeW(name.data(), 3, 0x1 /*PIPE_NOWAIT*/,
                                      1, 4096, 4096, 0, nullptr);
  CHECK(server != (void*)(uintptr_t)-1);
  CHECK(!trt_ConnectNamedPipe(server, nullptr) && g_last_error == 536);
  void* client = nullptr;
  CHECK(trt_pipe_try_open_client(name.data(), 0xC0000000u, 0, &client));
  char buf[8];
  u32 n = 0;
  CHECK(!read_some(server, buf, sizeof(buf), &n) && g_last_error == 232);
  // Message read mode on a byte-type pipe is invalid.
  u32 mode = 0x2;
  CHECK(!trt_SetNamedPipeHandleState(server, &mode, nullptr, nullptr));
  CHECK(g_last_error == 87);
  mode = 0;  // PIPE_WAIT | PIPE_READMODE_BYTE
  CHECK(trt_SetNamedPipeHandleState(server, &mode, nullptr, nullptr));
  u32 state = 99;
  CHECK(trt_GetNamedPipeHandleStateW(server, &state, nullptr, nullptr,
                                     nullptr, nullptr, 0));
  CHECK(state == 0);
  CHECK(trt_pipe_close(client));
  CHECK(trt_pipe_close(server));
}

static void test_mailslot() {
  auto name = W("\\\\.\\mailslot\\tiramisu-test-slot");
  void* slot = trt_CreateMailslotW(name.data(), 16, 0, nullptr);
  CHECK(slot != (void*)(uintptr_t)-1);
  // One server per name.
  CHECK(trt_CreateMailslotW(name.data(), 0, 0, nullptr) ==
        (void*)(uintptr_t)-1);
  CHECK(g_last_error == 5);
  // Remote mailslot: parked cross-process.
  auto remote = W("\\\\otherhost\\mailslot\\x");
  CHECK(trt_CreateMailslotW(remote.data(), 0, 0, nullptr) ==
        (void*)(uintptr_t)-1);
  CHECK(g_last_error == 53);

  void* writer = nullptr;
  CHECK(trt_pipe_try_open_client(name.data(), 0x40000000u, 0, &writer));
  CHECK(writer != (void*)(uintptr_t)-1);
  // Mailslot clients are write-only.
  void* reader = nullptr;
  CHECK(trt_pipe_try_open_client(name.data(), 0x80000000u, 0, &reader));
  CHECK(reader == (void*)(uintptr_t)-1 && g_last_error == 5);

  CHECK(write_all(writer, "one"));
  CHECK(write_all(writer, "two!"));
  // Oversize message (> max 16) is refused, not truncated.
  CHECK(!write_all(writer, "0123456789abcdefg") && g_last_error == 230);

  u32 max_msg = 0, next = 0, count = 0, timeout = 99;
  CHECK(trt_GetMailslotInfo(slot, &max_msg, &next, &count, &timeout));
  CHECK(max_msg == 16 && next == 3 && count == 2 && timeout == 0);

  // Too-small buffer: message stays queued whole.
  char small[2];
  u32 n = 0;
  CHECK(!read_some(slot, small, sizeof(small), &n) && g_last_error == 122);
  char buf[32] = {};
  CHECK(read_some(slot, buf, sizeof(buf), &n) && n == 3);
  CHECK(memcmp(buf, "one", 3) == 0);
  memset(buf, 0, sizeof(buf));
  CHECK(read_some(slot, buf, sizeof(buf), &n) && n == 4);
  CHECK(trt_GetMailslotInfo(slot, nullptr, &next, &count, nullptr));
  CHECK(next == 0xFFFFFFFFu && count == 0);

  // Read timeout 0: empty slot read fails instead of blocking forever.
  CHECK(!read_some(slot, buf, sizeof(buf), &n) && g_last_error == 121);

  CHECK(trt_pipe_close(writer));
  CHECK(trt_pipe_close(slot));
  // After the server closes, client opens fail by name.
  CHECK(trt_pipe_try_open_client(name.data(), 0x40000000u, 0, &writer));
  CHECK(writer == (void*)(uintptr_t)-1 && g_last_error == 2);
}

static void test_named_depth() {
  // Remote (cross-process) names fail honestly by name, never fake-open.
  auto remote = W("\\\\otherhost\\pipe\\discord-ipc-0");
  CHECK(trt_CreateNamedPipeW(remote.data(), 3, 0, 1, 0, 0, 0, nullptr) ==
        (void*)(uintptr_t)-1 && g_last_error == 53);
  CHECK(!trt_WaitNamedPipeW(remote.data(), 1) && g_last_error == 53);
  void* client = nullptr;
  CHECK(trt_pipe_try_open_client(remote.data(), 0xC0000000u, 0, &client));
  CHECK(client == (void*)(uintptr_t)-1 && g_last_error == 53);

  // A-variants + FIRST_PIPE_INSTANCE + multi-instance + direction.
  const char* aname = "\\\\.\\pipe\\tiramisu-test-depth";
  void* s1 = trt_CreateNamedPipeA(aname, 3u | 0x00080000u, 0x6, 2, 4096,
                                  4096, 0, nullptr);
  CHECK(s1 != (void*)(uintptr_t)-1);
  CHECK(trt_CreateNamedPipeA(aname, 3u | 0x00080000u, 0x6, 2, 4096, 4096,
                             0, nullptr) == (void*)(uintptr_t)-1 &&
        g_last_error == 5);
  void* s2 = trt_CreateNamedPipeA(aname, 3, 0x6, 2, 4096, 4096, 0, nullptr);
  CHECK(s2 != (void*)(uintptr_t)-1);
  CHECK(trt_CreateNamedPipeA(aname, 3, 0x6, 2, 4096, 4096, 0, nullptr) ==
        (void*)(uintptr_t)-1 && g_last_error == 231);  // max_instances=2
  CHECK(trt_WaitNamedPipeA(aname, 1));
  void *c1 = nullptr, *c2 = nullptr;
  auto wname = W(aname);
  CHECK(trt_pipe_try_open_client(wname.data(), 0xC0000000u, 0, &c1) &&
        c1 != (void*)(uintptr_t)-1);
  CHECK(trt_pipe_try_open_client(wname.data(), 0xC0000000u, 0, &c2) &&
        c2 != (void*)(uintptr_t)-1);
  // Both instances claimed: WaitNamedPipe times out (busy, not missing).
  CHECK(!trt_WaitNamedPipeW(wname.data(), 30) && g_last_error == 121);

  // Message boundaries: partial read -> ERROR_MORE_DATA, remainder kept;
  // Peek reports avail + bytes-left-in-message without consuming.
  u32 mode = 0x2;
  CHECK(trt_SetNamedPipeHandleState(c1, &mode, nullptr, nullptr));
  CHECK(write_all(s1, "0123456789"));
  char buf[16] = {};
  u32 n = 0, peeked = 0, avail = 0, left = 0;
  CHECK(trt_PeekNamedPipe(c1, buf, 4, &peeked, &avail, &left));
  CHECK(peeked == 4 && avail == 10 && left == 6);
  memset(buf, 0, sizeof(buf));
  CHECK(!read_some(c1, buf, 4, &n) && n == 4 && g_last_error == 234);
  CHECK(memcmp(buf, "0123", 4) == 0);
  memset(buf, 0, sizeof(buf));
  CHECK(read_some(c1, buf, sizeof(buf), &n) && n == 6);
  CHECK(memcmp(buf, "456789", 6) == 0);

  // Direct TransactNamedPipe (message mode) against an echo thread.
  std::thread echo([&] {
    char b[32] = {};
    u32 m = 0;
    if (read_some(s1, b, sizeof(b), &m)) xfer(s1, b, m, 1, &m);
  });
  char reply[32] = {};
  u32 reply_n = 0;
  CHECK(trt_TransactNamedPipe(c1, (void*)"req", 3, reply, sizeof(reply),
                              &reply_n, nullptr));
  CHECK(reply_n == 3 && memcmp(reply, "req", 3) == 0);
  echo.join();
  CHECK(trt_pipe_close(c1));
  CHECK(trt_pipe_close(c2));
  CHECK(trt_pipe_close(s1));
  CHECK(trt_pipe_close(s2));

  // Inbound-only server: client write access is denied, read-only claim ok;
  // transact on a byte-mode pipe is ERROR_BAD_PIPE.
  auto iname = W("\\\\.\\pipe\\tiramisu-test-inbound");
  void* isrv = trt_CreateNamedPipeW(iname.data(), 1, 0, 1, 4096, 4096, 0,
                                    nullptr);
  CHECK(isrv != (void*)(uintptr_t)-1);
  void* ic = nullptr;
  CHECK(trt_pipe_try_open_client(iname.data(), 0xC0000000u, 0, &ic));
  CHECK(ic == (void*)(uintptr_t)-1 && g_last_error == 5);
  CHECK(trt_pipe_try_open_client(iname.data(), 0x40000000u, 0, &ic));
  CHECK(ic != (void*)(uintptr_t)-1);
  CHECK(!trt_TransactNamedPipe(ic, (void*)"x", 1, buf, sizeof(buf), &n,
                               nullptr) && g_last_error == 230);
  CHECK(write_all(ic, "in"));
  memset(buf, 0, sizeof(buf));
  CHECK(read_some(isrv, buf, sizeof(buf), &n) && n == 2);
  CHECK(trt_pipe_close(ic));
  CHECK(trt_pipe_close(isrv));
}

static void test_overlapped_partial_write_total() {
  // Byte-mode overlapped write larger than the queue: pends partway, and
  // the completion must report the WHOLE byte count, not the last chunk.
  auto name = W("\\\\.\\pipe\\tiramisu-test-ovlwrite");
  void* server = trt_CreateNamedPipeW(name.data(), 3u | 0x40000000u, 0, 1,
                                      64, 64, 0, nullptr);
  CHECK(server != (void*)(uintptr_t)-1);
  void* client = nullptr;
  CHECK(trt_pipe_try_open_client(name.data(), 0xC0000000u, 0, &client));
  CHECK(client != (void*)(uintptr_t)-1);
  std::string payload(200, 'b');
  u64 ov[4] = {0, 0, 0, 0};
  int result = -1;
  u32 n = 0;
  CHECK(trt_pipe_xfer(server, payload.data(), 200, 1, ov, nullptr,
                      &result, &n));
  CHECK(result == 0 && g_last_error == 997 && ov[0] == 0x103);
  char buf[256];
  u32 total = 0;
  while (total < 200) {
    u32 m = 0;
    CHECK(read_some(client, buf, sizeof(buf), &m) && m > 0);
    total += m;
  }
  CHECK(ov[0] == 0 && ov[1] == 200);
  CHECK(trt_pipe_close(client));
  CHECK(trt_pipe_close(server));
}

int main() {
  test_anon();
  test_anon_blocking_and_dup();
  test_named_message_transact();
  test_named_overlapped();
  test_nowait_and_state();
  test_mailslot();
  test_named_depth();
  test_overlapped_partial_write_total();
  if (g_fail) {
    printf("test_pipes: %d FAILURES\n", g_fail);
    return 1;
  }
  printf("test_pipes: all checks passed\n");
  return 0;
}

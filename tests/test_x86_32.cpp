// tiramisu/tests/test_x86_32.cpp
// Gate for the clean-room x86-32 interpreter: execute REAL 32-bit machine
// code (hand-encoded from the public opcode map) and a named trap.
#include "../src/trt/x86_32.h"

#include <cstdio>
#include <cstring>

static int fails = 0;
#define CHECK(c, m) do { if (!(c)) { ++fails; printf("  FAIL: %s (line %d)\n", m, __LINE__); } } while (0)

static trt_x86_ctx make_ctx(u8* code, size_t n, u32 va) {
  static u8 mem[256];
  memset(mem, 0, sizeof(mem));
  memcpy(mem, code, n);
  trt_x86_ctx c{};
  c.mem = mem; c.mem_va = va; c.mem_size = sizeof(mem);
  c.eip = va;
  c.r[X86_ESP] = va + 252;  // 4-byte aligned stack, clear of the code
  return c;
}

static int trap_stop(trt_x86_ctx*, u32, void*) { return 42; }

int main() {
  // mov eax,5 ; mov ecx,3 ; add eax,ecx ; hlt
  u8 add_code[] = {0xb8,5,0,0,0, 0xb9,3,0,0,0, 0x01,0xc8, 0xf4};
  {
    auto c = make_ctx(add_code, sizeof(add_code), 0x1000);
    CHECK(trt_x86_run(&c, 64) == 0, "arithmetic guest halted");
    CHECK(c.r[X86_EAX] == 8, "add produced 8 in eax");
  }

  // mov eax,0 ; mov ecx,3 ; add eax,1 ; sub ecx,1 ; jne -8 ; hlt
  u8 loop_code[] = {0xb8,0,0,0,0, 0xb9,3,0,0,0, 0x83,0xc0,1,
                    0x83,0xe9,1, 0x75,0xf8, 0xf4};
  {
    auto c = make_ctx(loop_code, sizeof(loop_code), 0x2000);
    CHECK(trt_x86_run(&c, 256) == 0, "loop guest halted");
    CHECK(c.r[X86_EAX] == 3 && c.r[X86_ECX] == 0, "loop ran exactly 3 times");
  }

  // mov eax,1 ; call +5 ; add eax,2 ; hlt ; nop ; add eax,3 ; ret
  u8 call_code[] = {0xb8,1,0,0,0, 0xe8,5,0,0,0, 0x83,0xc0,2, 0xf4,
                    0x90, 0x83,0xc0,3, 0xc3};
  {
    auto c = make_ctx(call_code, sizeof(call_code), 0x3000);
    CHECK(trt_x86_run(&c, 64) == 0, "call/ret guest halted");
    CHECK(c.r[X86_EAX] == 6, "call/ret reached the callee and returned");
  }

  // Unsupported opcode must be a NAMED stop, never a silent success.
  u8 bad_code[] = {0x0f,0x0b, 0xf4};  // ud2
  {
    auto c = make_ctx(bad_code, sizeof(bad_code), 0x4000);
    CHECK(trt_x86_run(&c, 16) == 2 && c.stop_code == 0x4000,
          "unsupported opcode stops named at its address");
  }

  // EIP outside the window routes to the trap callback.
  {
    auto c = make_ctx(add_code, sizeof(add_code), 0x5000);
    c.eip = 0x9000;
    c.trap = &trap_stop;
    CHECK(trt_x86_run(&c, 16) == 1 && c.stop_code == 42,
          "out-of-window EIP takes the named trap path");
  }

  // rdtsc (0f 31) then hlt.
  {
    u8 code[] = {0x0f,0x31, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0x6000);
    CHECK(trt_x86_run(&c, 16) == 0, "rdtsc guest halted");
  }
  // movzx eax, byte [0x6200] where the byte is 0x80 -> 0x00000080.
  {
    u8 code[] = {0x0f,0xb6,0x05,0x80,0x61,0x00,0x00, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0x6100);
    // place the immediate at relative offset 0x100 in the ctx window
    // (make_ctx zeroes the window; write through the public helper)
    u8 val = 0x80;
    trt_x86_mem_write(&c, 0x6180, 1, &val);
    CHECK(trt_x86_run(&c, 16) == 0 && c.r[X86_EAX] == 0x80,
          "movzx zero-extended a real memory byte");
  }
  // shl eax,3: mov eax,1 ; c1 e0 03 ; hlt -> eax=8.
  {
    u8 code[] = {0xb8,1,0,0,0, 0xc1,0xe0,3, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0x7000);
    CHECK(trt_x86_run(&c, 16) == 0 && c.r[X86_EAX] == 8,
          "immediate shift produced 8");
  }
  // mov al,0x42 ; hlt -> eax low byte 0x42.
  {
    u8 code[] = {0xb0,0x42, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0x8000);
    CHECK(trt_x86_run(&c, 16) == 0 && (c.r[X86_EAX] & 0xff) == 0x42,
          "8-bit immediate mov wrote AL");
  }
  // loop: mov ecx,3 ; loop -2 ; hlt -> ecx=0.
  {
    u8 code[] = {0xb9,3,0,0,0, 0xe2,0xfe, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0x9000);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_ECX] == 0,
          "loop decremented ECX to zero and exited");
  }

  // 0x66 operand-size prefix: mov ax,imm16 preserves the upper half of eax.
  {
    u8 code[] = {0xb8,0x00,0x00,0xff,0xff, 0x66,0xb8,0x34,0x12, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xa000);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_EAX] == 0xffff1234u,
          "66h prefix wrote only AX (upper EAX preserved)");
  }
  // 66 89 /r: mov word [mem], ax via a 16-bit memory write.
  {
    u8 code[] = {0x66,0x89,0x05,0x80,0xa1,0x00,0x00, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xa100);
    c.r[X86_EAX] = 0xffff5678u;
    CHECK(trt_x86_run(&c, 32) == 0, "66h word memory write halted");
    u16 w = 0; trt_x86_mem_read(&c, 0xa180, 2, &w);
    CHECK(w == 0x5678, "66h prefix wrote exactly 2 bytes to memory");
  }

  // SSE: movups load from 0xa080 -> xmm0 -> store at 0xa100.
  {
    u8 code[] = {0x0f,0x10,0x05,0x80,0xa0,0x00,0x00,
                 0x0f,0x11,0x05,0x60,0xa0,0x00,0x00, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xa000);
    const u32 src[4] = {1, 2, 3, 4};
    trt_x86_mem_write(&c, 0xa080, 16, src);
    CHECK(trt_x86_run(&c, 32) == 0, "SSE movups guest halted");
    u32 dst[4] = {};
    trt_x86_mem_read(&c, 0xa060, 16, dst);
    CHECK(dst[0] == 1 && dst[1] == 2 && dst[2] == 3 && dst[3] == 4,
          "SSE movups moved 16 bytes through xmm0");
  }

  // Flag semantics: ADD carry-out drives JB (0xFFFFFFFF + 1 wraps, CF=1).
  {
    u8 code[] = {0xb8,0xff,0xff,0xff,0xff, 0xbb,0,0,0,0, 0x83,0xc0,0x01,
                 0x72,0x06, 0xbb,0xee,0xee,0xee,0xee, 0xf4, 0xbb,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xb000);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_EBX] == 1,
          "jb taken after ADD carry-out");
  }
  // JA is unsigned-above (0x77): -1 > 1 unsigned, taken.
  {
    u8 code[] = {0xb8,0xff,0xff,0xff,0xff, 0xbb,0,0,0,0, 0x83,0xf8,0x01,
                 0x77,0x06, 0xbb,0xee,0xee,0xee,0xee, 0xf4, 0xbb,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xb100);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_EBX] == 1,
          "ja taken for unsigned -1 > 1");
  }
  // JG is signed-greater (0x7f): 5 > 3, taken.
  {
    u8 code[] = {0xb8,5,0,0,0, 0xbb,0,0,0,0, 0x83,0xf8,0x03,
                 0x7f,0x06, 0xbb,0xee,0xee,0xee,0xee, 0xf4, 0xbb,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xb200);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_EBX] == 1,
          "jg taken for signed 5 > 3");
  }
  // JBE (0x76): 3 <= 5 unsigned, taken.
  {
    u8 code[] = {0xb8,3,0,0,0, 0xbb,0,0,0,0, 0x83,0xf8,0x05,
                 0x76,0x06, 0xbb,0xee,0xee,0xee,0xee, 0xf4, 0xbb,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xb300);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_EBX] == 1,
          "jbe taken for 3 <= 5 unsigned");
  }
  // JO (0x70): 0x7fffffff + 1 overflows signed, taken.
  {
    u8 code[] = {0xb8,0xff,0xff,0xff,0x7f, 0xbb,0,0,0,0, 0x83,0xc0,0x01,
                 0x70,0x06, 0xbb,0xee,0xee,0xee,0xee, 0xf4, 0xbb,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xb400);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_EBX] == 1,
          "jo taken after signed ADD overflow");
  }
  // JS (0x78): TEST sets SF from 0x80000000, taken.
  {
    u8 code[] = {0xb8,0,0,0,0x80, 0xbb,0,0,0,0, 0x85,0xc0,
                 0x78,0x06, 0xbb,0xee,0xee,0xee,0xee, 0xf4, 0xbb,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xb500);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_EBX] == 1,
          "js taken when SF set");
  }
  // JP (0x7a): TEST of 3 (even parity in low byte) sets PF, taken.
  {
    u8 code[] = {0xb8,3,0,0,0, 0xbb,0,0,0,0, 0x85,0xc0,
                 0x7a,0x06, 0xbb,0xee,0xee,0xee,0xee, 0xf4, 0xbb,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xb600);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_EBX] == 1,
          "jp taken on even parity");
  }
  // INC preserves CF: ADD sets CF=1, INC EBX must not clear it (JB taken).
  {
    u8 code[] = {0xb8,0xff,0xff,0xff,0xff, 0xbb,0,0,0,0, 0x83,0xc0,0x01,
                 0x43, 0x72,0x06, 0xbb,0xee,0xee,0xee,0xee, 0xf4,
                 0xbb,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xb700);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_EBX] == 1,
          "inc preserved CF (jb taken)");
  }
  // DEC overflow sets OF: 0x80000000 - 1 wraps signed, JO taken.
  {
    u8 code[] = {0xb8,0,0,0,0x80, 0xbb,0,0,0,0, 0x48,
                 0x70,0x06, 0xbb,0xee,0xee,0xee,0xee, 0xf4, 0xbb,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xb800);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_EBX] == 1,
          "dec set OF at INT_MIN (jo taken)");
  }

  // 8-bit ADD carry: mov al,0xff; mov bl,1; mov ecx,0; add al,bl; jb taken.
  {
    u8 code[] = {0xb0,0xff, 0xb3,0x01, 0xb9,0,0,0,0, 0x00,0xd8,
                 0x72,0x06, 0xb9,0xee,0xee,0xee,0xee, 0xf4, 0xb9,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xc000);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_ECX] == 1,
          "8-bit add set CF (jb taken)");
  }
  // 8-bit ADD sign: 0x7f + 1 = 0x80 sets SF (bit 7), JS taken.
  {
    u8 code[] = {0xb0,0x7f, 0xb3,0x01, 0xb9,0,0,0,0, 0x00,0xd8,
                 0x78,0x06, 0xb9,0xee,0xee,0xee,0xee, 0xf4, 0xb9,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xc100);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_ECX] == 1,
          "8-bit add set SF (js taken)");
  }
  // 8-bit CMP overflow: 0x80 - 1 sets OF, JO taken.
  {
    u8 code[] = {0xb0,0x80, 0xb3,0x01, 0xb9,0,0,0,0, 0x38,0xd8,
                 0x70,0x06, 0xb9,0xee,0xee,0xee,0xee, 0xf4, 0xb9,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xc200);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_ECX] == 1,
          "8-bit cmp set OF (jo taken)");
  }
  // ADC r8 honors carry-in: preset CF=1 via 32-bit overflow, then
  // mov al,0xff; mov bl,0; adc al,bl -> al=0, CF=1 (JB taken).
  {
    u8 code[] = {0xb8,0xff,0xff,0xff,0xff, 0xb9,0,0,0,0, 0x83,0xc0,0x01,
                 0xb0,0xff, 0xb3,0x00, 0x10,0xd8,
                 0x72,0x06, 0xb9,0xee,0xee,0xee,0xee, 0xf4, 0xb9,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xc300);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_ECX] == 1 &&
          (c.r[X86_EAX] & 0xff) == 0,
          "adc r8 consumed carry-in and set CF");
  }
  // SBB r8 honors borrow-in: preset CF=1, then mov al,0; mov bl,0;
  // sbb al,bl -> al=0xff, CF=1 (JB taken).
  {
    u8 code[] = {0xb8,0xff,0xff,0xff,0xff, 0xb9,0,0,0,0, 0x83,0xc0,0x01,
                 0xb0,0x00, 0xb3,0x00, 0x18,0xd8,
                 0x72,0x06, 0xb9,0xee,0xee,0xee,0xee, 0xf4, 0xb9,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xc400);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_ECX] == 1 &&
          (c.r[X86_EAX] & 0xff) == 0xff,
          "sbb r8 consumed borrow-in and set CF");
  }
  // SUB r8 borrow: 0 - 1 sets CF, JB taken.
  {
    u8 code[] = {0xb0,0x00, 0xb3,0x01, 0xb9,0,0,0,0, 0x28,0xd8,
                 0x72,0x06, 0xb9,0xee,0xee,0xee,0xee, 0xf4, 0xb9,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xc500);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_ECX] == 1,
          "8-bit sub set CF (jb taken)");
  }
  // AND r8 parity: 3 & 3 = 3 (even parity) sets PF, JP taken.
  {
    u8 code[] = {0xb0,0x03, 0xb3,0x03, 0xb9,0,0,0,0, 0x20,0xd8,
                 0x7a,0x06, 0xb9,0xee,0xee,0xee,0xee, 0xf4, 0xb9,1,0,0,0, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xc600);
    CHECK(trt_x86_run(&c, 32) == 0 && c.r[X86_ECX] == 1,
          "8-bit and set PF (jp taken)");
  }

  // movzx eax, bl (0f b6 c3) with ebx=0x12345678 -> eax=0x78 (low byte only).
  {
    u8 code[] = {0xbb,0x78,0x56,0x34,0x12, 0x0f,0xb6,0xc3, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xd000);
    CHECK(trt_x86_run(&c, 16) == 0 && c.r[X86_EAX] == 0x78,
          "movzx reg extracted only the low byte");
  }
  // movsx eax, bx (0f bf c3) with ebx=0x12348000 -> eax=0xffff8000.
  {
    u8 code[] = {0xbb,0x00,0x80,0x34,0x12, 0x0f,0xbf,0xc3, 0xf4};
    auto c = make_ctx(code, sizeof(code), 0xd100);
    CHECK(trt_x86_run(&c, 16) == 0 && c.r[X86_EAX] == 0xffff8000u,
          "movsx reg sign-extended only the low word");
  }

  printf("  result: %s\n", fails ? "FAIL" : "ALL PASS");
  return fails ? 1 : 0;
}

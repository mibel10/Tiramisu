// tiramisu/tests/test_d3dx9_effect.cpp
// D3DX9 effects / effect compiler / pool / constant tables (Wine
// dlls/d3dx9_36/effect.c + shader.c): the guest parses a real .fx through
// the IAT, round-trips parameters, applies pass states to a recording
// device, shares a pooled parameter, round-trips the compiler, reads the
// effect file this test writes, parses/uploads a byte-exact CTAB, and
// loads a synthetic binary .fxo (parameters, sampler, techniques, every
// pass-state family, embedded shader bytecode with CTAB + preshader
// constant upload, malformed variants rejected).
// Returns a bitmask. Must FAIL on the old bridge and PASS on the new one.
#include "../src/trt/trt.h"
#include "d3dx_fixture.h"
#include "../src/trt/bridge_d3dx9.h"
#include "../src/trt/bridge_d3d9.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <string>
#include <vector>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_d3dx9(void);
}

namespace {

struct extent { void* base; size_t len; };
extent g_extents[16];
int g_extent_count = 0;

void* linux_alloc(size_t bytes, u64 preferred_base) {
  void* p = nullptr;
  if (preferred_base) {
    p = mmap((void*)(uintptr_t)preferred_base, bytes, PROT_READ | PROT_WRITE,
             MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
  if (!p || p == MAP_FAILED)
    p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  if (g_extent_count < 16) {
    g_extents[g_extent_count].base = p;
    g_extents[g_extent_count].len = bytes;
    ++g_extent_count;
  }
  return p;
}
int linux_protect(void* base, size_t bytes, unsigned prot) {
  int p = 0;
  if (prot & TRT_PROT_R) p |= PROT_READ;
  if (prot & TRT_PROT_W) p |= PROT_WRITE;
  if (prot & TRT_PROT_X) p |= PROT_EXEC;
  const size_t page = (size_t)sysconf(_SC_PAGESIZE);
  const uintptr_t b = (uintptr_t)base & ~(uintptr_t)(page - 1);
  const size_t len = ((uintptr_t)base + bytes - b + page - 1) & ~(uintptr_t)(page - 1);
  return mprotect((void*)b, len, p);
}
void linux_release(void* base, size_t) {
  for (int i = 0; i < g_extent_count; ++i)
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
}
void linux_log(const char* line) { printf("  [trt] %s\n", line); }

u8* read_file(const char* path, size_t* size) {
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  u8* buf = (u8*)malloc((size_t)n);
  const size_t got = fread(buf, 1, (size_t)n, f);
  fclose(f);
  *size = got;
  return buf;
}

u64 win64_call(void* fn, u64 a, u64 b, u64 c) {
  u64 args[3] = {a, b, c};
  u64 ret;
  asm volatile(
    "movq %[a0], %%rcx\n"
    "movq %[a1], %%rdx\n"
    "movq %[a2], %%r8\n"
    "subq $48, %%rsp\n"
    "call *%[fn]\n"
    "addq $48, %%rsp\n"
    : "=a"(ret)
    : [a0] "m"(args[0]), [a1] "m"(args[1]), [a2] "m"(args[2]),
      [fn] "r"(fn)
    : "rcx", "rdx", "r8", "r9", "r10", "r11",
      "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "memory", "cc");
  return ret;
}

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

// ---- synthetic binary .fxo fixture ---------------------------------------
// Built byte by byte: pool of type descriptions/strings/values, parameter
// and technique/pass/state tables, small objects (texture name, string,
// annotation text, vertex shader bytecode) and large resources (parameter
// references, a preshader expression, inline pixel shader bytecode).
namespace fxo {

using std::string;
using std::vector;

struct Buf {
  vector<u8> b;
  u32 size() const { return (u32)b.size(); }
  void u32v(u32 v) {
    b.push_back((u8)v); b.push_back((u8)(v >> 8));
    b.push_back((u8)(v >> 16)); b.push_back((u8)(v >> 24));
  }
  void u16v(u32 v) { b.push_back((u8)v); b.push_back((u8)(v >> 8)); }
  void f32v(float f) { u32 v; memcpy(&v, &f, 4); u32v(v); }
  void bytes(const void* p, size_t n) {
    const u8* c = (const u8*)p;
    b.insert(b.end(), c, c + n);
  }
  void pad4() { while (b.size() % 4) b.push_back(0); }
};

struct Pool {
  Buf buf;
  Pool() { buf.u32v(0); }  // offset 0 is the null string
  u32 str(const char* s) {
    const u32 off = buf.size();
    const u32 len = (u32)strlen(s) + 1;
    buf.u32v(len);
    buf.bytes(s, len);
    buf.pad4();
    return off;
  }
  // Type description: type, class, name, semantic, elements, dimensions.
  u32 type(u32 type, u32 cls, const char* name, const char* semantic,
           u32 elements, u32 first, u32 second) {
    const u32 name_off = name ? str(name) : 0;
    const u32 sem_off = semantic ? str(semantic) : 0;
    const u32 off = buf.size();
    buf.u32v(type); buf.u32v(cls); buf.u32v(name_off); buf.u32v(sem_off);
    buf.u32v(elements);
    if (cls != 4) { buf.u32v(first); buf.u32v(second); }
    return off;
  }
  u32 words(const u32* w, u32 n) {
    const u32 off = buf.size();
    for (u32 i = 0; i < n; ++i) buf.u32v(w[i]);
    return off;
  }
  u32 floats(const float* f, u32 n) {
    const u32 off = buf.size();
    for (u32 i = 0; i < n; ++i) buf.f32v(f[i]);
    return off;
  }
  u32 word(u32 w) { return words(&w, 1); }
};

struct Const {
  const char* name;
  u32 regset, regidx, regcnt, cls, type, rows, cols, elements;
};

vector<u8> ctab(const vector<Const>& consts, u32 version,
                const char* target) {
  Buf out;
  const u32 infos = 28;
  const u32 types = infos + (u32)consts.size() * 20;
  u32 strings = types + (u32)consts.size() * 16;
  vector<u32> name_off;
  Buf tail;
  const auto add_str = [&](const char* s) {
    const u32 off = strings + tail.size();
    tail.bytes(s, strlen(s) + 1);
    return off;
  };
  const u32 creator = add_str("TiramisuTest");
  const u32 target_off = add_str(target);
  for (size_t i = 0; i < consts.size(); ++i)
    name_off.push_back(add_str(consts[i].name));
  out.u32v(28); out.u32v(creator); out.u32v(version);
  out.u32v((u32)consts.size()); out.u32v(infos); out.u32v(0);
  out.u32v(target_off);
  for (size_t i = 0; i < consts.size(); ++i) {
    const Const& c = consts[i];
    out.u32v(name_off[i]);
    out.u16v(c.regset); out.u16v(c.regidx); out.u16v(c.regcnt); out.u16v(0);
    out.u32v(types + (u32)i * 16);
    out.u32v(0);
  }
  for (size_t i = 0; i < consts.size(); ++i) {
    const Const& c = consts[i];
    out.u16v(c.cls); out.u16v(c.type); out.u16v(c.rows); out.u16v(c.cols);
    out.u16v(c.elements); out.u16v(0); out.u32v(0);
  }
  out.bytes(tail.b.data(), tail.b.size());
  out.pad4();
  return out.b;
}

void comment(Buf* code, u32 fourcc, const vector<u8>& payload) {
  code->u32v(((u32)(payload.size() / 4) + 1) << 16 | 0xfffeu);
  code->u32v(fourcc);
  code->bytes(payload.data(), payload.size());
}

// Preshader computing out[dest] = g_scale * factor.
vector<u8> preshader(float factor, u32 dest, bool bad_opcode) {
  Buf blob;
  blob.u32v(0x46580200u);
  vector<Const> in;
  in.push_back({"g_scale", 2, 0, 1, 0, 3, 1, 1, 1});
  comment(&blob, 0x42415443u, ctab(in, 0x46580200u, ""));
  Buf clit;
  clit.u32v(1);
  const double d = factor;
  clit.bytes(&d, 8);
  comment(&blob, 0x54494c43u, clit.b);
  Buf fxlc;
  fxlc.u32v(1);  // one instruction
  fxlc.u32v((bad_opcode ? 0x3010u : 0x2050u) << 16 | 1u);  // MUL, 1 element
  fxlc.u32v(2);  // operand count - 1
  fxlc.u32v(0); fxlc.u32v(2); fxlc.u32v(0);     // source: input scalar 0
  fxlc.u32v(0); fxlc.u32v(1); fxlc.u32v(0);     // source: literal 0
  fxlc.u32v(0); fxlc.u32v(4); fxlc.u32v(dest);  // destination: output
  comment(&blob, 0x434c5846u, fxlc.b);
  Buf prsi;
  for (int i = 0; i < 6; ++i) prsi.u32v(0);
  prsi.u32v(1);              // output map entries
  prsi.u32v(dest / 4);       // first register
  prsi.u32v(1);              // register count
  comment(&blob, 0x49535250u, prsi.b);
  return blob.b;
}

vector<u8> shader(bool vertex, const vector<Const>& consts, bool with_ps) {
  Buf code;
  code.u32v(vertex ? 0xfffe0200u : 0xffff0200u);
  comment(&code, 0x42415443u,
          ctab(consts, vertex ? 0xfffe0200u : 0xffff0200u,
               vertex ? "vs_2_0" : "ps_2_0"));
  if (with_ps) {
    const vector<u8> ps = preshader(3.0f, 20, false);  // c5.x = g_scale*3
    code.u32v(((u32)ps.size() / 4) << 16 | 0xfffeu);
    code.bytes(ps.data(), ps.size());
  }
  code.u32v(0x0000ffffu);
  return code.b;
}

struct State {
  u32 op, index, type_off, value_off;
};
struct Resource {
  u32 technique, index, element, state, usage;
  vector<u8> payload;
};

vector<u8> build(int variant) {
  // variant: 0 valid, 1 unknown state op, 2 unknown usage,
  //          3 unsupported preshader opcode, 4 bad version token
  Pool pool;
  // Parameter types and values.
  const float world[16] = {2,0,0,0, 0,2,0,0, 0,0,2,0, 0,0,0,2};
  const u32 t_world = pool.type(3, 2, "g_world", "WORLD", 0, 4, 4);
  const u32 v_world = pool.floats(world, 16);
  const float tint[4] = {1.0f, 0.5f, 0.25f, 1.0f};
  const u32 t_tint = pool.type(3, 1, "g_tint", "COLOR", 0, 4, 1);
  const u32 v_tint = pool.floats(tint, 4);
  const u32 t_ann = pool.type(4, 4, "UIName", nullptr, 0, 0, 0);
  const u32 v_ann = pool.word(12);  // small object "Tint"
  const u32 t_scale = pool.type(3, 0, "g_scale", nullptr, 0, 1, 1);
  const u32 v_scale = pool.floats((const float[]){2.0f}, 1);
  const u32 t_flag = pool.type(1, 0, "g_flag", nullptr, 0, 1, 1);
  const u32 v_flag = pool.word(1);
  const u32 t_tex = pool.type(5, 4, "g_tex", nullptr, 0, 0, 0);
  const u32 v_tex = pool.word(1);  // small object "hero.dds"
  // Sampler parameter value: state records.
  const u32 t_samp = pool.type(12, 4, "g_samp", nullptr, 0, 0, 0);
  const u32 t_tex_state = pool.type(5, 4, "Texture", nullptr, 0, 0, 0);
  const u32 t_int_state = pool.type(2, 0, "state", nullptr, 0, 1, 1);
  const u32 v_samp_tex = pool.word(11);   // resource: <g_tex>
  const u32 v_min = pool.word(2);         // Linear
  const u32 v_mag = pool.word(1);         // Point
  const u32 v_addr = pool.word(3);        // Clamp
  const u32 v_samp = pool.buf.size();
  pool.buf.u32v(4);
  const u32 samp_recs[4][4] = {
      {164, 0, t_tex_state, v_samp_tex},  // Texture
      {170, 0, t_int_state, v_min},       // MinFilter
      {169, 0, t_int_state, v_mag},       // MagFilter
      {165, 0, t_int_state, v_addr},      // AddressU
  };
  for (auto& r : samp_recs)
    for (int i = 0; i < 4; ++i) pool.buf.u32v(r[i]);
  const u32 t_name = pool.type(4, 4, "g_name", nullptr, 0, 0, 0);
  const u32 v_name = pool.word(2);  // small object "hero"
  const u32 t_vs = pool.type(16, 4, "g_vs", nullptr, 0, 0, 0);
  const u32 v_vs = pool.word(3);  // small object: VS bytecode
  const u32 t_script = pool.type(4, 4, "Script", nullptr, 0, 0, 0);
  const u32 v_script = pool.word(13);  // small object "draw"

  // State value types/values.
  const u32 t_bool = pool.type(1, 0, "state", nullptr, 0, 1, 1);
  const u32 t_float4 = pool.type(3, 1, "state", nullptr, 0, 4, 1);
  const u32 t_float = pool.type(3, 0, "state", nullptr, 0, 1, 1);
  const u32 t_ps = pool.type(15, 4, "state", nullptr, 0, 0, 0);
  const u32 one = pool.word(1), zero = pool.word(0), five = pool.word(5),
            four = pool.word(4), two = pool.word(2);
  const u32 id9 = pool.word(9), id10 = pool.word(10), id7 = pool.word(7),
            id8 = pool.word(8), id6 = pool.word(6), id5 = pool.word(5);
  const float diffuse[4] = {1, 0, 0, 1};
  const float light_diffuse[4] = {0, 1, 0, 1};
  const float const8[4] = {0.125f, 0.25f, 0.5f, 1.0f};
  const u32 v_diffuse = pool.floats(diffuse, 4);
  const u32 v_light = pool.floats(light_diffuse, 4);
  const u32 v_const8 = pool.floats(const8, 4);
  const u32 v_power = pool.floats((const float[]){8.0f}, 1);
  // Sampler[0] = <g_samp>: the value is a sampler-state block in the
  // pool; the resource below binds it to the sampler parameter.
  const u32 v_samp_inline = pool.buf.size();
  pool.buf.u32v(4);
  const u32 inline_recs[4][4] = {
      {164, 0, t_tex_state, zero}, {170, 0, t_int_state, v_min},
      {169, 0, t_int_state, v_mag}, {165, 0, t_int_state, v_addr},
  };
  for (auto& r : inline_recs)
    for (int i = 0; i < 4; ++i) pool.buf.u32v(r[i]);
  const u32 name_main = pool.str("Main");
  const u32 name_fallback = pool.str("Fallback");
  const u32 name_p0 = pool.str("P0");
  const u32 name_p1 = pool.str("P1");
  const u32 name_only = pool.str("Only");

  vector<State> p0 = {
      {8, 0, t_int_state, one},        // CullMode = None
      {13, 0, t_bool, one},            // AlphaBlendEnable
      {6, 0, t_int_state, five},       // SrcBlend = SrcAlpha
      {0, 0, t_bool, id9},             // ZEnable = <g_flag>
      {10, 0, t_int_state, id10},      // AlphaRef = preshader
      {103, 0, t_int_state, four},     // ColorOp[0] = Modulate
      {164, 1, t_tex_state, id7},      // Texture[1] = <g_tex>
      {165, 1, t_int_state, one},      // AddressU[1] = Wrap
      {178, 0, t_samp, v_samp_inline},  // Sampler[0] = <g_samp>
      {127, 0, t_float4, v_diffuse},   // MaterialDiffuse
      {131, 0, t_float, v_power},      // MaterialPower
      {145, 0, t_bool, one},           // LightEnable[0]
      {133, 0, t_float4, v_light},     // LightDiffuse[0]
      {148, 8, t_float4, v_const8},    // VertexShaderConstantF[8]
      {146, 0, t_vs, id6},             // VertexShader = <g_vs>
      {147, 0, t_ps, id5},             // PixelShader = compile ...
  };
  if (variant == 1) p0[0].op = 999;
  const vector<State> p1 = {
      {3, 0, t_bool, zero},  // ZWriteEnable = false
      {146, 0, t_vs, zero},  // VertexShader = NULL
      {147, 0, t_ps, zero},  // PixelShader = NULL
  };
  const vector<State> only = {{1, 0, t_int_state, two}};  // FillMode

  Buf table;
  table.u32v(8);   // parameters
  table.u32v(2);   // techniques
  table.u32v(2);   // functions (not stored)
  table.u32v(14);  // objects
  const auto param = [&](u32 type_off, u32 value_off, u32 flags,
                         u32 annotations) {
    table.u32v(type_off); table.u32v(value_off);
    table.u32v(flags); table.u32v(annotations);
  };
  param(t_world, v_world, 0, 0);
  param(t_tint, v_tint, 0, 1);
  table.u32v(t_ann); table.u32v(v_ann);
  param(t_scale, v_scale, 0, 0);
  param(t_flag, v_flag, 0, 0);
  param(t_tex, v_tex, 0, 0);
  param(t_samp, v_samp, 0, 0);
  param(t_name, v_name, 0, 0);
  param(t_vs, v_vs, 0, 0);

  const auto pass = [&](u32 name, const vector<State>& states) {
    table.u32v(name); table.u32v(0); table.u32v((u32)states.size());
    for (const State& s : states) {
      table.u32v(s.op); table.u32v(s.index);
      table.u32v(s.type_off); table.u32v(s.value_off);
    }
  };
  table.u32v(name_main); table.u32v(1); table.u32v(2);
  table.u32v(t_script); table.u32v(v_script);
  pass(name_p0, p0);
  pass(name_p1, p1);
  table.u32v(name_fallback); table.u32v(0); table.u32v(1);
  pass(name_only, only);

  // Small objects.
  vector<Const> vs_consts = {{"g_world", 2, 0, 4, 2, 3, 4, 4, 1},
                             {"g_tint", 2, 4, 1, 1, 3, 1, 4, 1}};
  const vector<u8> vs_code = shader(true, vs_consts, true);
  vector<Const> ps_consts = {{"g_tint", 2, 0, 1, 1, 3, 1, 4, 1},
                             {"g_scale", 2, 1, 1, 0, 3, 1, 1, 1},
                             {"g_samp", 3, 0, 1, 4, 12, 1, 1, 1}};
  const vector<u8> ps_code = shader(false, ps_consts, false);
  struct Small { u32 id; vector<u8> payload; };
  const auto text_payload = [](const char* s) {
    return vector<u8>(s, s + strlen(s) + 1);
  };
  const vector<Small> small = {
      {1, text_payload("hero.dds")}, {2, text_payload("hero")},
      {3, vs_code},                  {12, text_payload("Tint")},
      {13, text_payload("draw")},
  };
  table.u32v((u32)small.size());
  // Large resources.
  Buf alpha_ref;
  alpha_ref.u32v(0);  // no array-selector name
  const vector<u8> alpha_ps = preshader(10.0f, 0, variant == 3);
  alpha_ref.bytes(alpha_ps.data(), alpha_ps.size());
  const vector<Resource> resources = {
      {0xffffffffu, 5, 0, 0, 1, text_payload("g_tex")},  // sampler Texture
      {0, 0, 0, 3, 1, text_payload("g_flag")},           // ZEnable
      {0, 0, 0, 4, 2, alpha_ref.b},                      // AlphaRef
      {0, 0, 0, 6, 1, text_payload("g_tex")},            // Texture[1]
      {0, 0, 0, 8, 1, text_payload("g_samp")},           // Sampler[0]
      {0, 0, 0, 14, 1, text_payload("g_vs")},            // VertexShader
      {0, 0, 0, 15, variant == 2 ? 7u : 0u, ps_code},    // PixelShader
  };
  table.u32v((u32)resources.size());
  for (const Small& s : small) {
    table.u32v(s.id);
    table.u32v((u32)s.payload.size());
    table.bytes(s.payload.data(), s.payload.size());
    table.pad4();
  }
  for (const Resource& r : resources) {
    table.u32v(r.technique); table.u32v(r.index); table.u32v(r.element);
    table.u32v(r.state); table.u32v(r.usage);
    table.u32v((u32)r.payload.size());
    table.bytes(r.payload.data(), r.payload.size());
    table.pad4();
  }

  Buf out;
  out.u32v(variant == 4 ? 0xfeff0902u : 0xfeff0901u);
  out.u32v(pool.buf.size());
  out.bytes(pool.buf.b.data(), pool.buf.b.size());
  out.bytes(table.b.data(), table.b.size());
  return out.b;
}

}  // namespace fxo

}  // namespace

int main(int argc, char** argv) {
  D3dxFixture fixture;
  if (argc < 2) {
    printf("usage: test_d3dx9_effect <guest.exe>\n");
    return 2;
  }
  // The effect the guest's FromFile forms read.
  FILE* fx = fopen(fixture.file("tiramisu_d3dx9_effect_test.fx").c_str(), "wb");
  if (!fx) { printf("cannot write the effect test file\n"); return 2; }
  fputs("float g_gain = 1.5;\n"
        "float4 PS() : COLOR { return g_gain; }\n"
        "technique FileTech { pass P { ZEnable = true;"
        " PixelShader = compile ps_2_0 PS(); } }\n",
        fx);
  fclose(fx);
  const auto write_fxo = [&](const char* name, const std::vector<u8>& data) {
    FILE* f = fopen(fixture.file(name).c_str(), "wb");
    if (!f) return false;
    fwrite(data.data(), 1, data.size(), f);
    fclose(f);
    return true;
  };
  const std::vector<u8> fxo = fxo::build(0);
  std::vector<u8> truncated = fxo;
  truncated.resize(fxo.size() / 2);
  if (!write_fxo("tiramisu_d3dx9_effect_test.fxo", fxo) ||
      !write_fxo("tiramisu_d3dx9_effect_bad1.fxo", truncated) ||
      !write_fxo("tiramisu_d3dx9_effect_bad2.fxo", fxo::build(1)) ||
      !write_fxo("tiramisu_d3dx9_effect_bad3.fxo", fxo::build(2)) ||
      !write_fxo("tiramisu_d3dx9_effect_bad4.fxo", fxo::build(3)) ||
      !write_fxo("tiramisu_d3dx9_effect_bad5.fxo", fxo::build(4))) {
    printf("cannot write the .fxo test files\n");
    return 2;
  }

  size_t size = 0;
  u8* file = read_file(argv[1], &size);
  if (!file) { printf("cannot read %s\n", argv[1]); return 2; }

  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  fixture.mount();
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_d3dx9();

  printf("tiramisu D3DX9 effect test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (d3dx9_effect bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0x1fffff)\n", (unsigned long long)ret);

  CHECK(ret & (1u << 0), "CreateEffectEx parses .fx (10 params, 2 techniques, 2 functions)");
  CHECK(ret & (1u << 1), "parameter desc, semantic lookup, annotations");
  CHECK(ret & (1u << 2), "declared defaults (#define, vector, string, array)");
  CHECK(ret & (1u << 3), "set/get matrix, transpose, vector, array element");
  CHECK(ret & (1u << 4), "technique/pass/function descs, validation, parameter use");
  CHECK(ret & (1u << 5), "Begin/BeginPass apply render/sampler/texture state");
  CHECK(ret & (1u << 6), "effect pool shares a shared parameter");
  CHECK(ret & (1u << 7), "effect compiler: literals, effect round-trip, no fake bytecode without the host compiler");
  CHECK(ret & (1u << 8), "DisassembleEffect names techniques, passes, parameters");
  CHECK(ret & (1u << 9), "CreateEffectFromFile A/W and ExA/ExW");
  CHECK(ret & (1u << 10), "CreateEffectCompilerFromFile A/W");
  CHECK(ret & (1u << 11), "resource forms fail cleanly with no such resource");
  CHECK(ret & (1u << 12), "invalid arguments, missing file, truncated .fxo named failures");
  CHECK(ret & (1u << 13), "CTAB Ex header, creator, enumeration");
  CHECK(ret & (1u << 14), "CTAB constant descs, defaults, sampler index, element");
  CHECK(ret & (1u << 15), "CTAB SetMatrix/Vector/Float/Defaults register uploads");
  CHECK(ret & (1u << 16), "struct members alias parameter storage");
  CHECK(ret & (1u << 17), "parameter blocks and CloneEffect");
  CHECK(ret & (1u << 18), "binary .fxo: parameters, annotations, defaults, pass bytecode");
  CHECK(ret & (1u << 19), "binary .fxo: pass states, shader bind, CTAB + preshader constants, CommitChanges");
  CHECK(ret & (1u << 20), "malformed .fxo variants rejected; compiler round-trips .fxo bytes");

  free(file);
  if (failures == 0) {
    printf("RESULT: ALL PASS\n");
    return 0;
  }
  printf("RESULT: %d FAILURES\n", failures);
  return 1;
}

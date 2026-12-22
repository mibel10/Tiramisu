// tiramisu/tests/test_d3d10.cpp
// The D3D10/10.1 bridge (R3 slice 1), proven offline against a fake
// host ID3D11Device/Context pair that records calls through the real
// vtable slots. Covers: registration + arity, device creation honesty
// (driver type, SWITCH_TO_REF, feature levels, no host), QI identity,
// Create* desc translation (buffer stride, RTV dimension remap, DSV
// Flags insert, blend per-RT), viewport int<->float, OM identity
// round-trip, Map/Unmap, Draw forwarding, blob, profiles, and the
// named-fail surface (counter, reflect, effects, exception mode,
// state blocks).
#include "../src/trt/trt.h"
#include "../src/trt/bridge_d3d.h"
#include "../src/trt/bridge_d3d10.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
int TRT_GUEST_ABI trt_D3D10CreateDevice6(void*, u32, void*, u32, u32, void**);
int TRT_GUEST_ABI trt_D3D10CreateDevice1(void*, u32, void*, u32, u32, u32,
                                         void**);
int TRT_GUEST_ABI trt_D3D10CoreCreateDevice(void*, void*, u32, u32, void**);
int TRT_GUEST_ABI trt_D3D10CreateBlob(size_t, void**);
const char* TRT_GUEST_ABI trt_D3D10GetVertexShaderProfile(void*);
int TRT_GUEST_ABI trt_D3D10ReflectShader(const void*, size_t, void**);
int TRT_GUEST_ABI trt_D3D10CreateEffectFromMemory(const void*, size_t, u32,
                                                  void*, void*, void**);
int TRT_GUEST_ABI trt_D3D10CreateStateBlock(void*, const void*, void**);
}

namespace {

int failures = 0;
#define CHECK(cond, msg)                                               \
  do {                                                                 \
    if (cond) printf("  PASS %s\n", msg);                              \
    else { printf("  FAIL %s\n", msg); ++failures; }                   \
  } while (0)

// ---- fake host COM objects ----
struct Fake {
  void** vtbl;
  u32 ref;
  u32 tag;  // resource dimension for GetType
};
void* g_dev_vtbl[50];
void* g_ctx_vtbl[115];
void* g_obj_vtbl[16];
Fake g_device{g_dev_vtbl, 1, 0};
Fake g_context{g_ctx_vtbl, 1, 0};

// recorded state
u32 g_buf_desc[8];
u32 g_rtv_desc[8];
u32 g_dsv_desc[8];
u32 g_blend_desc[66];
int g_draw_calls = 0, g_draw_indexed_calls = 0;
u32 g_last_draw_n = 0;
float g_vp[6];
void* g_om_rtvs[8] = {};
void* g_om_dsv = nullptr;
int g_map_calls = 0, g_unmap_calls = 0;
char g_map_data[64];
int g_begin_calls = 0, g_end_calls = 0, g_getdata_calls = 0;

Fake* new_fake(u32 tag) {
  Fake* f = new Fake{g_obj_vtbl, 1, tag};
  return f;
}
int TRT_GUEST_ABI fake_qi(void* self, const void*, void** out) {
  if (!out) return (int)0x80070057u;
  *out = nullptr;
  (void)self;
  return (int)0x80004002u;  // E_NOINTERFACE (incl. IDXGIDevice)
}
u32 TRT_GUEST_ABI fake_addref(void* self) {
  return ++static_cast<Fake*>(self)->ref;
}
u32 TRT_GUEST_ABI fake_release(void* self) {
  Fake* f = static_cast<Fake*>(self);
  u32 r = --f->ref;
  if (r == 0 && f != &g_device && f != &g_context) delete f;
  return r;
}
u32 TRT_GUEST_ABI fake_get_type(void* self) {
  return static_cast<Fake*>(self)->tag;
}
void TRT_GUEST_ABI fake_get_desc(void*, void* desc) {
  memset(desc, 0, 40);
}
int TRT_GUEST_ABI fake_create_buffer(void*, const u32* desc, const void*,
                                     void** out) {
  memcpy(g_buf_desc, desc, sizeof(g_buf_desc));
  *out = new_fake(1);
  return 0;
}
int TRT_GUEST_ABI fake_create_tex3d(void*, const void*, const void*,
                                    void** out) {
  *out = new_fake(4);
  return 0;
}
int TRT_GUEST_ABI fake_create_rtv(void*, void*, const u32* desc, void** out) {
  memcpy(g_rtv_desc, desc, sizeof(g_rtv_desc));
  *out = new_fake(0);
  return 0;
}
int TRT_GUEST_ABI fake_create_dsv(void*, void*, const u32* desc, void** out) {
  memcpy(g_dsv_desc, desc, sizeof(g_dsv_desc));
  *out = new_fake(0);
  return 0;
}
int TRT_GUEST_ABI fake_create_blend(void*, const u32* desc, void** out) {
  memcpy(g_blend_desc, desc, sizeof(g_blend_desc));
  *out = new_fake(0);
  return 0;
}
int TRT_GUEST_ABI fake_create_query(void*, const void*, void** out) {
  *out = new_fake(0);
  return 0;
}
void TRT_GUEST_ABI fake_draw(void*, u32 n, u32) {
  ++g_draw_calls;
  g_last_draw_n = n;
}
void TRT_GUEST_ABI fake_draw_indexed(void*, u32, u32, i32) {
  ++g_draw_indexed_calls;
}
int TRT_GUEST_ABI fake_map(void*, void*, u32, u32, u32, void* mapped) {
  ++g_map_calls;
  void** p = static_cast<void**>(mapped);
  p[0] = g_map_data;
  u32* pitches = reinterpret_cast<u32*>(p + 1);
  pitches[0] = 64;
  pitches[1] = 64;
  return 0;
}
void TRT_GUEST_ABI fake_unmap(void*, void*, u32) { ++g_unmap_calls; }
void TRT_GUEST_ABI fake_om_set_rts(void*, u32 num, void* const* rtvs,
                                   void* dsv) {
  for (int i = 0; i < 8; ++i) g_om_rtvs[i] = i < (int)num ? rtvs[i] : nullptr;
  g_om_dsv = dsv;
}
void TRT_GUEST_ABI fake_om_get_rts(void*, u32 num, void** rtvs, void** dsv) {
  for (u32 i = 0; i < num && i < 8; ++i) {
    rtvs[i] = g_om_rtvs[i];
    if (rtvs[i]) fake_addref(rtvs[i]);
  }
  if (dsv) {
    *dsv = g_om_dsv;
    if (*dsv) fake_addref(*dsv);
  }
}
void TRT_GUEST_ABI fake_rs_set_vps(void*, u32, const float* vps) {
  memcpy(g_vp, vps, sizeof(g_vp));
}
void TRT_GUEST_ABI fake_rs_get_vps(void*, u32* num, float* vps) {
  if (vps && *num >= 1) memcpy(vps, g_vp, sizeof(g_vp));
  *num = 1;
}
void TRT_GUEST_ABI fake_begin(void*, void*) { ++g_begin_calls; }
void TRT_GUEST_ABI fake_end(void*, void*) { ++g_end_calls; }
int TRT_GUEST_ABI fake_get_data(void*, void*, void* data, u32 size, u32) {
  ++g_getdata_calls;
  if (data && size >= 4) *static_cast<u32*>(data) = 1;
  return 0;
}
int TRT_GUEST_ABI fake_removed_reason(void*) { return 0; }

using guest_fn = void*;
void** vt(void* obj) { return *static_cast<void***>(obj); }
template <typename F> F slot(void* obj, int n) {
  return reinterpret_cast<F>(vt(obj)[n]);
}
using fn_qi_t = int (TRT_GUEST_ABI*)(void*, const void*, void**);
using fn_rel_t = u32 (TRT_GUEST_ABI*)(void*);

struct Guid { u32 d1; u16 d2, d3; u8 b[8]; };
Guid guid_9b(u8 xx) {
  return {0x9b7e4c00u | xx, 0x342c, 0x4106,
          {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};
}
const Guid kIidUnknown{0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
const Guid kIidDxgiDevice{0x54ec77fau, 0x1377, 0x44e6,
                          {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};

void set_hooks(u32 feature_level) {
  trt_gpu_hooks hooks{};
  hooks.device = &g_device;
  hooks.context = &g_context;
  hooks.feature_level = feature_level;
  hooks.width = 1280;
  hooks.height = 720;
  trt_gpu_set_hooks(&hooks);
}
void clear_hooks() {
  trt_gpu_hooks hooks{};
  trt_gpu_set_hooks(&hooks);
}

} // namespace

int main() {
  printf("tiramisu D3D10 bridge test (R3 slice 1)\n");
  // fake vtables
  for (auto& s : g_dev_vtbl) s = (void*)&fake_qi;
  for (auto& s : g_ctx_vtbl) s = (void*)&fake_qi;
  for (auto& s : g_obj_vtbl) s = (void*)&fake_qi;
  g_dev_vtbl[0] = g_ctx_vtbl[0] = g_obj_vtbl[0] = (void*)&fake_qi;
  g_dev_vtbl[1] = g_ctx_vtbl[1] = g_obj_vtbl[1] = (void*)&fake_addref;
  g_dev_vtbl[2] = g_ctx_vtbl[2] = g_obj_vtbl[2] = (void*)&fake_release;
  g_dev_vtbl[3] = (void*)&fake_create_buffer;
  g_dev_vtbl[6] = (void*)&fake_create_tex3d;
  g_dev_vtbl[9] = (void*)&fake_create_rtv;
  g_dev_vtbl[10] = (void*)&fake_create_dsv;
  g_dev_vtbl[20] = (void*)&fake_create_blend;
  g_dev_vtbl[24] = (void*)&fake_create_query;
  g_dev_vtbl[39] = (void*)&fake_removed_reason;
  g_ctx_vtbl[12] = (void*)&fake_draw_indexed;
  g_ctx_vtbl[13] = (void*)&fake_draw;
  g_ctx_vtbl[14] = (void*)&fake_map;
  g_ctx_vtbl[15] = (void*)&fake_unmap;
  g_ctx_vtbl[27] = (void*)&fake_begin;
  g_ctx_vtbl[28] = (void*)&fake_end;
  g_ctx_vtbl[29] = (void*)&fake_get_data;
  g_ctx_vtbl[33] = (void*)&fake_om_set_rts;
  g_ctx_vtbl[44] = (void*)&fake_rs_set_vps;
  g_ctx_vtbl[89] = (void*)&fake_om_get_rts;
  g_ctx_vtbl[95] = (void*)&fake_rs_get_vps;
  g_obj_vtbl[7] = (void*)&fake_get_type;
  g_obj_vtbl[12] = (void*)&fake_get_desc;

  trt_bridge_register_d3d();

  // registration + arity
  CHECK(trt_resolve_export("d3d10.dll", "D3D10CreateDevice", 0) != nullptr,
        "d3d10.dll!D3D10CreateDevice resolves");
  CHECK(trt_resolve_export("d3d10_1.dll", "D3D10CreateDevice1", 0) != nullptr,
        "d3d10_1.dll!D3D10CreateDevice1 resolves");
  CHECK(trt_resolve_export("d3d10core.dll", "D3D10CoreCreateDevice", 0) !=
            nullptr,
        "d3d10core.dll!D3D10CoreCreateDevice resolves");
  CHECK(trt_abi_arg_count("d3d10.dll", "D3D10CreateDevice") == 6,
        "arity D3D10CreateDevice == 6");
  CHECK(trt_abi_arg_count("d3d10.dll", "D3D10CreateDeviceAndSwapChain") == 8,
        "arity D3D10CreateDeviceAndSwapChain == 8");
  CHECK(trt_abi_arg_count("d3d10_1.dll", "D3D10CreateDevice1") == 7,
        "arity D3D10CreateDevice1 == 7");
  CHECK(trt_abi_arg_count("d3d10core.dll", "D3D10CoreRegisterLayers") == 0,
        "arity D3D10CoreRegisterLayers == 0");

  // no host -> named unsupported, out null
  clear_hooks();
  void* dev = (void*)0x1;
  int hr = trt_D3D10CreateDevice6(nullptr, 0, nullptr, 0, 29, &dev);
  CHECK((u32)hr == 0x887A0004u && dev == nullptr,
        "no host device -> DXGI_ERROR_UNSUPPORTED, out null");

  set_hooks(0xb000);
  // driver type honesty
  hr = trt_D3D10CreateDevice6(nullptr, 1, nullptr, 0, 29, &dev);
  CHECK((u32)hr == 0x887A0004u && dev == nullptr,
        "REFERENCE driver -> DXGI_ERROR_UNSUPPORTED");
  hr = trt_D3D10CreateDevice6(nullptr, 9, nullptr, 0, 29, &dev);
  CHECK((u32)hr == 0x80070057u, "unknown driver type -> E_INVALIDARG");
  hr = trt_D3D10CreateDevice6(nullptr, 0, nullptr, 0x4, 29, &dev);
  CHECK((u32)hr == 0x887A0004u, "SWITCH_TO_REF -> DXGI_ERROR_UNSUPPORTED");

  // success path
  hr = trt_D3D10CreateDevice6(nullptr, 0, nullptr, 0x2, 29, &dev);
  CHECK(hr == 0 && dev != nullptr, "D3D10CreateDevice succeeds on FL11 host");
  using fn_u32 = u32 (TRT_GUEST_ABI*)(void*);
  CHECK(slot<fn_u32>(dev, 100)(dev) == 0xa000,
        "GetFeatureLevel == 0xa000 for plain D3D10");
  CHECK(slot<fn_u32>(dev, 94)(dev) == 0x2,
        "GetCreationFlags returns guest flags verbatim");

  // QI identity
  void* q = nullptr;
  Guid g_dev = guid_9b(0x0f), g_dev1 = guid_9b(0x8f);
  CHECK(slot<fn_qi_t>(dev, 0)(dev, &g_dev, &q) == 0 && q == dev,
        "QI ID3D10Device returns same wrapper");
  slot<fn_rel_t>(q, 2)(q);
  CHECK(slot<fn_qi_t>(dev, 0)(dev, &g_dev1, &q) == 0 && q == dev,
        "QI ID3D10Device1 returns same wrapper");
  slot<fn_rel_t>(q, 2)(q);
  CHECK(slot<fn_qi_t>(dev, 0)(dev, &kIidUnknown, &q) == 0 && q == dev,
        "QI IUnknown returns same wrapper");
  slot<fn_rel_t>(q, 2)(q);
  void* dxgi1 = nullptr;
  void* dxgi2 = nullptr;
  CHECK(slot<fn_qi_t>(dev, 0)(dev, &kIidDxgiDevice, &dxgi1) == 0 && dxgi1,
        "QI IDXGIDevice succeeds");
  CHECK(slot<fn_qi_t>(dev, 0)(dev, &kIidDxgiDevice, &dxgi2) == 0 &&
            dxgi2 == dxgi1,
        "IDXGIDevice identity stable across QIs");
  void* back = nullptr;
  CHECK(slot<fn_qi_t>(dxgi1, 0)(dxgi1, &g_dev, &back) == 0 && back == dev,
        "IDXGIDevice QI back to ID3D10Device is the device wrapper");
  slot<fn_rel_t>(back, 2)(back);
  slot<fn_rel_t>(dxgi1, 2)(dxgi1);
  slot<fn_rel_t>(dxgi2, 2)(dxgi2);
  Guid g_random{0xdeadbeefu, 0x1234, 0x5678, {1, 2, 3, 4, 5, 6, 7, 8}};
  q = (void*)0x1;
  hr = slot<fn_qi_t>(dev, 0)(dev, &g_random, &q);
  CHECK((u32)hr == 0x80004002u && q == nullptr,
        "QI unknown IID -> E_NOINTERFACE, out null");

  // CreateBuffer desc translation + wrapper identity/GetDesc/GetDevice
  u32 buf_desc[6] = {1024, 0, 0x1, 0x20000, 0, 0};  // ByteWidth,Usage,Bind,CPU,Misc
  void* buf = nullptr;
  using fn_create_buf = int (TRT_GUEST_ABI*)(void*, const u32*, const void*,
                                             void**);
  hr = slot<fn_create_buf>(dev, 71)(dev, buf_desc, nullptr, &buf);
  CHECK(hr == 0 && buf, "CreateBuffer succeeds");
  CHECK(g_buf_desc[0] == 1024 && g_buf_desc[2] == 0x1 && g_buf_desc[6] == 0,
        "host buffer desc preserved + StructureByteStride=0");
  u32 got_desc[6] = {};
  using fn_get_desc = void (TRT_GUEST_ABI*)(void*, void*);
  slot<fn_get_desc>(buf, 12)(buf, got_desc);
  CHECK(memcmp(got_desc, buf_desc, sizeof(buf_desc)) == 0,
        "buffer GetDesc round-trips guest desc");
  void* buf_dev = nullptr;
  using fn_get_device = void (TRT_GUEST_ABI*)(void*, void**);
  slot<fn_get_device>(buf, 3)(buf, &buf_dev);
  CHECK(buf_dev == dev, "buffer GetDevice returns the device wrapper");
  slot<fn_rel_t>(buf_dev, 2)(buf_dev);
  Guid g_buf = guid_9b(0x02), g_res = guid_9b(0x01), g_child = guid_9b(0x00);
  CHECK(slot<fn_qi_t>(buf, 0)(buf, &g_buf, &q) == 0 && q == buf,
        "buffer QI ID3D10Buffer identity");
  slot<fn_rel_t>(q, 2)(q);
  CHECK(slot<fn_qi_t>(buf, 0)(buf, &g_res, &q) == 0 && q == buf,
        "buffer QI ID3D10Resource identity");
  slot<fn_rel_t>(q, 2)(q);
  CHECK(slot<fn_qi_t>(buf, 0)(buf, &g_child, &q) == 0 && q == buf,
        "buffer QI ID3D10DeviceChild identity");
  slot<fn_rel_t>(q, 2)(q);

  // Map/Unmap forwarding
  void* mapped = nullptr;
  using fn_buf_map = int (TRT_GUEST_ABI*)(void*, u32, u32, void**);
  hr = slot<fn_buf_map>(buf, 10)(buf, 2, 0, &mapped);
  CHECK(hr == 0 && mapped == g_map_data && g_map_calls == 1,
        "buffer Map forwards to host context, returns data ptr");
  using fn_buf_unmap = void (TRT_GUEST_ABI*)(void*);
  slot<fn_buf_unmap>(buf, 11)(buf);
  CHECK(g_unmap_calls == 1, "buffer Unmap forwards");

  // RTV dimension remap: guest TEXTURE3D=7 -> host 8
  u32 tex3d_desc[9] = {64, 64, 64, 1, 28, 0, 0x20, 0, 0};
  void* tex3d = nullptr;
  hr = slot<fn_create_buf>(dev, 74)(dev, tex3d_desc, nullptr, &tex3d);
  CHECK(hr == 0 && tex3d, "CreateTexture3D succeeds");
  u32 rtv_desc[6] = {28, 7, 0, 0, 1, 0};  // Format, TEXTURE3D, MipSlice...
  void* rtv = nullptr;
  using fn_create_view = int (TRT_GUEST_ABI*)(void*, void*, const u32*,
                                              void**);
  hr = slot<fn_create_view>(dev, 76)(dev, tex3d, rtv_desc, &rtv);
  CHECK(hr == 0 && rtv && g_rtv_desc[1] == 8,
        "RTV TEXTURE3D dimension remapped 7 -> 8 for host");
  u32 rtv_got[6] = {};
  slot<fn_get_desc>(rtv, 8)(rtv, rtv_got);
  CHECK(rtv_got[1] == 7, "RTV GetDesc shows guest dimension 7");

  // DSV Flags insert
  u32 dsv_desc[6] = {45, 3, 0, 0, 0, 0};  // Format, TEXTURE2D, MipSlice
  void* dsv = nullptr;
  hr = slot<fn_create_view>(dev, 77)(dev, tex3d, dsv_desc, &dsv);
  CHECK(hr == 0 && dsv && g_dsv_desc[0] == 45 && g_dsv_desc[1] == 3 &&
            g_dsv_desc[2] == 0,
        "DSV host desc has Flags inserted after ViewDimension");

  // Blend state translation
  u8 blend_desc[68] = {};
  u32* bd = reinterpret_cast<u32*>(blend_desc);
  bd[0] = 0;                       // AlphaToCoverageEnable
  bd[1] = 1;                       // BlendEnable[0]
  for (int i = 1; i < 8; ++i) bd[1 + i] = 0;
  u32 factors[6] = {5, 6, 1, 5, 6, 1};
  memcpy(blend_desc + 36, factors, 24);
  blend_desc[60] = 0xF;
  for (int i = 1; i < 8; ++i) blend_desc[60 + i] = 0x7;
  void* blend = nullptr;
  using fn_create_state = int (TRT_GUEST_ABI*)(void*, const void*, void**);
  hr = slot<fn_create_state>(dev, 83)(dev, blend_desc, &blend);
  CHECK(hr == 0 && blend, "CreateBlendState succeeds");
  CHECK(g_blend_desc[1] == 1, "IndependentBlendEnable set when RTs differ");
  CHECK(g_blend_desc[2] == 1 && g_blend_desc[2 + 7] == 0xF,
        "host RT0 enable/mask translated");
  CHECK(g_blend_desc[2 + 8] == 0 && g_blend_desc[2 + 8 + 7] == 0x7,
        "host RT1 enable/mask translated");
  CHECK(g_blend_desc[3] == 5 && g_blend_desc[4] == 6,
        "host RT0 blend factors from guest shared factors");
  u8 blend_got[68] = {};
  slot<fn_get_desc>(blend, 7)(blend, blend_got);
  CHECK(memcmp(blend_got, blend_desc, 68) == 0,
        "blend GetDesc round-trips guest desc");

  // Viewports int -> float -> int
  struct Vp10 { i32 x, y; u32 w, h; float mn, mx; };
  Vp10 vp{10, 20, 800, 600, 0.0f, 1.0f};
  using fn_set_vps = void (TRT_GUEST_ABI*)(void*, u32, const Vp10*);
  slot<fn_set_vps>(dev, 30)(dev, 1, &vp);
  CHECK(g_vp[0] == 10.0f && g_vp[1] == 20.0f && g_vp[2] == 800.0f &&
            g_vp[3] == 600.0f,
        "RSSetViewports converts int viewport to float");
  Vp10 vp_got{};
  u32 vp_num = 1;
  using fn_get_vps = void (TRT_GUEST_ABI*)(void*, u32*, Vp10*);
  slot<fn_get_vps>(dev, 61)(dev, &vp_num, &vp_got);
  CHECK(vp_num == 1 && vp_got.x == 10 && vp_got.w == 800 && vp_got.h == 600,
        "RSGetViewports converts back to int viewport");

  // OM identity round-trip
  void* rtvs_in[1] = {rtv};
  using fn_om_set = void (TRT_GUEST_ABI*)(void*, u32, void* const*, void*);
  slot<fn_om_set>(dev, 24)(dev, 1, rtvs_in, dsv);
  void* rtvs_out[1] = {};
  void* dsv_out = nullptr;
  using fn_om_get = void (TRT_GUEST_ABI*)(void*, u32, void**, void**);
  slot<fn_om_get>(dev, 56)(dev, 1, rtvs_out, &dsv_out);
  CHECK(rtvs_out[0] == rtv && dsv_out == dsv,
        "OMGetRenderTargets returns identical wrapper pointers");
  slot<fn_rel_t>(rtvs_out[0], 2)(rtvs_out[0]);
  slot<fn_rel_t>(dsv_out, 2)(dsv_out);

  // Draw forwarding
  using fn_draw = void (TRT_GUEST_ABI*)(void*, u32, u32);
  slot<fn_draw>(dev, 9)(dev, 3, 0);
  using fn_draw_i = void (TRT_GUEST_ABI*)(void*, u32, u32, i32);
  slot<fn_draw_i>(dev, 8)(dev, 6, 0, 0);
  CHECK(g_draw_calls == 1 && g_last_draw_n == 3 && g_draw_indexed_calls == 1,
        "Draw/DrawIndexed forward to host context");

  // Query Begin/End/GetData
  u32 query_desc[2] = {0, 0};  // EVENT
  void* query = nullptr;
  hr = slot<fn_create_state>(dev, 87)(dev, query_desc, &query);
  CHECK(hr == 0 && query, "CreateQuery succeeds");
  using fn_void = void (TRT_GUEST_ABI*)(void*);
  slot<fn_void>(query, 7)(query);
  slot<fn_void>(query, 8)(query);
  u32 qdata = 0;
  using fn_get_data = int (TRT_GUEST_ABI*)(void*, void*, u32, u32);
  hr = slot<fn_get_data>(query, 9)(query, &qdata, 4, 0);
  CHECK(g_begin_calls == 1 && g_end_calls == 1 && g_getdata_calls == 1 &&
            hr == 0 && qdata == 1,
        "query Begin/End/GetData forward");
  CHECK(slot<fn_u32>(query, 10)(query) == 4,
        "EVENT query GetDataSize == 4");

  // Honest fails on the device
  void* counter = (void*)0x1;
  hr = slot<fn_create_state>(dev, 89)(dev, query_desc, &counter);
  CHECK((u32)hr == 0x80004001u && counter == nullptr,
        "CreateCounter -> E_NOTIMPL, out null");
  using fn_set_exc = int (TRT_GUEST_ABI*)(void*, u32);
  CHECK(slot<fn_set_exc>(dev, 64)(dev, 0) == 0, "SetExceptionMode(0) S_OK");
  CHECK((u32)slot<fn_set_exc>(dev, 64)(dev, 1) == 0x80004001u,
        "SetExceptionMode(1) -> E_NOTIMPL");

  slot<fn_rel_t>(query, 2)(query);
  slot<fn_rel_t>(blend, 2)(blend);
  slot<fn_rel_t>(dsv, 2)(dsv);
  slot<fn_rel_t>(rtv, 2)(rtv);
  slot<fn_rel_t>(tex3d, 2)(tex3d);
  slot<fn_rel_t>(buf, 2)(buf);
  slot<fn_rel_t>(dev, 2)(dev);

  // Device1 feature levels
  void* dev1 = nullptr;
  hr = trt_D3D10CreateDevice1(nullptr, 0, nullptr, 0, 0xa100, 32, &dev1);
  CHECK(hr == 0 && dev1 && slot<fn_u32>(dev1, 100)(dev1) == 0xa100,
        "CreateDevice1 10_1 on FL11 host, level stored");
  CHECK(strcmp(trt_D3D10GetVertexShaderProfile(dev1), "vs_4_1") == 0,
        "vs profile 4_1 at FL10_1");
  slot<fn_rel_t>(dev1, 2)(dev1);
  hr = trt_D3D10CreateDevice1(nullptr, 0, nullptr, 0, 0xc000, 32, &dev1);
  CHECK((u32)hr == 0x80070057u && dev1 == nullptr,
        "CreateDevice1 unknown level -> E_INVALIDARG");
  set_hooks(0xa000);
  hr = trt_D3D10CreateDevice1(nullptr, 0, nullptr, 0, 0xa100, 32, &dev1);
  CHECK((u32)hr == 0x887A0004u && dev1 == nullptr,
        "CreateDevice1 10_1 on FL10_0 host -> DXGI_ERROR_UNSUPPORTED (no downgrade)");
  hr = trt_D3D10CreateDevice6(nullptr, 0, nullptr, 0, 29, &dev);
  CHECK(hr == 0 && dev, "plain D3D10 succeeds on FL10_0 host");
  slot<fn_rel_t>(dev, 2)(dev);
  set_hooks(0x9300);
  hr = trt_D3D10CreateDevice6(nullptr, 0, nullptr, 0, 29, &dev);
  CHECK((u32)hr == 0x887A0004u && dev == nullptr,
        "plain D3D10 on FL9_3 host -> DXGI_ERROR_UNSUPPORTED");
  set_hooks(0xb000);

  // CoreCreateDevice
  hr = trt_D3D10CoreCreateDevice(nullptr, nullptr, 0, 0xa000, &dev);
  CHECK(hr == 0 && dev, "D3D10CoreCreateDevice succeeds");
  slot<fn_rel_t>(dev, 2)(dev);

  // Blob
  void* blob = nullptr;
  hr = trt_D3D10CreateBlob(16, &blob);
  CHECK(hr == 0 && blob, "D3D10CreateBlob succeeds");
  using fn_blob_ptr = void* (TRT_GUEST_ABI*)(void*);
  using fn_blob_size = size_t (TRT_GUEST_ABI*)(void*);
  CHECK(slot<fn_blob_ptr>(blob, 3)(blob) != nullptr &&
            slot<fn_blob_size>(blob, 4)(blob) == 16,
        "blob ptr/size");
  Guid g_blob{0x8ba5fb08u, 0x5195, 0x40e2,
              {0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02}};
  CHECK(slot<fn_qi_t>(blob, 0)(blob, &g_blob, &q) == 0 && q == blob,
        "blob QI ID3D10Blob identity");
  slot<fn_rel_t>(q, 2)(q);
  slot<fn_rel_t>(blob, 2)(blob);
  CHECK(strcmp(trt_D3D10GetVertexShaderProfile(nullptr), "vs_4_0") == 0,
        "null-device profile returns vs_4_0 (logged)");

  // Named-fail exports
  void* out = (void*)0x1;
  hr = trt_D3D10ReflectShader("x", 1, &out);
  CHECK((u32)hr == 0x80004001u && out == nullptr,
        "D3D10ReflectShader -> E_NOTIMPL, out null");
  out = (void*)0x1;
  hr = trt_D3D10CreateEffectFromMemory("x", 1, 0, nullptr, nullptr, &out);
  CHECK((u32)hr == 0x80004001u && out == nullptr,
        "D3D10CreateEffectFromMemory -> E_NOTIMPL, out null");
  out = (void*)0x1;
  hr = trt_D3D10CreateStateBlock(nullptr, nullptr, &out);
  CHECK((u32)hr == 0x80004001u && out == nullptr,
        "D3D10CreateStateBlock -> E_NOTIMPL (parked), out null");

  clear_hooks();
  printf("test_d3d10: %s (%d failures)\n", failures ? "FAIL" : "PASS",
         failures);
  return failures ? 1 : 0;
}

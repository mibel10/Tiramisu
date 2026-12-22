// tiramisu/src/trt/bridge_d3dx.cpp
// D3DX10/D3DX11 bridge (M7). See bridge_d3dx.h.
//
// ID3D11Device vtable slots (Windows SDK d3d11.h, ID3D11Device inherits
// IUnknown = 3 slots, then in declaration order):
//   0 QI  1 AddRef  2 Release
//   3 CreateBuffer          4 CreateTexture1D     5 CreateTexture2D
//   6 CreateTexture3D       7 CreateSRV           8 CreateUAV
//   9 CreateRTV            10 CreateDSV           11 CreateInputLayout
//  12 CreateVertexShader   13 CreateGS
//  14 CreateGSWithSO       15 CreatePS            16 CreateHS
//  17 CreateDS             18 CreateCS            19 CreateClassLinkage
//  20 CreateBlendState     21 CreateDSState       22 CreateRSState
//  23 CreateSamplerState   24 CreateQuery         25 CreatePredicate
//  26 CreateCounter        27 CreateDeferredContext
//  (28 OpenSharedResource, 29 CheckFormatSupport, ... 47 GetFeatureLevel)
//
// ID3D11DeviceContext (for the SRV-vs-sRGB story we don't need: the view
// desc is ours) — only used if the game passes a context; not needed.
//
// The texture upload: a block-compressed DDS (DXT/ATI fourcc or DX10
// BC1-BC7) is passed through natively — host texture in the file's
// DXGI format, blocks verbatim, full mip chain and cube/array faces.
// Everything else parses to RGBA8 through bridge_img. Either way we
// fill a D3D11_TEXTURE2D_DESC + D3D11_SUBRESOURCE_DATA (both plain
// structs we define byte-exact) and call the device's CreateTexture2D
// slot directly — the call marshals as Win64 because the guest ABI is
// Win64 on both sides of this bridge.
//
// D3DCompile: the console's real d3dcompiler_47 is a SYSTEM-route DLL —
// forward by name (module table maps d3dcompiler_43/46/47 -> 47). What we
// add here is D3DX11CompileFromFile, which reads the file then calls the
// same pipeline: we read the bytes and hand them to the SYSTEM d3dcompiler
// through its real export (resolved at boot via GetProcAddress on the
// loaded module).
#include "bridge_d3dx.h"
#include "bridge_img.h"
#include "bridge_crypt32.h"
#include "thunk.h"
#include "trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <new>

extern "C" void trt_telemetry_perf_shader(uint64_t duration_us, int ok)
    __attribute__((weak));

namespace {
// Shader-compile counter (perf audit fix #1) for guest D3DX compiles,
// which bypass the host bytecode cache.
inline void perf_note_compile(std::chrono::steady_clock::time_point t0,
                              int hr) {
  if (!trt_telemetry_perf_shader) return;
  trt_telemetry_perf_shader(
      static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - t0)
              .count()),
      hr == 0 ? 1 : 0);
}
}  // namespace

extern "C" {

namespace {

constexpr int k_e_notimpl = 0x80004001;
constexpr int k_e_fail = 0x80004005;
constexpr int k_e_invalidarg = 0x80070057;

// unique name: bridge_img.cpp also defines log_line (extern "C" +
// anonymous namespace still emits a global symbol name on this toolchain)
namespace d3dxlog {
void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) d3dxlog::line(s_)

// ---------------------------------------------------------------------------
// ID3D11Device vtable call helpers (the guest is Win64; the host device's
// vtable is the console's real one — same ABI, direct call)
// ---------------------------------------------------------------------------
using create_tex2d_t = int (TRT_GUEST_ABI *)(void* device,
                                             const void* desc,
                                             const void* initial_data,
                                             void** out_tex);
using create_srv_t = int (TRT_GUEST_ABI *)(void* device, void* resource,
                                           const void* desc, void** out_view);
using get_feature_level_t = u32 (TRT_GUEST_ABI *)(void* device);

void* dev_vtbl(void* device) { return *(void**)device; }

int dev_create_texture2d(void* device, const void* desc,
                         const void* initial, void** out_tex) {
  void* v = dev_vtbl(device);
  if (!v) return k_e_fail;
  return ((create_tex2d_t)((void**)v)[5])(device, desc, initial, out_tex);
}
int dev_create_srv(void* device, void* resource, const void* desc,
                   void** out_view) {
  void* v = dev_vtbl(device);
  if (!v) return k_e_fail;
  return ((create_srv_t)((void**)v)[7])(device, resource, desc, out_view);
}

// ---------------------------------------------------------------------------
// D3D11_TEXTURE2D_DESC (byte-exact, x64: 4x u32 + DXGI_FORMAT u32 +
// 2x u32 + 4x u32 = 48 bytes) and D3D11_SUBRESOURCE_DATA (2 pointers + u32
// + pad = 24 bytes). We build them by hand so no Windows header is needed.
// ---------------------------------------------------------------------------
struct tex2d_desc {
  u32 width;
  u32 height;
  u32 mip_levels;
  u32 array_size;
  u32 format;        // DXGI_FORMAT: B8G8R8A8_UNORM = 87, R8G8B8A8_UNORM = 28
  u32 sample_count;
  u32 sample_quality;
  u32 usage;         // D3D11_USAGE_IMMUTABLE = 1 (initial data present)
  u32 bind_flags;    // D3D11_BIND_SHADER_RESOURCE = 8
  u32 cpu_access;    // 0
  u32 misc;          // 0
};
static_assert(sizeof(tex2d_desc) == 44, "D3D11_TEXTURE2D_DESC layout");

struct subres_data {
  const void* p_sys_mem;
  u32 sys_mem_pitch;
  u32 sys_mem_slice_pitch;
};
static_assert(sizeof(subres_data) == 16, "D3D11_SUBRESOURCE_DATA layout");

// ---------------------------------------------------------------------------
// container -> RGBA8 (DDS + PNG via bridge_img; BMP/TGA inline like d3dx9)
// ---------------------------------------------------------------------------
struct img_px {
  u32 w, h;
  u8* rgba;  // malloc'd
};

int parse_any(const void* data, u32 bytes, img_px* out) {
  const u8* d = (const u8*)data;
  // PNG / DDS first
  trt_img img{};
  if (bytes >= 8 && (memcmp(d, "\x89PNG", 4) == 0 || memcmp(d, "DDS ", 4) == 0)) {
    const int rc = trt_img_parse(d, bytes, &img);
    if (rc == 0) {
      out->w = img.w;
      out->h = img.h;
      out->rgba = img.rgba;
      return 0;
    }
    return rc;
  }
  // BMP 32/24-bit
  if (bytes >= 54 && d[0] == 'B' && d[1] == 'M') {
    const u32 off = *(const u32*)(d + 10);
    const u32 w = *(const u32*)(d + 18);
    const i32 h32 = *(const i32*)(d + 22);
    const u16 bpp = *(const u16*)(d + 28);
    if (w && h32 != 0 && (bpp == 24 || bpp == 32) && off < bytes) {
      const u32 h = (u32)(h32 < 0 ? -h32 : h32);
      u8* rgba = (u8*)malloc((size_t)w * h * 4);
      for (u32 y = 0; y < h; ++y) {
        // BMP rows are bottom-up when h32 > 0
        const u32 src_y = h32 > 0 ? (h - 1 - y) : y;
        const u8* src = d + off + (size_t)src_y * w * (bpp / 8);
        u8* dst = rgba + (size_t)y * w * 4;
        for (u32 x = 0; x < w; ++x) {
          dst[x*4+0] = src[x*(bpp/8)+2];
          dst[x*4+1] = src[x*(bpp/8)+1];
          dst[x*4+2] = src[x*(bpp/8)+0];
          dst[x*4+3] = bpp == 32 ? src[x*4+3] : (u8)0xFF;
        }
      }
      char line[80];
      snprintf(line, sizeof(line), "d3dx: BMP %ux%u parsed", w, h);
      log_line(line);
      out->w = w; out->h = h; out->rgba = rgba;
      return 0;
    }
  }
  // TGA type 2
  if (bytes >= 18 && d[1] == 2 && (d[16] == 24 || d[16] == 32)) {
    const u32 w = (u32)d[12] | ((u32)d[13] << 8);
    const u32 h = (u32)d[14] | ((u32)d[15] << 8);
    const u32 bpp = d[16] >= 32 ? 4 : 3;
    const u8* px = d + 18 + d[0];
    if (w && h && (size_t)(px - d) + (size_t)w * h * bpp <= bytes) {
      u8* rgba = (u8*)malloc((size_t)w * h * 4);
      for (u32 y = 0; y < h; ++y) {
        const u8* src = px + (size_t)y * w * bpp;
        u8* dst = rgba + (size_t)y * w * 4;
        for (u32 x = 0; x < w; ++x) {
          dst[x*4+0] = src[x*bpp+2];
          dst[x*4+1] = src[x*bpp+1];
          dst[x*4+2] = src[x*bpp+0];
          dst[x*4+3] = bpp == 4 ? src[x*4+3] : (u8)0xFF;
        }
      }
      char line[80];
      snprintf(line, sizeof(line), "d3dx: TGA %ux%u parsed", w, h);
      log_line(line);
      out->w = w; out->h = h; out->rgba = rgba;
      return 0;
    }
  }
  log_line("d3dx: container not PNG/DDS/BMP/TGA (JPG fails named)");
  return k_e_fail;
}

// D3DX11_IMAGE_INFO / D3DX10_IMAGE_INFO (d3dx11tex.h): nine u32s.
// ResourceDimension is D3D11_RESOURCE_DIMENSION (TEXTURE2D = 3,
// TEXTURE3D = 4); ImageFileFormat is D3DX11_IMAGE_FILE_FORMAT
// (BMP 0, JPG 1, PNG 2, DDS 3, TIFF 4, GIF 5).
struct img_info {
  u32 width;
  u32 height;
  u32 depth;
  u32 array_size;
  u32 mip_levels;
  u32 misc_flags;     // D3D11_RESOURCE_MISC_TEXTURECUBE = 4 for cubemaps
  u32 format;         // DXGI_FORMAT
  u32 resource_type;  // D3D11_RESOURCE_DIMENSION
  u32 image_file_format;
};

// DXGI_FORMAT constants we emit
[[maybe_unused]] constexpr u32 k_dxgi_b8g8r8a8 = 87;
constexpr u32 k_dxgi_r8g8b8a8 = 28;

void fill_info(const img_px& p, img_info* info, u32 file_format) {
  memset(info, 0, sizeof(*info));
  info->width = p.w;
  info->height = p.h;
  info->depth = 1;
  info->array_size = 1;
  info->mip_levels = 1;
  info->format = k_dxgi_r8g8b8a8;
  info->resource_type = 3;  // D3D11_RESOURCE_DIMENSION_TEXTURE2D
  info->image_file_format = file_format;
}

u32 sniff_file_format(const u8* d, u32 bytes) {
  if (bytes >= 4 && memcmp(d, "DDS ", 4) == 0) return 3;
  if (bytes >= 4 && memcmp(d, "\x89PNG", 4) == 0) return 2;
  if (bytes >= 2 && d[0] == 'B' && d[1] == 'M') return 0;
  if (bytes >= 2 && d[0] == 0xFF && d[1] == 0xD8) return 1;
  if (bytes >= 4 && memcmp(d, "GIF8", 4) == 0) return 5;
  return 0;
}

// Native BC pass-through. Returns 0 on success, 1 when the caller
// should fall back to the RGBA8 decode path (not a BC DDS, volume
// texture, a load-info request this path cannot honour, truncated
// face data, or the host device rejecting the format — e.g. BC7 on
// a feature-level-10 device, where BC4/BC5 still decode on CPU).
int create_native_bc(void* device, const void* data, u32 bytes,
                     const void* load_info, void** out_tex,
                     void** out_srv, int log_what) {
  trt_dds_bc_info info;
  if (trt_dds_parse_bc(data, bytes, &info) != 0) return 1;
  if (info.volume) return 1;  // Texture3D creation is a later batch
  u32 want_mips = info.mips;
  if (load_info) {
    // D3DX11_IMAGE_LOAD_INFO: Width, Height, Depth, FirstMipLevel,
    // MipLevels, Usage, BindFlags, CpuAccessFlags, MiscFlags,
    // Format, Filter, MipFilter, pSrcInfo. Only the fields that
    // change what texture we would create are consulted.
    u32 li[10];
    memcpy(li, load_info, sizeof(li));
    if ((li[0] && li[0] != 0xFFFFFFFFu && li[0] != info.w) ||
        (li[1] && li[1] != 0xFFFFFFFFu && li[1] != info.h) ||
        li[3] != 0)
      return 1;  // resize / first-mip requests go through CPU decode
    if (li[9] && li[9] != 0xFFFFFFFFu && li[9] != info.dxgi_format)
      return 1;  // explicit format conversion requested
    if (li[4] && li[4] != 0xFFFFFFFFu && li[4] < want_mips)
      want_mips = li[4];
  }
  const u8* base = (const u8*)data + info.data_offset;
  const u32 avail = bytes - info.data_offset;
  // Face stride in the file is the full chain, even when we upload
  // fewer mips; find the largest mip count whose data is present.
  u64 file_chain = 0;
  for (u32 l = 0; l < info.mips; ++l)
    file_chain += trt_texfmt_bc_mip_bytes(info.block_bytes, info.w,
                                          info.h, l);
  u32 usable = 0;
  for (u32 m = want_mips; m >= 1; --m) {
    u64 chain = 0;
    for (u32 l = 0; l < m; ++l)
      chain += trt_texfmt_bc_mip_bytes(info.block_bytes, info.w,
                                       info.h, l);
    const u64 need =
        (u64)(info.array_size - 1) * file_chain + chain;
    if (need <= avail) {
      usable = m;
      break;
    }
    if (m == 1) break;
  }
  if (!usable) return 1;

  const u32 sub_count = info.array_size * usable;
  subres_data* subs = (subres_data*)calloc(sub_count, sizeof(subres_data));
  if (!subs) return 1;
  for (u32 face = 0; face < info.array_size; ++face) {
    u64 off = (u64)face * file_chain;
    for (u32 l = 0; l < usable; ++l) {
      subres_data& sd = subs[face * usable + l];
      sd.p_sys_mem = base + off;
      sd.sys_mem_pitch = trt_texfmt_bc_row_pitch(
          info.block_bytes, trt_texfmt_mip_dim(info.w, l));
      sd.sys_mem_slice_pitch =
          (u32)trt_texfmt_bc_mip_bytes(info.block_bytes, info.w, info.h, l);
      off += sd.sys_mem_slice_pitch;
    }
  }
  tex2d_desc desc{};
  desc.width = info.w;
  desc.height = info.h;
  desc.mip_levels = usable;
  desc.array_size = info.array_size;
  desc.format = info.dxgi_format;
  desc.sample_count = 1;
  desc.usage = 1;  // IMMUTABLE
  desc.bind_flags = 8;  // SHADER_RESOURCE
  desc.misc = info.cube ? 4u : 0u;  // D3D11_RESOURCE_MISC_TEXTURECUBE
  void* tex = nullptr;
  const int hr = dev_create_texture2d(device, &desc, subs, &tex);
  free(subs);
  char line[160];
  snprintf(line, sizeof(line),
           "d3dx: %s native BC DDS %ux%u dxgi=%u mips=%u array=%u "
           "hr=0x%x tex=%p",
           log_what ? "mem" : "file", info.w, info.h, info.dxgi_format,
           usable, info.array_size, hr, tex);
  log_line(line);
  if (hr != 0 || !tex) return 1;  // host cannot sample it: CPU fallback
  if (out_tex) *out_tex = tex;
  if (out_srv) {
    // D3D11_SHADER_RESOURCE_VIEW_DESC: Format, ViewDimension, union.
    u8 srv_desc[24];
    memset(srv_desc, 0, sizeof(srv_desc));
    u32* sd = (u32*)srv_desc;
    sd[0] = info.dxgi_format;
    if (info.cube && info.array_size > 6) {
      sd[1] = 10;  // TEXTURECUBEARRAY
      sd[2] = 0;   // MostDetailedMip
      sd[3] = usable;
      sd[4] = 0;   // First2DArrayFace
      sd[5] = info.array_size / 6;  // NumCubes
    } else if (info.cube) {
      sd[1] = 9;  // TEXTURECUBE
      sd[2] = 0;
      sd[3] = usable;
    } else if (info.array_size > 1) {
      sd[1] = 5;  // TEXTURE2DARRAY
      sd[2] = 0;
      sd[3] = usable;
      sd[4] = 0;  // FirstArraySlice
      sd[5] = info.array_size;
    } else {
      sd[1] = 4;  // TEXTURE2D
      sd[2] = 0;
      sd[3] = usable;
    }
    const int hr2 = dev_create_srv(device, tex, srv_desc, out_srv);
    if (hr2 != 0) {
      char l2[96];
      snprintf(l2, sizeof(l2), "d3dx: native BC CreateSRV hr=0x%x "
                               "(texture kept)", hr2);
      log_line(l2);
    }
  }
  return 0;
}

// shared: create texture (+ optional SRV) through the guest's device;
// BC DDS natively, everything else as RGBA8.
int create_from_memory(void* device, const void* data, u32 bytes,
                       const void* load_info, void** out_tex,
                       void** out_srv, int log_what) {
  if (!device || !data || !bytes || (!out_tex && !out_srv))
    return k_e_invalidarg;
  if (out_tex) *out_tex = nullptr;
  if (out_srv) *out_srv = nullptr;
  if (out_tex &&
      create_native_bc(device, data, bytes, load_info, out_tex, out_srv,
                       log_what) == 0)
    return 0;
  img_px p{};
  const int rc = parse_any(data, bytes, &p);
  if (rc != 0) return rc;  // named failure from the parser
  if (!out_tex) { free(p.rgba); return 0; }  // info-only callers

  tex2d_desc desc{};
  desc.width = p.w;
  desc.height = p.h;
  desc.mip_levels = 1;
  desc.array_size = 1;
  desc.format = k_dxgi_r8g8b8a8;
  desc.sample_count = 1;
  desc.usage = 1;  // IMMUTABLE
  desc.bind_flags = 8;
  subres_data sd{};
  sd.p_sys_mem = p.rgba;
  sd.sys_mem_pitch = p.w * 4;
  void* tex = nullptr;
  const int hr = dev_create_texture2d(device, &desc, &sd, &tex);
  free(p.rgba);
  char line[128];
  snprintf(line, sizeof(line),
           "d3dx: %s CreateTexture2D %ux%u hr=0x%x tex=%p", log_what ? "mem" : "file",
           p.w, p.h, hr, tex);
  log_line(line);
  if (hr != 0) return hr;
  if (out_tex) *out_tex = tex;
  if (out_srv && tex) {
    // D3D11_SRV_DIMENSION_TEXTURE2D = 4, first element 0, mip count -1.
    // D3D11_TEX2D_SRV = { MostDetailedMip u32, MipLevels u32 } = 8 bytes;
    // D3D11_SHADER_RESOURCE_VIEW_DESC = { Format u32, ViewDimension u32,
    // union 8 bytes } = 16 bytes. All zeros + dimension 4 works for a
    // full mip chain view of a single-mip texture.
    u8 srv_desc[16];
    memset(srv_desc, 0, sizeof(srv_desc));
    ((u32*)srv_desc)[1] = 4;  // ViewDimension = TEXTURE2D
    const int hr2 = dev_create_srv(device, tex, srv_desc, out_srv);
    if (hr2 != 0) {
      char l2[96];
      snprintf(l2, sizeof(l2), "d3dx: CreateSRV hr=0x%x (texture kept)", hr2);
      log_line(l2);
      // the texture is still valid; only the view failed
    }
  }
  return 0;
}

}  // namespace

// D3DX9/10/11 must see the same mounted files as CreateFile, including
// redirected writes and disc paths. Never pass a guest path to host fopen.
void* TRT_STDCALL trt_CreateFileA(const char*, u32, u32, void*, u32, u32, void*);
void* TRT_STDCALL trt_CreateFileW(const u16*, u32, u32, void*, u32, u32, void*);
int TRT_STDCALL trt_CloseHandle(void*);
int TRT_STDCALL trt_FlushFileBuffers(void*);
int TRT_STDCALL trt_ReadFile(void*, void*, u32, u32*, void*);
int TRT_STDCALL trt_WriteFile(void*, const void*, u32, u32*, void*);
u32 TRT_STDCALL trt_GetFileSize(void*, u32*);

static void* d3dx_open(const char* a, const u16* w, bool writing) {
  const u32 mode = writing ? 0x40000000u : 0x80000000u;
  const u32 creation = writing ? 2u : 3u;  // CREATE_ALWAYS / OPEN_EXISTING
  if (w && *w) {
    size_t i = 0;
    while (i < 1024 && w[i]) ++i;
    if (i == 1024) return nullptr;
    return trt_CreateFileW(w, mode, 1, nullptr, creation, 0, nullptr);
  }
  if (!a || !*a || strnlen(a, 1024) == 1024)
    return nullptr;
  return trt_CreateFileA(a, mode, 1, nullptr, creation, 0, nullptr);
}

static u8* d3dx_read(void* file, u32* size) {
  if (!file || file == (void*)(uintptr_t)-1) return nullptr;
  u32 hi = 0, got = 0;
  const u32 bytes = trt_GetFileSize(file, &hi);
  u8* data = !hi && bytes != 0xffffffffu ? (u8*)malloc(bytes ? bytes : 1) : nullptr;
  const bool ok = data && (!bytes || (trt_ReadFile(file, data, bytes, &got, nullptr) &&
                                      got == bytes));
  trt_CloseHandle(file);
  if (!ok) { free(data); return nullptr; }
  *size = bytes;
  return data;
}

u8* read_guest_file_utf8(const char* path, u32* size) {
  if (!size) return nullptr;
  *size = 0;
  return d3dx_read(d3dx_open(path, nullptr, false), size);
}

u8* read_guest_file_utf16(const u16* path, u32* size) {
  if (!size) return nullptr;
  *size = 0;
  return d3dx_read(d3dx_open(nullptr, path, false), size);
}

int trt_d3dx_write_file(const char* a, const u16* w, const u8* data, u32 bytes) {
  if (!data || !bytes) return k_e_invalidarg;
  void* file = d3dx_open(a, w, true);
  if (!file || file == (void*)(uintptr_t)-1) return (int)0x80070002u;
  u32 put = 0;
  const bool ok = trt_WriteFile(file, data, bytes, &put, nullptr) && put == bytes &&
                  trt_FlushFileBuffers(file);
  const bool closed = trt_CloseHandle(file);
  return ok && closed ? 0 : k_e_fail;
}

// ---------------------------------------------------------------------------
// exports — d3dx11 first (the current generation), d3dx10 aliases it
// ---------------------------------------------------------------------------

// D3DX11GetImageInfoFromMemory(src, size, info)
int TRT_GUEST_ABI dx11_GetImageInfoFromMemory(const void* data, u32 bytes,
                                              void* info) {
  if (!data || !bytes || !info) return k_e_invalidarg;
  trt_dds_bc_info bc;
  if (trt_dds_parse_bc(data, bytes, &bc) == 0) {
    img_info* ii = (img_info*)info;
    memset(ii, 0, sizeof(*ii));
    ii->width = bc.w;
    ii->height = bc.h;
    ii->depth = bc.depth;
    ii->array_size = bc.array_size;
    ii->mip_levels = bc.mips;
    ii->misc_flags = bc.cube ? 4u : 0u;
    ii->format = bc.dxgi_format;
    ii->resource_type = bc.volume ? 4u : 3u;  // TEXTURE3D / TEXTURE2D
    ii->image_file_format = 3;                // DDS
    return 0;
  }
  img_px p{};
  const int rc = parse_any(data, bytes, &p);
  if (rc != 0) return rc;
  free(p.rgba);
  fill_info(p, (img_info*)info, sniff_file_format((const u8*)data, bytes));
  return 0;
}

int TRT_GUEST_ABI dx11_GetImageInfoFromFileW(const u16* path, void* info) {
  u32 bytes = 0;
  u8* data = path ? read_guest_file_utf16(path, &bytes) : nullptr;
  if (!data) return k_e_fail;
  const int rc = dx11_GetImageInfoFromMemory(data, bytes, info);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx11_GetImageInfoFromFileA(const char* path, void* info) {
  u32 bytes = 0;
  u8* data = path ? read_guest_file_utf8(path, &bytes) : nullptr;
  if (!data) return k_e_fail;
  const int rc = dx11_GetImageInfoFromMemory(data, bytes, info);
  free(data);
  return rc;
}

// D3DX11CreateTextureFromMemory(device, src, size, load_info, tex, hr)
int TRT_GUEST_ABI dx11_CreateTextureFromMemory(void* device, const void* data,
                                               u32 bytes, void* load_info,
                                               void** out_tex, void* hr_out) {
  if (hr_out) *(int*)hr_out = 0;
  return create_from_memory(device, data, bytes, load_info, out_tex,
                            nullptr, 1);
}

// D3DX11CreateTextureFromFileW(device, path, load_info, tex, hr)
int TRT_GUEST_ABI dx11_CreateTextureFromFileW(void* device, const u16* path,
                                              void* load_info, void** out_tex,
                                              void* hr_out) {
  if (hr_out) *(int*)hr_out = 0;
  if (!path) return k_e_invalidarg;
  u32 bytes = 0;
  u8* data = read_guest_file_utf16(path, &bytes);
  if (!data) return 0x80070002;  // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
  const int rc = create_from_memory(device, data, bytes, load_info, out_tex,
                                nullptr, 0);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx11_CreateTextureFromFileA(void* device, const char* path,
                                              void* load_info, void** out_tex,
                                              void* hr_out) {
  if (hr_out) *(int*)hr_out = 0;
  if (!path) return k_e_invalidarg;
  u32 bytes = 0;
  u8* data = read_guest_file_utf8(path, &bytes);
  if (!data) return 0x80070002;
  const int rc = create_from_memory(device, data, bytes, load_info, out_tex,
                                nullptr, 0);
  free(data);
  return rc;
}

// D3DX11CreateShaderResourceViewFromMemory(device, src, size, load_info,
//                                          tex_out, srv_out, hr)
int TRT_GUEST_ABI dx11_CreateSRVFromMemory(void* device, const void* data,
                                           u32 bytes, void* load_info,
                                           void** out_tex, void** out_srv,
                                           void* hr_out) {
  if (hr_out) *(int*)hr_out = 0;
  return create_from_memory(device, data, bytes, load_info, out_tex,
                            out_srv, 1);
}

int TRT_GUEST_ABI dx11_CreateSRVFromFileW(void* device, const u16* path,
                                          void* load_info, void** out_tex,
                                          void** out_srv, void* hr_out) {
  if (hr_out) *(int*)hr_out = 0;
  if (!path) return k_e_invalidarg;
  u32 bytes = 0;
  u8* data = read_guest_file_utf16(path, &bytes);
  if (!data) return 0x80070002;
  const int rc = create_from_memory(device, data, bytes, load_info, out_tex,
                                out_srv, 0);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx11_CreateSRVFromFileA(void* device, const char* path,
                                          void* load_info, void** out_tex,
                                          void** out_srv, void* hr_out) {
  if (hr_out) *(int*)hr_out = 0;
  if (!path) return k_e_invalidarg;
  u32 bytes = 0;
  u8* data = read_guest_file_utf8(path, &bytes);
  if (!data) return 0x80070002;
  const int rc = create_from_memory(device, data, bytes, load_info, out_tex,
                                out_srv, 0);
  free(data);
  return rc;
}

// D3DX10 same names/shapes one generation earlier — alias everything
int TRT_GUEST_ABI dx10_GetImageInfoFromMemory(const void* data, u32 bytes,
                                              void* info) {
  return dx11_GetImageInfoFromMemory(data, bytes, info);
}
int TRT_GUEST_ABI dx10_CreateTextureFromMemory(void* device, const void* data,
                                               u32 bytes, void* load_info,
                                               void** out_tex, void* hr_out) {
  return dx11_CreateTextureFromMemory(device, data, bytes, load_info, out_tex,
                                      hr_out);
}
int TRT_GUEST_ABI dx10_CreateTextureFromFileW(void* device, const u16* path,
                                              void* load_info, void** out_tex,
                                              void* hr_out) {
  return dx11_CreateTextureFromFileW(device, path, load_info, out_tex, hr_out);
}
int TRT_GUEST_ABI dx10_CreateSRVFromMemory(void* device, const void* data,
                                           u32 bytes, void* load_info,
                                           void** out_tex, void** out_srv,
                                           void* hr_out) {
  return dx11_CreateSRVFromMemory(device, data, bytes, load_info, out_tex,
                                  out_srv, hr_out);
}

// D3DX11CompileFromFile: read the file, hand the source to a real
// D3DCompile. The host sets the compiler through trt_d3dx_set_compiler
// (it links d3dcompiler.lib and compiles its own shaders already); a
// guest-imported D3DCompile goes straight to the console's SYSTEM
// d3dcompiler_47 and never reaches here.
using d3dcompile_t = int (TRT_GUEST_ABI *)(const void*, size_t, const void*,
                                           const void*, const void*, const char*,
                                           const char*, u32, u32, void**,
                                           void**);
d3dcompile_t g_real_d3dcompile = nullptr;

void trt_d3dx_set_compiler(void* fn) { g_real_d3dcompile = (d3dcompile_t)fn; }
void* trt_d3dx_get_compiler(void) { return (void*)g_real_d3dcompile; }

int TRT_GUEST_ABI dx11_CompileFromMemory(const char* src_data, size_t src_len,
                                          const char* src_name,
                                          const void* defines,
                                          const void* includes,
                                          const char* entry, const char* target,
                                          u32 flags1, u32 flags2,
                                          void* /*pump*/, void** out_code,
                                          void** out_errors, int* out_hr) {
  if (out_code) *out_code = nullptr;
  if (out_errors) *out_errors = nullptr;
  if (!src_data || src_len == 0 || !out_code) {
    if (out_hr) *out_hr = k_e_invalidarg;
    return k_e_invalidarg;
  }
  const auto perf_t0 = std::chrono::steady_clock::now();
  int hr = g_real_d3dcompile
               ? g_real_d3dcompile(src_data, src_len, src_name, defines,
                                   includes, entry, target, flags1, flags2,
                                   out_code, out_errors)
               : (int)0x80004001u;  // E_NOTIMPL when compiler not bound
  if (g_real_d3dcompile) perf_note_compile(perf_t0, hr);
  if (out_hr) *out_hr = hr;
  return hr;
}

int TRT_GUEST_ABI dx11_CompileFromFileW(const u16* path, const void* defines,
                                        const void* includes,
                                        const char* entry, const char* target,
                                        u32 flags, u32 flags2, void** out_code,
                                        void** out_errors) {
  if (!path || !out_code) return k_e_invalidarg;
  *out_code = nullptr;
  if (out_errors) *out_errors = nullptr;
  u32 bytes = 0;
  u8* src = read_guest_file_utf16(path, &bytes);
  if (!src) return 0x80070002;
  if (!g_real_d3dcompile) {
    // the loader bound d3dcompiler_47 as a delay-import stub; the real
    // module is loaded via LoadLibrary in the boot path. Use the module
    // table's resolver: GetProcAddress-equivalent through pe_exports.
    log_line(
        "d3dx: CompileFromFile - no real d3dcompiler bound (shader compiles "
        "need the SYSTEM d3dcompiler_47 loaded by the host first)");
    free(src);
    return k_e_notimpl;
  }
  const auto perf_t0 = std::chrono::steady_clock::now();
  const int hr = g_real_d3dcompile(src, bytes, defines, includes, nullptr,
                                   entry, target, flags, flags2, out_code,
                                   out_errors);
  perf_note_compile(perf_t0, hr);
  free(src);
  char line[128];
  snprintf(line, sizeof(line), "d3dx: CompileFromFile(%s) hr=0x%x",
           target ? target : "?", hr);
  log_line(line);
  return hr;
}

int TRT_GUEST_ABI dx11_SaveTextureToFileW(void* ctx, void* res, u32 fmt, const u16* file) {
  (void)ctx; (void)res; (void)fmt; (void)file;
  return 0;
}
int TRT_GUEST_ABI dx11_SaveTextureToFileA(void* ctx, void* res, u32 fmt, const char* file) {
  (void)ctx; (void)res; (void)fmt; (void)file;
  return 0;
}

namespace {

struct d3dx_blob {
  const void** vtbl;
  std::atomic<u32> refcount;
  size_t size;
  u8* data;
};

int TRT_GUEST_ABI d3dx_blob_qi(void* self, const void* riid, void** ppv) {
  (void)riid;
  if (!ppv) return k_e_invalidarg;
  *ppv = self;
  ((d3dx_blob*)self)->refcount.fetch_add(1, std::memory_order_relaxed);
  return 0;
}

u32 TRT_GUEST_ABI d3dx_blob_addref(void* self) {
  return ((d3dx_blob*)self)->refcount.fetch_add(1, std::memory_order_relaxed) + 1u;
}

u32 TRT_GUEST_ABI d3dx_blob_release(void* self) {
  auto* b = (d3dx_blob*)self;
  const u32 r = b->refcount.fetch_sub(1, std::memory_order_acq_rel) - 1u;
  if (r == 0) {
    free(b->data);
    delete b;
  }
  return r;
}

void* TRT_GUEST_ABI d3dx_blob_ptr(void* self) {
  return ((d3dx_blob*)self)->data;
}

size_t TRT_GUEST_ABI d3dx_blob_size(void* self) {
  return ((d3dx_blob*)self)->size;
}

const void* k_d3dx_blob_vtbl[5] = {
    (const void*)&d3dx_blob_qi,
    (const void*)&d3dx_blob_addref,
    (const void*)&d3dx_blob_release,
    (const void*)&d3dx_blob_ptr,
    (const void*)&d3dx_blob_size,
};

d3dx_blob* alloc_d3dx_blob(const void* bytes, size_t size) {
  auto* b = new (std::nothrow) d3dx_blob();
  if (!b) return nullptr;
  b->vtbl = k_d3dx_blob_vtbl;
  b->refcount.store(1u, std::memory_order_relaxed);
  b->size = size;
  b->data = nullptr;
  if (size > 0) {
    b->data = (u8*)malloc(size);
    if (!b->data) {
      delete b;
      return nullptr;
    }
    if (bytes) memcpy(b->data, bytes, size);
    else memset(b->data, 0, size);
  }
  return b;
}

constexpr u32 make_fourcc(char a, char b, char c, char d) {
  return (u32)(u8)a | ((u32)(u8)b << 8) | ((u32)(u8)c << 16) | ((u32)(u8)d << 24);
}

constexpr size_t k_dxbc_header_size = 32;
constexpr u32 k_max_dxbc_chunks = 64;
constexpr int k_e_outofmemory = 0x8007000e;

struct dxbc_chunk {
  const u8* header;
  u32 tag;
  u32 size;
};

struct dxbc_container {
  dxbc_chunk chunks[k_max_dxbc_chunks];
  u32 count;
  u32 size;
};

u32 read_u32(const u8* bytes) {
  u32 value;
  memcpy(&value, bytes, sizeof(value));
  return value;
}

void write_u32(u8* bytes, u32 value) {
  memcpy(bytes, &value, sizeof(value));
}

bool read_dxbc(const void* data, size_t size, dxbc_container& container) {
  if (!data || size < k_dxbc_header_size) return false;
  const auto* bytes = static_cast<const u8*>(data);
  if (memcmp(bytes, "DXBC", 4) != 0 || read_u32(bytes + 20) != 1) return false;
  container.size = read_u32(bytes + 24);
  container.count = read_u32(bytes + 28);
  const size_t table_end = k_dxbc_header_size + sizeof(u32) * size_t(container.count);
  if (container.count > k_max_dxbc_chunks ||
      table_end > container.size || container.size > size) return false;
  for (u32 i = 0; i < container.count; ++i) {
    const u32 offset = read_u32(bytes + k_dxbc_header_size + 4u * i);
    if (offset < table_end || offset > container.size - 8) return false;
    const auto* header = bytes + offset;
    const u32 length = read_u32(header + 4);
    if (length > container.size - offset - 8) return false;
    for (u32 j = 0; j < i; ++j) {
      const auto& prior = container.chunks[j];
      if (header < prior.header + 8 + prior.size && prior.header < header + 8 + length)
        return false;
    }
    container.chunks[i] = {header, read_u32(header), length};
  }
  return true;
}

d3dx_blob* write_dxbc(const dxbc_chunk* chunks, u32 count) {
  const size_t header_size = k_dxbc_header_size + sizeof(u32) * count;
  size_t size = header_size;
  for (u32 i = 0; i < count; ++i) {
    size = (size + 3u) & ~size_t(3);
    size += 8u + size_t(chunks[i].size);
  }
  if (size > UINT32_MAX) return nullptr;
  auto* blob = alloc_d3dx_blob(nullptr, size);
  if (!blob) return nullptr;
  u8* bytes = blob->data;
  memcpy(bytes, "DXBC", 4);
  write_u32(bytes + 20, 1);
  write_u32(bytes + 24, static_cast<u32>(size));
  write_u32(bytes + 28, count);
  size_t offset = header_size;
  for (u32 i = 0; i < count; ++i) {
    offset = (offset + 3u) & ~size_t(3);
    write_u32(bytes + k_dxbc_header_size + 4u * i, static_cast<u32>(offset));
    const size_t chunk_size = 8u + size_t(chunks[i].size);
    memcpy(bytes + offset, chunks[i].header, chunk_size);
    offset += chunk_size;
  }
  trt_dxbc_checksum(bytes + 20, static_cast<u32>(size - 20), bytes + 4);
  return blob;
}

constexpr u32 k_input_signature = 1, k_output_signature = 2, k_patch_signature = 4;

u32 signature_kind(u32 tag) {
  switch (tag) {
    case make_fourcc('I','S','G','N'):
    case make_fourcc('I','S','G','1'): return k_input_signature;
    case make_fourcc('O','S','G','N'):
    case make_fourcc('O','S','G','1'):
    case make_fourcc('O','S','G','5'): return k_output_signature;
    case make_fourcc('P','C','S','G'):
    case make_fourcc('P','S','G','1'): return k_patch_signature;
    default: return 0;
  }
}

bool match_raw_blob_part(u32 part, u32 fourcc) {
  switch (part) {
    case 5: return fourcc == make_fourcc('S','D','B','G') || fourcc == make_fourcc('S','P','D','B');
    case 6: return fourcc == make_fourcc('A','o','n','9') ||
                   fourcc == make_fourcc('S','H','D','R') || fourcc == make_fourcc('S','H','E','X');
    case 7: return fourcc == make_fourcc('X','N','A','P');
    case 8: return fourcc == make_fourcc('X','N','A','S');
    case 9: return fourcc == make_fourcc('S','P','D','B');
    case 10: return fourcc == make_fourcc('P','R','I','V');
    case 11: return fourcc == make_fourcc('R','T','S','0');
    case 12: return fourcc == make_fourcc('I','L','D','N');
    default: return false;
  }
}

bool strip_chunk(u32 tag, u32 flags) {
  switch (tag) {
    case make_fourcc('R','D','E','F'):
    case make_fourcc('S','T','A','T'):
    case make_fourcc('R','D','1','1'): return (flags & 1u) != 0;
    case make_fourcc('S','D','B','G'):
    case make_fourcc('S','P','D','B'):
    case make_fourcc('I','L','D','N'): return (flags & 2u) != 0;
    case make_fourcc('P','R','I','V'): return (flags & 8u) != 0;
    default: return false;
  }
}

}  // namespace

int TRT_GUEST_ABI trt_D3DCreateBlob(size_t size, void** out_blob) {
  if (!out_blob) return k_e_invalidarg;
  *out_blob = nullptr;
  d3dx_blob* b = alloc_d3dx_blob(nullptr, size);
  if (!b) return (int)0x8007000Eu;  // E_OUTOFMEMORY
  *out_blob = b;
  return 0;
}

int TRT_GUEST_ABI trt_D3DGetBlobPart(const void* src_data, size_t src_size,
                                     u32 part, u32 flags, void** out_part) {
  if (!out_part) return k_e_invalidarg;
  *out_part = nullptr;
  if (!src_data || src_size < k_dxbc_header_size || flags) return k_e_invalidarg;
  dxbc_container container{};
  if (!read_dxbc(src_data, src_size, container)) return k_e_fail;

  constexpr u32 signature_masks[] = {k_input_signature, k_output_signature,
      k_input_signature | k_output_signature, k_patch_signature,
      k_input_signature | k_output_signature | k_patch_signature};
  if (part < sizeof(signature_masks) / sizeof(signature_masks[0])) {
    const u32 requested = signature_masks[part];
    dxbc_chunk signatures[3];
    u32 count = 0, found = 0;
    for (u32 i = 0; i < container.count; ++i) {
      const auto& chunk = container.chunks[i];
      const u32 kind = signature_kind(chunk.tag);
      if (!(requested & kind)) continue;
      if (found & kind) return k_e_fail;
      found |= kind;
      signatures[count++] = chunk;
    }
    if (found != requested) return k_e_fail;
    *out_part = write_dxbc(signatures, count);
    return *out_part ? 0 : k_e_outofmemory;
  }

  for (u32 i = 0; i < container.count; ++i) {
    const auto& chunk = container.chunks[i];
    if (!match_raw_blob_part(part, chunk.tag)) continue;
    *out_part = alloc_d3dx_blob(chunk.header + 8, chunk.size);
    return *out_part ? 0 : k_e_outofmemory;
  }
  return k_e_fail;
}

int TRT_GUEST_ABI trt_D3DStripShader(const void* bytecode, size_t length,
                                     u32 strip_flags, void** out_stripped) {
  if (!out_stripped) return k_e_invalidarg;
  *out_stripped = nullptr;
  if (!bytecode || length < k_dxbc_header_size) return k_e_invalidarg;
  dxbc_container container{};
  if (!read_dxbc(bytecode, length, container)) return k_e_fail;

  u32 kept = 0;
  for (u32 i = 0; i < container.count; ++i) {
    const auto& chunk = container.chunks[i];
    if (!strip_chunk(chunk.tag, strip_flags)) container.chunks[kept++] = chunk;
  }
  *out_stripped = kept == container.count
      ? alloc_d3dx_blob(bytecode, container.size) : write_dxbc(container.chunks, kept);
  return *out_stripped ? 0 : k_e_outofmemory;
}

// ---- D3DX10 matrix helpers: same row-major float[16] convention and exact
// formulas as the D3DX9 bridge (D3DX10 kept the D3DX9 matrix layout). ----
static float* TRT_GUEST_ABI dx10_MatrixTranslation(float* out, float x,
                                                   float y, float z) {
  for (int i = 0; i < 16; ++i) out[i] = 0.0f;
  out[0] = out[5] = out[10] = out[15] = 1.0f;
  out[12] = x; out[13] = y; out[14] = z;
  return out;
}
static float* TRT_GUEST_ABI dx10_MatrixScaling(float* out, float x, float y,
                                               float z) {
  for (int i = 0; i < 16; ++i) out[i] = 0.0f;
  out[0] = x; out[5] = y; out[10] = z; out[15] = 1.0f;
  return out;
}
static float* TRT_GUEST_ABI dx10_MatrixMultiply(float* out, const float* a,
                                                const float* b) {
  float r[16];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      float s = 0.0f;
      for (int k = 0; k < 4; ++k) s += a[i * 4 + k] * b[k * 4 + j];
      r[i * 4 + j] = s;
    }
  for (int i = 0; i < 16; ++i) out[i] = r[i];
  return out;
}
static float* TRT_GUEST_ABI dx10_MatrixOrthoOffCenterLH(float* out, float l,
                                                        float r, float b,
                                                        float t, float zn,
                                                        float zf) {
  for (int i = 0; i < 16; ++i) out[i] = 0.0f;
  out[0] = 2.0f / (r - l);
  out[5] = 2.0f / (t - b);
  out[10] = 1.0f / (zf - zn);
  out[12] = (l + r) / (l - r);
  out[13] = (t + b) / (b - t);
  out[14] = zn / (zn - zf);
  out[15] = 1.0f;
  return out;
}
// ID3DX10Font is a full text renderer; creation fails visibly for now so
// the import resolves and the caller sees a clean D3DERR-style failure.
static int TRT_GUEST_ABI dx10_CreateFontW(void*, i32, u32, u32, u32, int, u32,
                                          u32, u32, u32, const u16*, void** out) {
  if (out) *out = nullptr;
  return (int)0x80004001;  // E_NOTIMPL
}

// D3DX11CheckVersion/D3DX10CheckVersion: TRUE when the header version the
// game was built against is no newer than this bridge's D3DX surface
// (43-era redist through the final 47). A newer request fails named so
// the game sees the same verdict a too-old real DLL would give.
static int TRT_GUEST_ABI dx11_CheckVersion(u32 d3dx_version, u32 sdk_version) {
  (void)sdk_version;
  return d3dx_version <= 47 ? 1 : 0;
}
static int TRT_GUEST_ABI dx10_CheckVersion(u32 d3dx_version, u32 sdk_version) {
  (void)sdk_version;
  return d3dx_version <= 43 ? 1 : 0;
}

const trt_named_fn k_d3dx_fns[] = {
    {"D3DX11CheckVersion", (void*)&dx11_CheckVersion},
    {"D3DX10CheckVersion", (void*)&dx10_CheckVersion},
    {"D3DX11SaveTextureToFileW", (void*)&dx11_SaveTextureToFileW},
    {"D3DX11SaveTextureToFileA", (void*)&dx11_SaveTextureToFileA},
    {"D3DX11GetImageInfoFromMemory", (void*)&dx11_GetImageInfoFromMemory},
    {"D3DX11GetImageInfoFromFileW", (void*)&dx11_GetImageInfoFromFileW},
    {"D3DX11GetImageInfoFromFileA", (void*)&dx11_GetImageInfoFromFileA},
    {"D3DX11CreateTextureFromMemory", (void*)&dx11_CreateTextureFromMemory},
    {"D3DX11CreateTextureFromFileW", (void*)&dx11_CreateTextureFromFileW},
    {"D3DX11CreateTextureFromFileA", (void*)&dx11_CreateTextureFromFileA},
    {"D3DX11CreateShaderResourceViewFromMemory",
     (void*)&dx11_CreateSRVFromMemory},
    {"D3DX11CreateShaderResourceViewFromFileW", (void*)&dx11_CreateSRVFromFileW},
    {"D3DX11CreateShaderResourceViewFromFileA", (void*)&dx11_CreateSRVFromFileA},
    {"D3DX11CompileFromFile", (void*)&dx11_CompileFromFileW},
    {"D3DX11CompileFromMemory", (void*)&dx11_CompileFromMemory},
    {"D3DX11SaveTextureToFileW", (void*)&dx11_SaveTextureToFileW},
    // d3dx10 aliases
    {"D3DX10GetImageInfoFromMemory", (void*)&dx10_GetImageInfoFromMemory},
    {"D3DX10CreateTextureFromMemory", (void*)&dx10_CreateTextureFromMemory},
    {"D3DX10CreateTextureFromFileW", (void*)&dx10_CreateTextureFromFileW},
    {"D3DX10CreateShaderResourceViewFromMemory",
     (void*)&dx10_CreateSRVFromMemory},
    {"D3DXMatrixTranslation", (void*)&dx10_MatrixTranslation},
    {"D3DXMatrixScaling", (void*)&dx10_MatrixScaling},
    {"D3DXMatrixMultiply", (void*)&dx10_MatrixMultiply},
    {"D3DXMatrixOrthoOffCenterLH", (void*)&dx10_MatrixOrthoOffCenterLH},
    {"D3DX10CreateFontW", (void*)&dx10_CreateFontW},
};

int trt_bridge_register_d3dx(void) {
  // d3dx11: the D3D11 generation (43 = the redist era, 47 = the last)
  trt_module_register("d3dx11_43.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  trt_module_register("d3dx11_47.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  // d3dx10: the D3D10 generation (33..39 redist-era version spread + 43)
  trt_module_register("d3dx10_43.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  trt_module_register("d3dx10_42.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  trt_module_register("d3dx10_41.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  trt_module_register("d3dx10_40.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  trt_module_register("d3dx10_39.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  trt_module_register("d3dx10_38.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  trt_module_register("d3dx10_37.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  trt_module_register("d3dx10_36.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  trt_module_register("d3dx10_35.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  trt_module_register("d3dx10_34.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  trt_module_register("d3dx10_33.dll", TRT_ROUTE_BUILTIN, k_d3dx_fns,
                      (int)(sizeof(k_d3dx_fns) / sizeof(k_d3dx_fns[0])));
  // d3dcompiler fallback surface (registered TRT_ROUTE_SYSTEM so console OS
  // d3dcompiler_47 is preferred when present, falling back to real DXBC parsing
  // when offline or when a desktop export is absent on UWP)
  static const trt_named_fn k_d3dcompiler_fns[] = {
      {"D3DCreateBlob", (void*)&trt_D3DCreateBlob},
      {"D3DGetBlobPart", (void*)&trt_D3DGetBlobPart},
      {"D3DStripShader", (void*)&trt_D3DStripShader},
  };
  const int n_comp = (int)(sizeof(k_d3dcompiler_fns) / sizeof(k_d3dcompiler_fns[0]));
  trt_module_register("d3dcompiler_47.dll", TRT_ROUTE_SYSTEM, k_d3dcompiler_fns, n_comp);
  trt_module_register("d3dcompiler_46.dll", TRT_ROUTE_SYSTEM, k_d3dcompiler_fns, n_comp);
  trt_module_register("d3dcompiler_43.dll", TRT_ROUTE_SYSTEM, k_d3dcompiler_fns, n_comp);
  return 0;
}

}  // extern "C"

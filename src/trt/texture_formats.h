// tiramisu/src/trt/texture_formats.h
// Shared block-compressed texture format tables (BC1-BC7).
//
// One source of truth for the four naming systems that meet in this
// codebase, so the D3D9/D3D8 bridges, the GL bridge, the DDS parsers
// (bridge_img / d3dx9 surface / d3dx10-11) and the host backends cannot
// drift apart:
//   - D3DFORMAT fourccs:  DXT1..DXT5, ATI1 (BC4), ATI2 (BC5)
//   - DXGI_FORMAT values: BC1..BC7 typeless/UNORM/SRGB/SNORM/UF16/SF16
//   - OpenGL internal formats: S3TC, RGTC (BC4/5), BPTC (BC6H/7)
//   - DDS fourccs are the D3DFORMAT fourccs; DX10 DDS carries DXGI.
//
// Semantics notes (the traps):
//   - DXT2 is BC2 with premultiplied alpha, DXT4 is BC3 premultiplied.
//     The block layout is byte-identical to BC2/BC3, so native upload
//     as BC2/BC3 is correct except the sampler returns premultiplied
//     colour where a D3D9 driver would un-premultiply. That matches
//     what D3D9On12-style layers do and is far closer than white.
//   - ATI1/ATI2 sample as (R,0,0,1) / (R,G,0,1), exactly like BC4/BC5
//     UNORM. CPU decoders here reproduce the hardware channel layout
//     so shaders written for either path see the same texel.
//   - BC4/BC5 SNORM and BC6H/BC7 have no D3DFORMAT equivalent. The
//     DXGI->D3D9 mapping returns 0 for them (honest unsupported in
//     the D3D9/D3DX9 lane) instead of silently dropping the sign or
//     the HDR range; the D3DX10/11 lane passes them through natively.
//   - Typeless DXGI BC formats cannot be sampled directly; the
//     UNORM variant is the canonical view for DDS data.
//
// Pure header, C-compatible, no state. Every function returns 0 for
// "not a format this table knows" so callers fail named instead of
// guessing a layout.
#ifndef TIRAMISU_TEXTURE_FORMATS_H
#define TIRAMISU_TEXTURE_FORMATS_H

#include "trt.h"

// ---- D3DFORMAT / DDS fourccs (little-endian character order) ----
#define TRT_FOURCC_DXT1 0x31545844u  // 'DXT1' BC1
#define TRT_FOURCC_DXT2 0x32545844u  // 'DXT2' BC2 premultiplied
#define TRT_FOURCC_DXT3 0x33545844u  // 'DXT3' BC2
#define TRT_FOURCC_DXT4 0x34545844u  // 'DXT4' BC3 premultiplied
#define TRT_FOURCC_DXT5 0x35545844u  // 'DXT5' BC3
#define TRT_FOURCC_ATI1 0x31495441u  // 'ATI1' BC4_UNORM
#define TRT_FOURCC_ATI2 0x32495441u  // 'ATI2' BC5_UNORM
#define TRT_FOURCC_DX10 0x30315844u  // 'DX10' DDS DXGI header follows

// ---- DXGI_FORMAT values for the BC family (dxgiformat.h) ----
#define TRT_DXGI_BC1_TYPELESS 70u
#define TRT_DXGI_BC1_UNORM 71u
#define TRT_DXGI_BC1_UNORM_SRGB 72u
#define TRT_DXGI_BC2_TYPELESS 73u
#define TRT_DXGI_BC2_UNORM 74u
#define TRT_DXGI_BC2_UNORM_SRGB 75u
#define TRT_DXGI_BC3_TYPELESS 76u
#define TRT_DXGI_BC3_UNORM 77u
#define TRT_DXGI_BC3_UNORM_SRGB 78u
#define TRT_DXGI_BC4_TYPELESS 79u
#define TRT_DXGI_BC4_UNORM 80u
#define TRT_DXGI_BC4_SNORM 81u
#define TRT_DXGI_BC5_TYPELESS 82u
#define TRT_DXGI_BC5_UNORM 83u
#define TRT_DXGI_BC5_SNORM 84u
#define TRT_DXGI_BC6H_TYPELESS 94u
#define TRT_DXGI_BC6H_UF16 95u
#define TRT_DXGI_BC6H_SF16 96u
#define TRT_DXGI_BC7_TYPELESS 97u
#define TRT_DXGI_BC7_UNORM 98u
#define TRT_DXGI_BC7_UNORM_SRGB 99u

// ---- OpenGL compressed internal formats ----
// EXT_texture_compression_s3tc
#define TRT_GL_COMPRESSED_RGB_S3TC_DXT1 0x83F0u
#define TRT_GL_COMPRESSED_RGBA_S3TC_DXT1 0x83F1u
#define TRT_GL_COMPRESSED_RGBA_S3TC_DXT3 0x83F2u
#define TRT_GL_COMPRESSED_RGBA_S3TC_DXT5 0x83F3u
// EXT_texture_sRGB (sRGB S3TC)
#define TRT_GL_COMPRESSED_SRGB_S3TC_DXT1 0x8C4Cu
#define TRT_GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1 0x8C4Du
#define TRT_GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3 0x8C4Eu
#define TRT_GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5 0x8C4Fu
// ARB_texture_compression_rgtc (core in GL 3.0)
#define TRT_GL_COMPRESSED_RED_RGTC1 0x8DBBu
#define TRT_GL_COMPRESSED_SIGNED_RED_RGTC1 0x8DBCu
#define TRT_GL_COMPRESSED_RG_RGTC2 0x8DBDu
#define TRT_GL_COMPRESSED_SIGNED_RG_RGTC2 0x8DBEu
// ARB_texture_compression_bptc (core in GL 4.2)
#define TRT_GL_COMPRESSED_RGBA_BPTC_UNORM 0x8E8Cu
#define TRT_GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM 0x8E8Du
#define TRT_GL_COMPRESSED_RGB_BPTC_SIGNED_FLOAT 0x8E8Eu
#define TRT_GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT 0x8E8Fu

// Bytes per 4x4 block for a DXGI BC format; 0 when not BC.
static inline u32 trt_texfmt_dxgi_block_bytes(u32 dxgi) {
  switch (dxgi) {
    case TRT_DXGI_BC1_TYPELESS: case TRT_DXGI_BC1_UNORM:
    case TRT_DXGI_BC1_UNORM_SRGB:
    case TRT_DXGI_BC4_TYPELESS: case TRT_DXGI_BC4_UNORM:
    case TRT_DXGI_BC4_SNORM:
      return 8u;
    case TRT_DXGI_BC2_TYPELESS: case TRT_DXGI_BC2_UNORM:
    case TRT_DXGI_BC2_UNORM_SRGB:
    case TRT_DXGI_BC3_TYPELESS: case TRT_DXGI_BC3_UNORM:
    case TRT_DXGI_BC3_UNORM_SRGB:
    case TRT_DXGI_BC5_TYPELESS: case TRT_DXGI_BC5_UNORM:
    case TRT_DXGI_BC5_SNORM:
    case TRT_DXGI_BC6H_TYPELESS: case TRT_DXGI_BC6H_UF16:
    case TRT_DXGI_BC6H_SF16:
    case TRT_DXGI_BC7_TYPELESS: case TRT_DXGI_BC7_UNORM:
    case TRT_DXGI_BC7_UNORM_SRGB:
      return 16u;
    default:
      return 0u;
  }
}

static inline int trt_texfmt_dxgi_is_bc(u32 dxgi) {
  return trt_texfmt_dxgi_block_bytes(dxgi) != 0u;
}

// Canonical sampleable variant: typeless -> UNORM, everything else
// (UNORM/SRGB/SNORM/UF16/SF16) unchanged. 0 when not BC.
static inline u32 trt_texfmt_dxgi_bc_sampleable(u32 dxgi) {
  switch (dxgi) {
    case TRT_DXGI_BC1_TYPELESS: return TRT_DXGI_BC1_UNORM;
    case TRT_DXGI_BC2_TYPELESS: return TRT_DXGI_BC2_UNORM;
    case TRT_DXGI_BC3_TYPELESS: return TRT_DXGI_BC3_UNORM;
    case TRT_DXGI_BC4_TYPELESS: return TRT_DXGI_BC4_UNORM;
    case TRT_DXGI_BC5_TYPELESS: return TRT_DXGI_BC5_UNORM;
    case TRT_DXGI_BC6H_TYPELESS: return TRT_DXGI_BC6H_UF16;
    case TRT_DXGI_BC7_TYPELESS: return TRT_DXGI_BC7_UNORM;
    default:
      return trt_texfmt_dxgi_is_bc(dxgi) ? dxgi : 0u;
  }
}

// D3DFORMAT fourcc -> DXGI format for native host upload; 0 when the
// D3D9 format is not block-compressed.
static inline u32 trt_texfmt_d3d9_to_dxgi(u32 fmt) {
  switch (fmt) {
    case TRT_FOURCC_DXT1: return TRT_DXGI_BC1_UNORM;
    case TRT_FOURCC_DXT2: return TRT_DXGI_BC2_UNORM;  // premultiplied BC2
    case TRT_FOURCC_DXT3: return TRT_DXGI_BC2_UNORM;
    case TRT_FOURCC_DXT4: return TRT_DXGI_BC3_UNORM;  // premultiplied BC3
    case TRT_FOURCC_DXT5: return TRT_DXGI_BC3_UNORM;
    case TRT_FOURCC_ATI1: return TRT_DXGI_BC4_UNORM;
    case TRT_FOURCC_ATI2: return TRT_DXGI_BC5_UNORM;
    default: return 0u;
  }
}

// Bytes per 4x4 block for a D3DFORMAT fourcc; 0 when uncompressed.
static inline u32 trt_texfmt_d3d9_block_bytes(u32 fmt) {
  return trt_texfmt_dxgi_block_bytes(trt_texfmt_d3d9_to_dxgi(fmt));
}

// DXGI BC format -> the D3DFORMAT fourcc that carries the same blocks,
// for the D3D9/D3DX9 lane. SRGB variants collapse to the plain fourcc
// (D3D9 has no sRGB fourcc; sRGB read is a sampler state there).
// SNORM/BC6H/BC7 return 0: no D3D9 equivalent exists.
static inline u32 trt_texfmt_dxgi_to_d3d9(u32 dxgi) {
  switch (dxgi) {
    case TRT_DXGI_BC1_TYPELESS: case TRT_DXGI_BC1_UNORM:
    case TRT_DXGI_BC1_UNORM_SRGB:
      return TRT_FOURCC_DXT1;
    case TRT_DXGI_BC2_TYPELESS: case TRT_DXGI_BC2_UNORM:
    case TRT_DXGI_BC2_UNORM_SRGB:
      return TRT_FOURCC_DXT3;
    case TRT_DXGI_BC3_TYPELESS: case TRT_DXGI_BC3_UNORM:
    case TRT_DXGI_BC3_UNORM_SRGB:
      return TRT_FOURCC_DXT5;
    case TRT_DXGI_BC4_TYPELESS: case TRT_DXGI_BC4_UNORM:
      return TRT_FOURCC_ATI1;
    case TRT_DXGI_BC5_TYPELESS: case TRT_DXGI_BC5_UNORM:
      return TRT_FOURCC_ATI2;
    default:
      return 0u;
  }
}

// OpenGL compressed internal format -> DXGI format; 0 when the GL
// format is not a BC format this layer can upload natively (ASTC,
// ETC/EAC, PVRTC, ATC and plain uncompressed formats all return 0).
static inline u32 trt_texfmt_gl_to_dxgi(u32 gl_internal) {
  switch (gl_internal) {
    case TRT_GL_COMPRESSED_RGB_S3TC_DXT1:
    case TRT_GL_COMPRESSED_RGBA_S3TC_DXT1:
      return TRT_DXGI_BC1_UNORM;
    case TRT_GL_COMPRESSED_RGBA_S3TC_DXT3:
      return TRT_DXGI_BC2_UNORM;
    case TRT_GL_COMPRESSED_RGBA_S3TC_DXT5:
      return TRT_DXGI_BC3_UNORM;
    case TRT_GL_COMPRESSED_SRGB_S3TC_DXT1:
    case TRT_GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1:
      return TRT_DXGI_BC1_UNORM_SRGB;
    case TRT_GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3:
      return TRT_DXGI_BC2_UNORM_SRGB;
    case TRT_GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5:
      return TRT_DXGI_BC3_UNORM_SRGB;
    case TRT_GL_COMPRESSED_RED_RGTC1:
      return TRT_DXGI_BC4_UNORM;
    case TRT_GL_COMPRESSED_SIGNED_RED_RGTC1:
      return TRT_DXGI_BC4_SNORM;
    case TRT_GL_COMPRESSED_RG_RGTC2:
      return TRT_DXGI_BC5_UNORM;
    case TRT_GL_COMPRESSED_SIGNED_RG_RGTC2:
      return TRT_DXGI_BC5_SNORM;
    case TRT_GL_COMPRESSED_RGBA_BPTC_UNORM:
      return TRT_DXGI_BC7_UNORM;
    case TRT_GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM:
      return TRT_DXGI_BC7_UNORM_SRGB;
    case TRT_GL_COMPRESSED_RGB_BPTC_SIGNED_FLOAT:
      return TRT_DXGI_BC6H_SF16;
    case TRT_GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT:
      return TRT_DXGI_BC6H_UF16;
    default:
      return 0u;
  }
}

// True when the GL internal format names a compressed format family
// this layer does NOT upload (ASTC, ETC1/ETC2/EAC, PVRTC, ATC).
// Callers use it to answer GL_INVALID_ENUM honestly instead of
// treating compressed bytes as uncompressed pixels.
static inline int trt_texfmt_gl_is_unsupported_compressed(u32 gl_internal) {
  if (gl_internal >= 0x93B0u && gl_internal <= 0x93BDu) return 1;  // ASTC LDR
  if (gl_internal >= 0x93D0u && gl_internal <= 0x93DDu) return 1;  // ASTC sRGB
  switch (gl_internal) {
    case 0x9270u: case 0x9271u: case 0x9272u: case 0x9273u:  // EAC R11/RG11
    case 0x9274u: case 0x9275u: case 0x9276u: case 0x9277u:  // ETC2 RGB
    case 0x9278u: case 0x9279u:                              // ETC2 RGBA
    case 0x8D64u:                                            // ETC1
    case 0x8C00u: case 0x8C01u: case 0x8C02u: case 0x8C03u:  // PVRTC
    case 0x8C92u: case 0x8C93u: case 0x8C94u:                // ATC
      return 1;
    default:
      return 0;
  }
}

// ---- BC mip geometry (shared by DDS, GL upload and host backends) ----
static inline u32 trt_texfmt_mip_dim(u32 v, u32 level) {
  const u32 r = (level < 32u) ? (v >> level) : 0u;
  return r ? r : 1u;
}

static inline u32 trt_texfmt_bc_row_pitch(u32 block_bytes, u32 w) {
  return ((w + 3u) / 4u) * block_bytes;
}

// Bytes of one BC mip level (one face/slice) at the given level.
static inline u64 trt_texfmt_bc_mip_bytes(u32 block_bytes, u32 w, u32 h,
                                          u32 level) {
  const u32 mw = trt_texfmt_mip_dim(w, level);
  const u32 mh = trt_texfmt_mip_dim(h, level);
  return (u64)trt_texfmt_bc_row_pitch(block_bytes, mw) *
         (u64)((mh + 3u) / 4u);
}

#endif  // TIRAMISU_TEXTURE_FORMATS_H

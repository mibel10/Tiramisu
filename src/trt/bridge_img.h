// tiramisu/src/trt/bridge_img.h
// Image-container parsers for the d3dx9 bridge (M7).
//
// Games store UI/world textures as PNG (UI, fonts), DDS (world
// textures), and TGA/BMP (older engines). This file parses the
// containers into raw RGBA8 rows the texture path can upload:
//   PNG  — zlib stream, inflate via vendored miniz (zlib license);
//          supports 8-bit gray / gray+alpha / RGB / RGBA, no interlace
//   DDS  — uncompressed A8R8G8B8/X8R8G8B8/R5G6B5 and block-compressed
//          BC1-BC5 (DXT1-5, ATI1/ATI2, DX10 BC1-5 UNORM/SRGB) decoded
//          to RGBA8; BC4/BC5 SNORM and BC6H/BC7 fail named here and
//          go through the native pass-through below instead
//   JPG  — baseline JPEG via vendored miniz? miniz has no JPG decoder;
//          fails visibly (rare in games' own textures: engines use PNG/DDS)
//
// Every parser is pure: (data, bytes) -> (w, h, malloc'd RGBA8 buffer)
// or a named failure. No exceptions, no silent paths.
#ifndef TIRAMISU_BRIDGE_IMG_H
#define TIRAMISU_BRIDGE_IMG_H

#include "trt.h"
#include "texture_formats.h"

#ifdef __cplusplus
extern "C" {
#endif

// parsed image: RGBA8, top-down, rows tightly packed (w*4 bytes/row)
typedef struct trt_img {
  u32 w, h;
  u8* rgba;  // malloc'd; caller frees
} trt_img;

// Decode one 16-byte BC3 block into sixteen row-major RGBA8 pixels.
void trt_img_decode_bc3_block(const u8 block[16], u8 rgba[64]);

// parse a PNG or DDS from memory; returns 0 and fills *out on success,
// nonzero (a named HRESULT) on failure. Log line names the failure.
int trt_img_parse(const void* data, u32 bytes, trt_img* out);

// Block-compressed DDS header, for native pass-through: the caller
// creates a host texture in dxgi_format and uploads the file's blocks
// verbatim (all mips/faces), preferred over CPU decode wherever a
// host device exists. Covers legacy DXT1-5/ATI1/ATI2 fourccs and
// DX10 BC1-BC7 (typeless resolved to the UNORM/UF16 sampleable
// variant; SNORM/SRGB/float variants preserved).
typedef struct trt_dds_bc_info {
  u32 w, h;
  u32 depth;       // volume depth, else 1
  u32 mips;        // mip levels in the file (clamped to a full chain)
  u32 array_size;  // total faces/slices (cube = 6 per cube)
  u32 dxgi_format; // TRT_DXGI_BC* sampleable variant
  u32 block_bytes; // 8 or 16
  u32 data_offset; // 128 legacy, 148 DX10
  u32 fourcc;      // legacy fourcc, or TRT_FOURCC_DX10
  u32 cube;        // nonzero: cubemap (array_size is a multiple of 6)
  u32 volume;      // nonzero: volume texture (depth slices per mip)
} trt_dds_bc_info;

// Returns 0 and fills *out for a BC DDS whose mip 0 is fully present,
// E_NOTIMPL (0x80004001) when the file is not a BC DDS at all, and a
// corrupt-data HRESULT when it claims to be one but is malformed or
// truncated. Layout after data_offset: for each face/slice, every
// mip level in order (volume: depth slices inside each mip).
int trt_dds_parse_bc(const void* data, u32 bytes, trt_dds_bc_info* out);

#ifdef __cplusplus
}
#endif

#endif

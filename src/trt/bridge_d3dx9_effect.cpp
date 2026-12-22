// bridge_d3dx9_effect.cpp -- D3DX9 effects, effect compiler/pool, and
// shader constant tables.
//
// Behaviour reference: Wine 12.0-rc1 (commit 42c95e6,
// https://github.com/wine-mirror/wine)
//   dlls/d3dx9_36/effect.c   (effect / pool / compiler object model,
//                             creator argument and error semantics)
//   dlls/d3dx9_36/shader.c   (CTAB constant-table parsing and setters)
//   dlls/d3dx9_36/preshader.c, d3dx9_private.h
//   include/d3dx9effect.h, include/d3dx9shader.h (SDK vtables and descs)
// Effect state and CTAB parsing are independent of shader compilation.
// Shaders require a bound compiler. Pass state can still apply if shader
// compilation fails. CompileEffect returns the preprocessed effect text
// (which our own CreateEffect round-trips), not .fxo bytes; for an effect
// created from binary .fxo it returns the original .fxo bytes.
//
// Binary .fxo (fx_2_0, tag 0xFEFF0901) is parsed into the same FxData the
// text path builds: parameters (with defaults, annotations, sampler state
// blocks), techniques, passes and every pass-state operation in the D3DX
// state table (render/texture-stage/sampler states, transforms, material,
// lights, FVF, shader constants, texture/sampler/shader assignment),
// embedded vertex/pixel shader bytecode fed to the D3D9 device, shader
// constants uploaded from the bytecode CTAB, and preshaders (FXLC/CLIT/
// PRSI, in shader bytecode and as standalone state expressions) evaluated
// on the CPU. Format reference: Wine dlls/d3dx9_36/effect.c +
// preshader.c and third_party/mojoshader/mojoshader_effects.c (the pool
// layout, object/resource tables and preshader encoding). Anything outside
// that -- an unknown state operation, object usage, preshader opcode or
// malformed offset/count -- fails creation with a named error buffer and
// a log line, never a half-parsed effect.
// Wine itself leaves its effect compiler methods, D3DXDisassembleEffect,
// GetFunctionDesc, SetArrayRange and OnResetDevice as stubs; those are
// implemented for real here because the parsed data supports them.
//
// The A (ANSI) forms take char* paths/names; the W forms take u16*.
// HLSL source itself is always ANSI text.
//
// SPDX-License-Identifier: LGPL-2.1-or-later (Wine portions)

#include "trt.h"
#include "bridge_res.h"
#include "bridge_d3d9.h"
#include "thunk.h"  // trt_core_log

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <string>
#include <utility>
#include <vector>

extern "C" {

// ---- functions defined in bridge_d3dx9.cpp / bridge_d3dx9_io.cpp ----
int TRT_GUEST_ABI dx_CompileShader(const char* src, u32 len, const void* defs,
                                   const void* inc, const char* entry,
                                   const char* profile, u32 flags,
                                   void** pp_shader, void** pp_err,
                                   void** pp_ctab);
int TRT_GUEST_ABI dx_FindShaderComment(const u32* byte_code, u32 fourcc,
                                       const void** data, u32* size);
extern const void* g_dxbuf_vtbl[5];

// ---- file reads (bridge_d3dx.cpp) ----
u8* read_guest_file_utf8(const char* path, u32* size);
u8* read_guest_file_utf16(const u16* path, u32* size);

}  // extern "C"

namespace {

using std::string;
using std::vector;

constexpr int E_NOTIMPL_FX = (int)0x80004001u;
constexpr int E_FAIL_FX = (int)0x80004005u;
constexpr int E_NOINTERFACE_FX = (int)0x80004002u;
constexpr int E_OUTOFMEMORY_FX = (int)0x8007000eu;
constexpr int E_INVALIDARG_FX = (int)0x80070057u;
constexpr int D3DERR_INVALIDCALL_FX = (int)0x8876086cu;
constexpr int D3DXERR_INVALIDDATA_FX = (int)0x88760b59u;
constexpr u32 RT_RCDATA_FX = 10;

// D3DXPARAMETER_CLASS
constexpr u32 PC_SCALAR = 0, PC_VECTOR = 1, PC_MATRIX_ROWS = 2,
              PC_MATRIX_COLUMNS = 3, PC_OBJECT = 4, PC_STRUCT = 5;
// D3DXPARAMETER_TYPE
constexpr u32 PT_VOID = 0, PT_BOOL = 1, PT_INT = 2, PT_FLOAT = 3,
              PT_STRING = 4, PT_TEXTURE = 5, PT_TEXTURE1D = 6,
              PT_TEXTURE2D = 7, PT_TEXTURE3D = 8, PT_TEXTURECUBE = 9,
              PT_SAMPLER = 10, PT_SAMPLER1D = 11, PT_SAMPLER2D = 12,
              PT_SAMPLER3D = 13, PT_SAMPLERCUBE = 14, PT_PIXELSHADER = 15,
              PT_VERTEXSHADER = 16;
// D3DXREGISTER_SET
constexpr u32 RS_BOOL = 0, RS_INT4 = 1, RS_FLOAT4 = 2, RS_SAMPLER = 3;

constexpr u32 FX_NOT_CLONEABLE = 1u << 11;

// ID3DXBuffer layout shared with bridge_d3dx9.cpp (data follows the header).
struct FxBuf {
  const void* vtbl;
  u32 ref;
  u32 bytes;
};

void* make_buffer(const void* data, u32 bytes) {
  FxBuf* b = (FxBuf*)malloc(sizeof(FxBuf) + (size_t)bytes + 1);
  if (!b) return nullptr;
  b->vtbl = g_dxbuf_vtbl;
  b->ref = 1;
  b->bytes = bytes;
  if (bytes && data) memcpy(b + 1, data, bytes);
  ((char*)(b + 1))[bytes] = 0;
  return b;
}

void set_error(void** errors, const string& msg) {
  if (errors) *errors = make_buffer(msg.c_str(), (u32)msg.size() + 1);
}

void com_addref(void* obj) {
  // D3DX texture creation hands back bare backend handles, not COM objects.
  if (!obj || (uintptr_t)obj < 65536u) return;
  void** vt = *(void***)obj;
  if (vt && vt[1])
    ((u32(TRT_GUEST_ABI*)(void*))vt[1])(obj);
}
void com_release(void* obj) {
  if (!obj || (uintptr_t)obj < 65536u) return;
  void** vt = *(void***)obj;
  if (vt && vt[2])
    ((u32(TRT_GUEST_ABI*)(void*))vt[2])(obj);
}

bool guid_eq(const void* iid, u32 a, u16 b, u16 c, const u8* d) {
  if (!iid) return false;
  const u8* p = (const u8*)iid;
  u32 ga;
  u16 gb, gc;
  memcpy(&ga, p, 4);
  memcpy(&gb, p + 4, 2);
  memcpy(&gc, p + 6, 2);
  return ga == a && gb == b && gc == c && memcmp(p + 8, d, 8) == 0;
}
bool iid_unknown(const void* iid) {
  static const u8 d[8] = {0xc0, 0, 0, 0, 0, 0, 0, 0x46};
  return guid_eq(iid, 0, 0, 0, d);
}

// ---- small text helpers ---------------------------------------------------
bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'; }
bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_ident(char c) { return is_alpha(c) || is_digit(c); }

string lowered(const string& s) {
  string r = s;
  for (size_t i = 0; i < r.size(); ++i)
    if (r[i] >= 'A' && r[i] <= 'Z') r[i] = (char)(r[i] - 'A' + 'a');
  return r;
}
bool ieq(const string& a, const char* b) { return lowered(a) == lowered(string(b)); }

string trimmed(const string& s) {
  size_t a = 0, b = s.size();
  while (a < b && is_ws(s[a])) ++a;
  while (b > a && is_ws(s[b - 1])) --b;
  return s.substr(a, b - a);
}

// First quoted string in the text (with the usual backslash escapes), or "".
bool first_quoted(const string& s, string* out) {
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '"') continue;
    string r;
    for (size_t j = i + 1; j < s.size() && s[j] != '"'; ++j) {
      if (s[j] == '\\' && j + 1 < s.size()) {
        ++j;
        if (s[j] == 'n') r += '\n';
        else if (s[j] == 't') r += '\t';
        else r += s[j];
      } else {
        r += s[j];
      }
    }
    *out = r;
    return true;
  }
  return false;
}

// Numeric literals in an initializer, in order. Identifiers are skipped
// whole (so float4(1,2,3,4) yields 1,2,3,4, not 4,1,2,3,4); true/false
// count as 1/0.
vector<double> numbers_in(const string& s) {
  vector<double> out;
  size_t i = 0;
  while (i < s.size()) {
    const char c = s[i];
    if (c == '"') {
      ++i;
      while (i < s.size() && s[i] != '"') { if (s[i] == '\\') ++i; ++i; }
      ++i;
      continue;
    }
    if (is_alpha(c)) {
      size_t j = i;
      while (j < s.size() && is_ident(s[j])) ++j;
      const string w = lowered(s.substr(i, j - i));
      if (w == "true") out.push_back(1.0);
      else if (w == "false") out.push_back(0.0);
      i = j;
      continue;
    }
    const bool num = is_digit(c) ||
                     (c == '.' && i + 1 < s.size() && is_digit(s[i + 1])) ||
                     ((c == '-' || c == '+') && i + 1 < s.size() &&
                      (is_digit(s[i + 1]) || s[i + 1] == '.'));
    if (num) {
      char* end = nullptr;
      const double v = strtod(s.c_str() + i, &end);
      if (end && end != s.c_str() + i) {
        out.push_back(v);
        i = (size_t)(end - s.c_str());
        continue;
      }
    }
    ++i;
  }
  return out;
}

bool contains_word(const string& s, const string& word) {
  if (word.empty()) return false;
  size_t i = 0;
  while ((i = s.find(word, i)) != string::npos) {
    const bool left = i == 0 || !is_ident(s[i - 1]);
    const size_t e = i + word.size();
    const bool right = e >= s.size() || !is_ident(s[e]);
    if (left && right) return true;
    ++i;
  }
  return false;
}

// ---- parsed effect data ---------------------------------------------------
struct FxShared {
  string name;
  vector<u8> data;
  string str;
  void* texture = nullptr;
};

struct FxValue {
  string name, semantic, type_name, str, texture_ref;
  string shader_profile, shader_entry;
  u32 cls = PC_SCALAR, type = PT_FLOAT, rows = 1, cols = 1, elements = 0;
  u32 flags = 0, struct_members = 0, bytes = 4;
  vector<u8> data;
  void* texture = nullptr;
  bool literal = false;
  int parent = -1;          // parameter index, for members and elements
  u32 offset = 0;           // byte offset into the parent's storage
  int element_index = -1;
  int owner_kind = -1;      // annotations: 0 param 1 technique 2 pass 3 function
  int owner_idx = -1;
  u32 array_start = 0, array_end = 0;
  vector<std::pair<u32, u32> > sampler_states;
  // Binary .fxo only: embedded shader bytecode (shader parameters), the
  // default texture file name (texture parameters / sampler Texture state
  // naming a file rather than a parameter), and per-element sampler state
  // blocks for sampler arrays (element 0 also mirrored in sampler_states).
  vector<u32> shader_code;
  string texture_name;
  vector<vector<std::pair<u32, u32> > > sampler_states_elem;
  vector<string> texture_refs_elem;
  vector<FxValue> pending_annotations;
  FxShared* shared = nullptr;
};

struct FxState {
  // 0 render state, 1 sampler state, 2 texture, 3 sampler assignment,
  // 4 texture stage state, 5 transform, 6 material, 7 light,
  // 8 light enable, 9 FVF, 10 NPatch mode, 11 shader constant.
  int kind = 0;
  u32 a = 0;  // state id (0, 9), stage (1..4), transform id (5),
              // material field (6), light index (7, 8), constant kind (11)
  u32 b = 0;  // sampler/TSS state id (1, 4), light field (7),
              // constant register (11)
  u32 value = 0;  // scalar value; register count for kind 11
  string param;   // value comes from this parameter when non-empty
  string text;    // texture file name (kind 2/3) when not a parameter
  vector<float> vec;  // literal vector/matrix/constant registers
  int preshader = -1;  // FxData::preshaders index computing the value
  vector<std::pair<u32, u32> > samp_states;  // inline sampler_state (3)
};

struct FxPass {
  string name;
  int technique = -1;
  string vs_profile, vs_entry, ps_profile, ps_entry;
  bool vs_null = false, ps_null = false;
  // Binary .fxo: embedded shader bytecode, or the shader parameter the
  // pass assigns (its bytecode lives on the parameter).
  vector<u32> vs_code, ps_code;
  string vs_param, ps_param;
  vector<FxState> states;
  vector<string> raw;
};

// A preshader: the CPU program the HLSL compiler hoists out of a shader
// (or a pass-state expression). Inputs are named by its CTAB symbols and
// filled from effect parameters; outputs are a float register file.
struct FxPreshader {
  struct Operand {
    int type = 0;  // 0 input, 1 output, 2 literal, 3 temp
    u32 index = 0;  // scalar index into the file named by type
    vector<u32> array_regs;  // relative-addressing chain (inputs)
  };
  struct Inst {
    int opcode = 0;
    u32 elems = 0;
    vector<Operand> ops;  // sources first, destination last
  };
  struct Symbol {
    string name;
    u32 reg_index = 0, reg_count = 0;
    u32 cls = 0, type = 3, rows = 1, cols = 1, elements = 1;
  };
  vector<double> literals;
  vector<Inst> insts;
  vector<Symbol> symbols;
  u32 temp_count = 0;
  u32 register_count = 0;
  vector<std::pair<u32, u32> > output_map;  // (first register, count)
};

struct FxTechnique {
  string name;
  vector<int> passes;
};

struct FxFunction {
  string name, return_type, body;
};

struct FxStruct {
  string name;
  vector<FxValue> members;
};

struct FxData {
  string source;
  vector<u8> binary;  // original .fxo bytes, when created from binary
  vector<FxPreshader> preshaders;
  vector<FxValue> params, members, elements, annotations;
  vector<FxTechnique> techniques;
  vector<FxPass> passes;
  vector<FxFunction> functions;
  vector<FxStruct> structs;
  vector<string> skip_constants;
};

struct FxPool {
  const void* vtbl;
  u32 ref;
  vector<FxShared*> shared;
};

struct FxBlock {
  string id;
  bool deleted = false;
  vector<int> params;
  vector<vector<u8> > values;
  vector<string> strings;
  vector<void*> textures;
};

struct FxObject {
  const void* vtbl;
  u32 ref;
  bool compiler = false;
  FxData data;
  void* device = nullptr;
  FxPool* pool = nullptr;
  u32 flags = 0;
  int current_technique = -1;
  bool in_begin = false, in_pass = false;
  void* state_manager = nullptr;
  void* vs_obj = nullptr;
  void* ps_obj = nullptr;
  string vs_key, ps_key;
  vector<u32> vs_bound_code, ps_bound_code;  // bytecode of the bound shaders
  int current_pass = -1;
  float material[17] = {};  // D3DMATERIAL9 being assembled by pass states
  vector<vector<float> > lights;  // D3DLIGHT9 (27 floats) per light index
  bool capturing = false;
  vector<vector<u8> > capture_values;
  vector<string> capture_strings;
  vector<void*> capture_textures;
  vector<FxBlock> blocks;
};

const void* const* effect_vtbl();
const void* const* compiler_vtbl();
const void* const* pool_vtbl();
const void* const* ctab_vtbl();

// ---- HLSL type names ------------------------------------------------------
bool type_info(const string& raw, u32* cls, u32* type, u32* rows, u32* cols) {
  const string t = lowered(raw);
  *rows = 1;
  *cols = 1;
  struct Obj { const char* name; u32 type; };
  static const Obj objects[] = {
      {"string", PT_STRING},       {"texture", PT_TEXTURE},
      {"texture1d", PT_TEXTURE1D}, {"texture2d", PT_TEXTURE2D},
      {"texture3d", PT_TEXTURE3D}, {"texturecube", PT_TEXTURECUBE},
      {"sampler", PT_SAMPLER},
      {"sampler1d", PT_SAMPLER1D}, {"sampler2d", PT_SAMPLER2D},
      {"sampler3d", PT_SAMPLER3D}, {"samplercube", PT_SAMPLERCUBE},
      {"pixelshader", PT_PIXELSHADER}, {"vertexshader", PT_VERTEXSHADER},
  };
  for (size_t i = 0; i < sizeof(objects) / sizeof(objects[0]); ++i) {
    if (t == objects[i].name) {
      *cls = PC_OBJECT;
      *type = objects[i].type;
      return true;
    }
  }
  if (t == "void") { *cls = PC_SCALAR; *type = PT_VOID; return true; }
  if (t == "matrix") { *cls = PC_MATRIX_ROWS; *type = PT_FLOAT; *rows = 4; *cols = 4; return true; }
  if (t == "vector") { *cls = PC_VECTOR; *type = PT_FLOAT; *cols = 4; return true; }
  struct Base { const char* name; u32 type; };
  static const Base bases[] = {
      {"bool", PT_BOOL}, {"int", PT_INT},   {"uint", PT_INT},
      {"dword", PT_INT}, {"float", PT_FLOAT}, {"half", PT_FLOAT},
      {"double", PT_FLOAT},
  };
  for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); ++i) {
    const string b = bases[i].name;
    if (t.compare(0, b.size(), b) != 0) continue;
    const string rest = t.substr(b.size());
    *type = bases[i].type;
    if (rest.empty()) { *cls = PC_SCALAR; return true; }
    if (rest.size() == 1 && rest[0] >= '1' && rest[0] <= '4') {
      *cls = PC_VECTOR;
      *cols = (u32)(rest[0] - '0');
      return true;
    }
    if (rest.size() == 3 && rest[1] == 'x' && rest[0] >= '1' && rest[0] <= '4' &&
        rest[2] >= '1' && rest[2] <= '4') {
      *cls = PC_MATRIX_ROWS;
      *rows = (u32)(rest[0] - '0');
      *cols = (u32)(rest[2] - '0');
      return true;
    }
    return false;
  }
  return false;
}

u32 value_bytes(const FxValue& v) {
  if (v.cls == PC_OBJECT) return 4;
  if (v.cls == PC_STRUCT) return v.bytes;
  return 4u * v.rows * v.cols * (v.elements ? v.elements : 1u);
}

// ---- pass state names (d3d9types.h D3DRENDERSTATETYPE / D3DSAMPLERSTATETYPE)
struct NameId { const char* name; u32 id; };

int lookup_id(const NameId* table, size_t count, const string& name) {
  for (size_t i = 0; i < count; ++i)
    if (ieq(name, table[i].name)) return (int)table[i].id;
  return -1;
}

int render_state_id(const string& name) {
  static const NameId table[] = {
      {"ZEnable", 7}, {"FillMode", 8}, {"ShadeMode", 9}, {"ZWriteEnable", 14},
      {"AlphaTestEnable", 15}, {"LastPixel", 16}, {"SrcBlend", 19},
      {"DestBlend", 20}, {"CullMode", 22}, {"ZFunc", 23}, {"AlphaRef", 24},
      {"AlphaFunc", 25}, {"DitherEnable", 26}, {"AlphaBlendEnable", 27},
      {"FogEnable", 28}, {"SpecularEnable", 29}, {"FogColor", 34},
      {"FogTableMode", 35}, {"FogStart", 36}, {"FogEnd", 37},
      {"FogDensity", 38}, {"RangeFogEnable", 48}, {"StencilEnable", 52},
      {"StencilFail", 53}, {"StencilZFail", 54}, {"StencilPass", 55},
      {"StencilFunc", 56}, {"StencilRef", 57}, {"StencilMask", 58},
      {"StencilWriteMask", 59}, {"TextureFactor", 60}, {"Clipping", 136},
      {"Lighting", 137}, {"Ambient", 139}, {"FogVertexMode", 140},
      {"ColorVertex", 141}, {"LocalViewer", 142}, {"NormalizeNormals", 143},
      {"DiffuseMaterialSource", 145}, {"SpecularMaterialSource", 146},
      {"AmbientMaterialSource", 147}, {"EmissiveMaterialSource", 148},
      {"VertexBlend", 151}, {"ClipPlaneEnable", 152}, {"PointSize", 154},
      {"PointSize_Min", 155}, {"PointSpriteEnable", 156},
      {"PointScaleEnable", 157}, {"PointScale_A", 158}, {"PointScale_B", 159},
      {"PointScale_C", 160}, {"MultiSampleAntiAlias", 161},
      {"MultiSampleMask", 162}, {"PatchEdgeStyle", 163},
      {"PointSize_Max", 166}, {"IndexedVertexBlendEnable", 167},
      {"ColorWriteEnable", 168}, {"TweenFactor", 170}, {"BlendOp", 171},
      {"PositionDegree", 172}, {"NormalDegree", 173},
      {"ScissorTestEnable", 174}, {"SlopeScaleDepthBias", 175},
      {"AntiAliasedLineEnable", 176}, {"MinTessellationLevel", 178},
      {"MaxTessellationLevel", 179}, {"AdaptiveTess_X", 180},
      {"AdaptiveTess_Y", 181}, {"AdaptiveTess_Z", 182},
      {"AdaptiveTess_W", 183}, {"EnableAdaptiveTessellation", 184},
      {"TwoSidedStencilMode", 185}, {"CCW_StencilFail", 186},
      {"CCW_StencilZFail", 187}, {"CCW_StencilPass", 188},
      {"CCW_StencilFunc", 189}, {"ColorWriteEnable1", 190},
      {"ColorWriteEnable2", 191}, {"ColorWriteEnable3", 192},
      {"BlendFactor", 193}, {"SRGBWriteEnable", 194}, {"DepthBias", 195},
      {"SeparateAlphaBlendEnable", 206}, {"SrcBlendAlpha", 207},
      {"DestBlendAlpha", 208}, {"BlendOpAlpha", 209},
  };
  const int id = lookup_id(table, sizeof(table) / sizeof(table[0]), name);
  if (id >= 0) return id;
  // Wrap0..Wrap15 are D3DRS_WRAP0 (128) upwards, with 8..15 at 198.
  const string n = lowered(name);
  if (n.compare(0, 4, "wrap") == 0 && n.size() > 4) {
    const int k = atoi(n.c_str() + 4);
    if (k >= 0 && k < 8) return 128 + k;
    if (k >= 8 && k < 16) return 198 + (k - 8);
  }
  return -1;
}

int sampler_state_id(const string& name) {
  static const NameId table[] = {
      {"AddressU", 1}, {"AddressV", 2}, {"AddressW", 3}, {"BorderColor", 4},
      {"MagFilter", 5}, {"MinFilter", 6}, {"MipFilter", 7},
      {"MipMapLodBias", 8}, {"MaxMipLevel", 9}, {"MaxAnisotropy", 10},
      {"SRGBTexture", 11}, {"ElementIndex", 12}, {"DMapOffset", 13},
  };
  return lookup_id(table, sizeof(table) / sizeof(table[0]), name);
}

// State value words. The same word means different numbers in different
// D3D9 enums, so the caller says which enum it is resolving for.
bool enum_value(const string& word, int family, u32* out) {
  // family: 0 generic/render, 1 blend, 2 compare, 3 stencil op, 4 cull,
  //         5 fill/shade, 6 sampler filter, 7 texture address, 8 blend op
  static const NameId generic[] = {
      {"false", 0}, {"true", 1}, {"none", 0}, {"usew", 2},
      {"material", 0}, {"color1", 1}, {"color2", 2},
      {"disable", 0}, {"1weights", 1}, {"2weights", 2}, {"3weights", 3},
      {"tweening", 255}, {"0weights", 256}, {"linear", 1}, {"exp", 2},
      {"exp2", 3}, {"discrete", 0}, {"continuous", 1}, {"cubic", 2},
      {"quintic", 3}, {"red", 1}, {"green", 2}, {"blue", 4}, {"alpha", 8},
      {"all", 15},
  };
  static const NameId blend[] = {
      {"zero", 1}, {"one", 2}, {"srccolor", 3}, {"invsrccolor", 4},
      {"srcalpha", 5}, {"invsrcalpha", 6}, {"destalpha", 7},
      {"invdestalpha", 8}, {"destcolor", 9}, {"invdestcolor", 10},
      {"srcalphasat", 11}, {"bothsrcalpha", 12}, {"bothinvsrcalpha", 13},
      {"blendfactor", 14}, {"invblendfactor", 15},
  };
  static const NameId compare[] = {
      {"never", 1}, {"less", 2}, {"equal", 3}, {"lessequal", 4},
      {"greater", 5}, {"notequal", 6}, {"greaterequal", 7}, {"always", 8},
  };
  static const NameId stencil[] = {
      {"keep", 1}, {"zero", 2}, {"replace", 3}, {"incrsat", 4},
      {"decrsat", 5}, {"invert", 6}, {"incr", 7}, {"decr", 8},
  };
  static const NameId cull[] = {{"none", 1}, {"cw", 2}, {"ccw", 3}};
  static const NameId fill[] = {
      {"point", 1}, {"wireframe", 2}, {"solid", 3}, {"flat", 1},
      {"gouraud", 2}, {"phong", 3},
  };
  static const NameId filter[] = {
      {"none", 0}, {"point", 1}, {"linear", 2}, {"anisotropic", 3},
      {"pyramidalquad", 6}, {"gaussianquad", 7},
  };
  static const NameId address[] = {
      {"wrap", 1}, {"mirror", 2}, {"clamp", 3}, {"border", 4},
      {"mirroronce", 5},
  };
  static const NameId blendop[] = {
      {"add", 1}, {"subtract", 2}, {"revsubtract", 3}, {"min", 4}, {"max", 5},
  };
  const NameId* tables[] = {generic, blend, compare, stencil, cull,
                            fill,    filter, address, blendop};
  const size_t counts[] = {
      sizeof(generic) / sizeof(NameId), sizeof(blend) / sizeof(NameId),
      sizeof(compare) / sizeof(NameId), sizeof(stencil) / sizeof(NameId),
      sizeof(cull) / sizeof(NameId),    sizeof(fill) / sizeof(NameId),
      sizeof(filter) / sizeof(NameId),  sizeof(address) / sizeof(NameId),
      sizeof(blendop) / sizeof(NameId)};
  if (family < 0 || family > 8) family = 0;
  int id = lookup_id(tables[family], counts[family], word);
  if (id < 0 && family != 0) id = lookup_id(generic, counts[0], word);
  if (id < 0) return false;
  *out = (u32)id;
  return true;
}

int render_state_family(u32 id) {
  if (id == 19 || id == 20 || id == 207 || id == 208) return 1;
  if (id == 23 || id == 25 || id == 56 || id == 189) return 2;
  if ((id >= 53 && id <= 55) || (id >= 186 && id <= 188)) return 3;
  if (id == 22) return 4;
  if (id == 8 || id == 9) return 5;
  if (id == 171 || id == 209) return 8;
  return 0;
}

// Render states whose DWORD is a float bit pattern.
bool render_state_is_float(u32 id) {
  return id == 36 || id == 37 || id == 38 || id == 154 || id == 155 ||
         id == 158 || id == 159 || id == 160 || id == 166 || id == 170 ||
         id == 175 || (id >= 178 && id <= 183) || id == 195;
}

// ---- .fx preprocessor -----------------------------------------------------
// Comments, #include (through the game's ID3DXInclude when it gave one,
// otherwise the bridge VFS), object-like #define, and #if/#ifdef chains.
// Function-like macros are recorded as defined but not expanded; that is
// the one preprocessor feature left out.
struct FxMacro {
  string name, value;
  bool function = false;
};

int macro_index(const vector<FxMacro>& macros, const string& name) {
  for (size_t i = 0; i < macros.size(); ++i)
    if (macros[i].name == name) return (int)i;
  return -1;
}

string strip_comments(const string& s) {
  string out;
  size_t i = 0;
  while (i < s.size()) {
    if (s[i] == '"') {
      size_t j = i + 1;
      while (j < s.size() && s[j] != '"') { if (s[j] == '\\') ++j; ++j; }
      if (j < s.size()) ++j;
      out += s.substr(i, j - i);
      i = j;
    } else if (s.compare(i, 2, "//") == 0) {
      while (i < s.size() && s[i] != '\n') ++i;
    } else if (s.compare(i, 2, "/*") == 0) {
      i += 2;
      while (i < s.size() && s.compare(i, 2, "*/") != 0) {
        if (s[i] == '\n') out += '\n';
        ++i;
      }
      i = i + 2 <= s.size() ? i + 2 : s.size();
      out += ' ';
    } else {
      out += s[i++];
    }
  }
  return out;
}

struct FxExpr {
  string s;
  size_t p = 0;
  void ws() { while (p < s.size() && is_ws(s[p])) ++p; }
  bool eat(const char* op) {
    ws();
    const size_t n = strlen(op);
    if (s.compare(p, n, op) == 0) { p += n; return true; }
    return false;
  }
  long primary() {
    ws();
    if (eat("(")) { const long v = parse_or(); eat(")"); return v; }
    if (eat("!")) return primary() ? 0 : 1;
    if (eat("~")) return ~primary();
    if (eat("-")) return -primary();
    if (eat("+")) return primary();
    if (p < s.size() && is_digit(s[p])) {
      char* end = nullptr;
      const long v = strtol(s.c_str() + p, &end, 0);
      p = (size_t)(end - s.c_str());
      while (p < s.size() && (s[p] == 'u' || s[p] == 'U' || s[p] == 'l' || s[p] == 'L')) ++p;
      return v;
    }
    while (p < s.size() && is_ident(s[p])) ++p;  // unknown identifier == 0
    return 0;
  }
  long mul() {
    long v = primary();
    for (;;) {
      if (eat("*")) v *= primary();
      else if (eat("/")) { const long r = primary(); v = r ? v / r : 0; }
      else if (eat("%")) { const long r = primary(); v = r ? v % r : 0; }
      else return v;
    }
  }
  long add() {
    long v = mul();
    for (;;) {
      if (eat("+")) v += mul();
      else if (eat("-")) v -= mul();
      else return v;
    }
  }
  long rel() {
    long v = add();
    for (;;) {
      if (eat("<=")) v = v <= add();
      else if (eat(">=")) v = v >= add();
      else if (eat("<")) v = v < add();
      else if (eat(">")) v = v > add();
      else if (eat("==")) v = v == add();
      else if (eat("!=")) v = v != add();
      else return v;
    }
  }
  long parse_and() {
    long v = rel();
    while (eat("&&")) { const long r = rel(); v = (v && r) ? 1 : 0; }
    return v;
  }
  long parse_or() {
    long v = parse_and();
    while (eat("||")) { const long r = parse_and(); v = (v || r) ? 1 : 0; }
    return v;
  }
};

bool eval_condition(const string& text, const vector<FxMacro>& macros) {
  string s;
  size_t i = 0;
  while (i < text.size()) {
    if (is_alpha(text[i])) {
      size_t j = i;
      while (j < text.size() && is_ident(text[j])) ++j;
      const string w = text.substr(i, j - i);
      if (w == "defined") {
        size_t k = j;
        while (k < text.size() && (is_ws(text[k]) || text[k] == '(')) ++k;
        size_t e = k;
        while (e < text.size() && is_ident(text[e])) ++e;
        s += macro_index(macros, text.substr(k, e - k)) >= 0 ? "1" : "0";
        while (e < text.size() && (is_ws(text[e]) || text[e] == ')')) ++e;
        i = e;
        continue;
      }
      const int m = macro_index(macros, w);
      s += (m >= 0 && !macros[m].value.empty()) ? macros[m].value : string("0");
      s += ' ';
      i = j;
    } else {
      s += text[i++];
    }
  }
  FxExpr e;
  e.s = s;
  return e.parse_or() != 0;
}

string read_include(const string& name, void* handler) {
  if (handler) {
    void** vt = *(void***)handler;
    if (vt && vt[0]) {
      const void* data = nullptr;
      u32 bytes = 0;
      using open_fn = int (TRT_GUEST_ABI*)(void*, u32, const char*,
                                            const void*, const void**, u32*);
      if (((open_fn)vt[0])(handler, 0, name.c_str(), nullptr, &data, &bytes) == 0 &&
          data && bytes) {
        string text((const char*)data, bytes);
        if (vt[1]) ((int(TRT_GUEST_ABI*)(void*, const void*))vt[1])(handler, data);
        return text;
      }
    }
  }
  u32 size = 0;
  u8* data = read_guest_file_utf8(name.c_str(), &size);
  if (!data) return string();
  string text((const char*)data, size);
  free(data);
  return text;
}

string expand_macros(const string& s, const vector<FxMacro>& macros) {
  string cur = s;
  for (int pass = 0; pass < 4; ++pass) {
    string out;
    bool changed = false;
    size_t i = 0;
    while (i < cur.size()) {
      if (cur[i] == '"') {
        size_t j = i + 1;
        while (j < cur.size() && cur[j] != '"') { if (cur[j] == '\\') ++j; ++j; }
        if (j < cur.size()) ++j;
        out += cur.substr(i, j - i);
        i = j;
      } else if (is_alpha(cur[i])) {
        size_t j = i;
        while (j < cur.size() && is_ident(cur[j])) ++j;
        const string w = cur.substr(i, j - i);
        const int m = macro_index(macros, w);
        if (m >= 0 && !macros[m].function && macros[m].value != w) {
          out += macros[m].value;
          changed = true;
        } else {
          out += w;
        }
        i = j;
      } else {
        out += cur[i++];
      }
    }
    cur = out;
    if (!changed) break;
  }
  return cur;
}

string preprocess_fx(const string& raw, vector<FxMacro>* macros, void* handler,
                     int depth) {
  const string s = strip_comments(raw);
  string out;
  struct Frame { bool parent, active, taken; };
  vector<Frame> stack;
  size_t pos = 0;
  while (pos <= s.size()) {
    size_t eol = s.find('\n', pos);
    if (eol == string::npos) eol = s.size();
    string line = s.substr(pos, eol - pos);
    pos = eol + 1;
    const bool active = stack.empty() || stack.back().active;
    const string t = trimmed(line);
    if (t.empty() || t[0] != '#') {
      if (active) { out += line; out += '\n'; }
      if (eol == s.size()) break;
      continue;
    }
    size_t i = 1;
    while (i < t.size() && is_ws(t[i])) ++i;
    size_t j = i;
    while (j < t.size() && is_alpha(t[j])) ++j;
    const string directive = lowered(t.substr(i, j - i));
    const string rest = trimmed(t.substr(j));
    if (directive == "ifdef" || directive == "ifndef" || directive == "if") {
      bool cond;
      if (directive == "if") {
        cond = eval_condition(rest, *macros);
      } else {
        size_t k = 0;
        while (k < rest.size() && is_ident(rest[k])) ++k;
        cond = macro_index(*macros, rest.substr(0, k)) >= 0;
        if (directive == "ifndef") cond = !cond;
      }
      Frame f;
      f.parent = active;
      f.active = active && cond;
      f.taken = cond;
      stack.push_back(f);
    } else if (directive == "elif" && !stack.empty()) {
      Frame& f = stack.back();
      const bool cond = !f.taken && eval_condition(rest, *macros);
      f.active = f.parent && cond;
      f.taken = f.taken || cond;
    } else if (directive == "else" && !stack.empty()) {
      Frame& f = stack.back();
      f.active = f.parent && !f.taken;
      f.taken = true;
    } else if (directive == "endif" && !stack.empty()) {
      stack.pop_back();
    } else if (active && directive == "define") {
      size_t k = 0;
      while (k < rest.size() && is_ident(rest[k])) ++k;
      if (k) {
        FxMacro m;
        m.name = rest.substr(0, k);
        m.function = k < rest.size() && rest[k] == '(';
        if (!m.function) m.value = trimmed(rest.substr(k));
        const int old = macro_index(*macros, m.name);
        if (old >= 0) (*macros)[old] = m;
        else macros->push_back(m);
      }
    } else if (active && directive == "undef") {
      size_t k = 0;
      while (k < rest.size() && is_ident(rest[k])) ++k;
      const int old = macro_index(*macros, rest.substr(0, k));
      if (old >= 0) macros->erase(macros->begin() + old);
    } else if (active && directive == "include" && depth < 16) {
      string name;
      if (!first_quoted(rest, &name)) {
        const size_t a = rest.find('<'), b = rest.find('>');
        if (a != string::npos && b != string::npos && b > a)
          name = rest.substr(a + 1, b - a - 1);
      }
      if (!name.empty()) {
        const string inc = read_include(name, handler);
        if (!inc.empty()) out += preprocess_fx(inc, macros, handler, depth + 1);
      }
    }
    // #pragma, #line, #error and friends carry nothing we can act on.
    if (eol == s.size()) break;
  }
  return depth == 0 ? expand_macros(out, *macros) : out;
}

// ---- .fx parser -----------------------------------------------------------
struct FxParser {
  string s;
  size_t p = 0;
  FxData* d = nullptr;

  void ws() { while (p < s.size() && is_ws(s[p])) ++p; }
  bool eof() { ws(); return p >= s.size(); }
  char peek() { ws(); return p < s.size() ? s[p] : 0; }
  bool eat(char c) {
    ws();
    if (p < s.size() && s[p] == c) { ++p; return true; }
    return false;
  }
  string ident() {
    ws();
    if (p >= s.size() || !is_alpha(s[p])) return string();
    size_t j = p;
    while (j < s.size() && is_ident(s[j])) ++j;
    const string w = s.substr(p, j - p);
    p = j;
    return w;
  }
  string peek_ident() {
    const size_t save = p;
    const string w = ident();
    p = save;
    return w;
  }
  bool eat_word(const char* w) {
    if (!ieq(peek_ident(), w)) return false;
    ident();
    return true;
  }
  // Current character is `open`; return the inside and step past `close`.
  string balanced(char open, char close) {
    ws();
    if (p >= s.size() || s[p] != open) return string();
    ++p;
    const size_t start = p;
    int depth = 1;
    while (p < s.size()) {
      const char c = s[p];
      if (c == '"') {
        ++p;
        while (p < s.size() && s[p] != '"') { if (s[p] == '\\') ++p; ++p; }
        if (p < s.size()) ++p;
        continue;
      }
      if (c == open) ++depth;
      else if (c == close && --depth == 0) {
        const string inside = s.substr(start, p - start);
        ++p;
        return inside;
      }
      ++p;
    }
    return s.substr(start);
  }
  // Text up to one of `stops` at nesting depth zero; the stop stays unread.
  string until_top(const char* stops) {
    ws();
    const size_t start = p;
    int depth = 0;
    while (p < s.size()) {
      const char c = s[p];
      if (c == '"') {
        ++p;
        while (p < s.size() && s[p] != '"') { if (s[p] == '\\') ++p; ++p; }
        if (p < s.size()) ++p;
        continue;
      }
      if (depth == 0 && strchr(stops, c)) break;
      if (c == '(' || c == '[' || c == '{') ++depth;
      else if (c == ')' || c == ']' || c == '}') { if (depth) --depth; }
      ++p;
    }
    return s.substr(start, p - start);
  }
};

bool parse_declaration(FxParser& ps, vector<FxValue>* out, bool allow_function);

// A state right-hand side: enum word, number, <parameter> or a bare
// parameter name. Returns false when it is none of those.
bool state_value(const string& raw, int family, bool is_float, u32* value,
                 string* param) {
  string t = trimmed(raw);
  *value = 0;
  param->clear();
  if (t.empty()) return false;
  if (t[0] == '<') {
    const size_t e = t.find('>');
    *param = trimmed(t.substr(1, e == string::npos ? t.size() - 1 : e - 1));
    return !param->empty();
  }
  if (t[0] == '(' && t[t.size() - 1] == ')') t = trimmed(t.substr(1, t.size() - 2));
  if (t.empty()) return false;
  if (is_alpha(t[0])) {
    size_t j = 0;
    while (j < t.size() && is_ident(t[j])) ++j;
    const string w = t.substr(0, j);
    if (enum_value(lowered(w), family, value)) return true;
    *param = w;
    return true;
  }
  if (t.compare(0, 2, "0x") == 0 || t.compare(0, 2, "0X") == 0) {
    *value = (u32)strtoul(t.c_str(), nullptr, 0);
    return true;
  }
  const vector<double> n = numbers_in(t);
  if (n.empty()) return false;
  if (is_float) {
    const float f = (float)n[0];
    memcpy(value, &f, 4);
  } else {
    *value = (u32)(i32)n[0];
  }
  return true;
}

void apply_initializer(FxValue* v, const string& raw) {
  const string init = trimmed(raw);
  if (init.empty()) return;
  // compile vs_2_0 Entry(...)  (shader parameters)
  {
    FxParser ps;
    ps.s = init;
    if (ps.eat_word("compile")) {
      v->shader_profile = ps.ident();
      v->shader_entry = ps.ident();
      return;
    }
  }
  if (v->type == PT_STRING) {
    string q;
    if (first_quoted(init, &q)) v->str = q;
    return;
  }
  if (v->cls == PC_OBJECT) {
    // sampler_state { Texture = <g_tex>; MinFilter = Linear; ... }
    const size_t a = init.find('{'), b = init.rfind('}');
    if (a != string::npos && b != string::npos && b > a) {
      const string body = init.substr(a + 1, b - a - 1);
      size_t pos = 0;
      while (pos < body.size()) {
        size_t e = body.find(';', pos);
        if (e == string::npos) e = body.size();
        const string stmt = body.substr(pos, e - pos);
        pos = e + 1;
        const size_t eq = stmt.find('=');
        if (eq == string::npos) continue;
        const string lhs = trimmed(stmt.substr(0, eq));
        const string rhs = trimmed(stmt.substr(eq + 1));
        if (ieq(lhs, "Texture")) {
          u32 dummy = 0;
          state_value(rhs, 0, false, &dummy, &v->texture_ref);
          continue;
        }
        const int id = sampler_state_id(lhs);
        if (id < 0) continue;
        u32 value = 0;
        string param;
        const int family = (id >= 1 && id <= 3) ? 7 : (id >= 5 && id <= 7) ? 6 : 0;
        if (state_value(rhs, family, id == 8, &value, &param) && param.empty())
          v->sampler_states.push_back(std::make_pair((u32)id, value));
      }
    } else if (init[0] == '<') {
      u32 dummy = 0;
      state_value(init, 0, false, &dummy, &v->texture_ref);
    }
    return;
  }
  const vector<double> n = numbers_in(init);
  if (n.empty()) return;
  const u32 words = (u32)(v->data.size() / 4);
  for (u32 i = 0; i < words; ++i) {
    if (i >= n.size() && n.size() != 1) break;
    const double x = n[n.size() == 1 ? 0 : i];
    if (v->type == PT_FLOAT) {
      const float f = (float)x;
      memcpy(v->data.data() + i * 4, &f, 4);
    } else if (v->type == PT_BOOL) {
      const i32 k = x != 0.0 ? 1 : 0;
      memcpy(v->data.data() + i * 4, &k, 4);
    } else {
      const i32 k = (i32)x;
      memcpy(v->data.data() + i * 4, &k, 4);
    }
  }
}

bool fill_type(FxData* d, const string& type_name, FxValue* v) {
  v->type_name = type_name;
  if (type_info(type_name, &v->cls, &v->type, &v->rows, &v->cols)) return true;
  for (size_t i = 0; i < d->structs.size(); ++i) {
    if (d->structs[i].name != type_name) continue;
    v->cls = PC_STRUCT;
    v->type = PT_VOID;
    v->rows = 1;
    v->cols = 1;
    v->struct_members = (u32)d->structs[i].members.size();
    u32 bytes = 0;
    for (size_t m = 0; m < d->structs[i].members.size(); ++m)
      bytes += d->structs[i].members[m].bytes;
    v->bytes = bytes ? bytes : 4;
    return true;
  }
  return false;
}

vector<FxValue> parse_annotations(FxParser& ps) {
  vector<FxValue> out;
  if (ps.peek() != '<') return out;
  FxParser inner;
  inner.s = ps.balanced('<', '>');
  inner.d = ps.d;
  while (!inner.eof()) {
    if (inner.eat(';')) continue;
    vector<FxValue> values;
    if (!parse_declaration(inner, &values, false)) break;
    for (size_t i = 0; i < values.size(); ++i) {
      values[i].flags |= 4;  // D3DX_PARAMETER_ANNOTATION
      out.push_back(values[i]);
    }
  }
  return out;
}

// One declaration: a function (recorded in the effect, no values returned)
// or one or more variables of one type.
bool parse_declaration(FxParser& ps, vector<FxValue>* out, bool allow_function) {
  bool shared = false, is_static = false, is_const = false, column_major = false;
  for (;;) {
    const string w = lowered(ps.peek_ident());
    if (w == "shared") shared = true;
    else if (w == "static") is_static = true;
    else if (w == "const") is_const = true;
    else if (w == "column_major") column_major = true;
    else if (w != "uniform" && w != "extern" && w != "volatile" &&
             w != "row_major" && w != "precise" && w != "nointerpolation" &&
             w != "in" && w != "out" && w != "inout" && w != "globallycoherent")
      break;
    ps.ident();
  }
  const string type_name = ps.ident();
  if (type_name.empty()) {
    if (ps.p < ps.s.size()) ++ps.p;
    return false;
  }
  string name = ps.ident();
  if (name.empty()) {  // e.g. a stray "sampler_state;" or a cast
    ps.until_top(";");
    ps.eat(';');
    return true;
  }
  if (ps.peek() == '(') {
    ps.balanced('(', ')');  // arguments
    while (ps.eat(':')) {   // return semantic
      ps.ident();
      if (ps.peek() == '(') ps.balanced('(', ')');
    }
    vector<FxValue> ann = parse_annotations(ps);
    string body;
    if (ps.peek() == '{') body = ps.balanced('{', '}');
    else ps.eat(';');
    if (!allow_function) return true;
    for (size_t i = 0; i < ps.d->functions.size(); ++i) {
      if (ps.d->functions[i].name == name) {
        if (!body.empty()) ps.d->functions[i].body = body;
        return true;
      }
    }
    FxFunction fn;
    fn.name = name;
    fn.return_type = type_name;
    fn.body = body;
    const int idx = (int)ps.d->functions.size();
    ps.d->functions.push_back(fn);
    for (size_t i = 0; i < ann.size(); ++i) {
      ann[i].owner_kind = 3;
      ann[i].owner_idx = idx;
      ps.d->annotations.push_back(ann[i]);
    }
    return true;
  }
  for (;;) {
    FxValue v;
    v.name = name;
    const bool known = fill_type(ps.d, type_name, &v);
    if (column_major && v.cls == PC_MATRIX_ROWS) v.cls = PC_MATRIX_COLUMNS;
    if (shared) v.flags |= 1;  // D3DX_PARAMETER_SHARED
    if (ps.peek() == '[') {
      const string size = ps.balanced('[', ']');
      const vector<double> n = numbers_in(size);
      v.elements = n.empty() ? 1u : (u32)n[0];
      if (!v.elements) v.elements = 1;
    }
    while (ps.eat(':')) {
      const string w = ps.ident();
      if (ps.peek() == '(') ps.balanced('(', ')');  // register(c0) and friends
      else if (!w.empty()) v.semantic = w;
    }
    v.pending_annotations = parse_annotations(ps);
    v.bytes = v.cls == PC_STRUCT
                  ? v.bytes * (v.elements ? v.elements : 1u)
                  : value_bytes(v);
    v.data.assign(v.bytes < 4 ? 4 : v.bytes, 0);
    if (ps.eat('=')) apply_initializer(&v, ps.until_top(",;"));
    // static / const globals are shader-internal, not effect parameters.
    if (known && !is_static && !is_const) out->push_back(v);
    if (ps.eat(',')) {
      name = ps.ident();
      if (name.empty()) break;
      continue;
    }
    break;
  }
  ps.eat(';');
  return true;
}

void parse_pass_statement(FxPass* pass, const string& stmt) {
  const size_t eq = stmt.find('=');
  if (eq == string::npos) return;
  string lhs = trimmed(stmt.substr(0, eq));
  const string rhs = trimmed(stmt.substr(eq + 1));
  u32 stage = 0;
  bool has_stage = false;
  const size_t br = lhs.find('[');
  if (br != string::npos) {
    const vector<double> n = numbers_in(lhs.substr(br));
    stage = n.empty() ? 0 : (u32)n[0];
    has_stage = true;
    lhs = trimmed(lhs.substr(0, br));
  }
  if (ieq(lhs, "VertexShader") || ieq(lhs, "PixelShader")) {
    const bool vertex = ieq(lhs, "VertexShader");
    FxParser ps;
    ps.s = rhs;
    if (ps.eat_word("compile")) {
      const string profile = ps.ident();
      const string entry = ps.ident();
      if (vertex) { pass->vs_profile = profile; pass->vs_entry = entry; }
      else { pass->ps_profile = profile; pass->ps_entry = entry; }
    } else if (ieq(rhs, "NULL") || rhs == "0") {
      if (vertex) pass->vs_null = true;
      else pass->ps_null = true;
    } else {
      // A shader parameter name (or inline asm, which we cannot assemble).
      FxParser q;
      q.s = rhs;
      const string w = q.ident();
      if (!ieq(w, "asm") && !w.empty()) {
        if (vertex) pass->vs_entry = w;
        else pass->ps_entry = w;
      }
    }
    return;
  }
  FxState st;
  if (ieq(lhs, "Texture")) {
    st.kind = 2;
    st.a = stage;
    u32 dummy = 0;
    state_value(rhs, 0, false, &dummy, &st.param);
    if (!st.param.empty()) pass->states.push_back(st);
    return;
  }
  if (ieq(lhs, "Sampler")) {
    st.kind = 3;
    st.a = stage;
    u32 dummy = 0;
    state_value(rhs, 0, false, &dummy, &st.param);
    if (!st.param.empty()) pass->states.push_back(st);
    return;
  }
  const int sampler = sampler_state_id(lhs);
  if (sampler >= 0 && has_stage) {
    st.kind = 1;
    st.a = stage;
    st.b = (u32)sampler;
    const int family = (sampler >= 1 && sampler <= 3) ? 7
                       : (sampler >= 5 && sampler <= 7) ? 6 : 0;
    if (state_value(rhs, family, sampler == 8, &st.value, &st.param))
      pass->states.push_back(st);
    return;
  }
  const int rs = render_state_id(lhs);
  if (rs >= 0) {
    st.kind = 0;
    st.a = (u32)rs;
    if (state_value(rhs, render_state_family((u32)rs),
                    render_state_is_float((u32)rs), &st.value, &st.param))
      pass->states.push_back(st);
  }
  // FVF, transforms, material and light assignments stay in pass->raw for
  // the disassembly; the D3D9 bridge has no fixed-function state to put
  // most of them in, so they are not applied.
}

void add_annotations(FxData* d, vector<FxValue>* ann, int kind, int idx) {
  for (size_t i = 0; i < ann->size(); ++i) {
    (*ann)[i].owner_kind = kind;
    (*ann)[i].owner_idx = idx;
    d->annotations.push_back((*ann)[i]);
  }
}

void parse_technique(FxParser& ps) {
  FxTechnique tech;
  tech.name = ps.ident();
  vector<FxValue> ann = parse_annotations(ps);
  const int tech_idx = (int)ps.d->techniques.size();
  ps.d->techniques.push_back(tech);
  add_annotations(ps.d, &ann, 1, tech_idx);
  if (ps.peek() != '{') { ps.eat(';'); return; }
  FxParser body;
  body.s = ps.balanced('{', '}');
  body.d = ps.d;
  while (!body.eof()) {
    if (body.eat(';')) continue;
    if (!body.eat_word("pass")) {
      // Anything else in a technique body: skip one statement or block.
      if (body.peek() == '{') body.balanced('{', '}');
      else { body.until_top(";{"); body.eat(';'); }
      continue;
    }
    FxPass pass;
    pass.name = body.ident();
    pass.technique = tech_idx;
    vector<FxValue> pass_ann = parse_annotations(body);
    if (body.peek() == '{') {
      FxParser inner;
      inner.s = body.balanced('{', '}');
      inner.d = ps.d;
      while (!inner.eof()) {
        if (inner.eat(';')) continue;
        const string stmt = trimmed(inner.until_top(";"));
        inner.eat(';');
        if (stmt.empty()) continue;
        pass.raw.push_back(stmt);
        parse_pass_statement(&pass, stmt);
      }
    }
    const int pass_idx = (int)ps.d->passes.size();
    ps.d->passes.push_back(pass);
    ps.d->techniques[tech_idx].passes.push_back(pass_idx);
    add_annotations(ps.d, &pass_ann, 2, pass_idx);
  }
}

void add_parameter(FxData* d, FxValue v) {
  for (size_t i = 0; i < d->params.size(); ++i)
    if (d->params[i].name == v.name) return;  // redeclaration
  const int idx = (int)d->params.size();
  vector<FxValue> ann = v.pending_annotations;
  v.pending_annotations.clear();
  d->params.push_back(v);
  add_annotations(d, &ann, 0, idx);
}

// Struct members and array elements as their own addressable values, aliased
// into the parent parameter's storage.
void build_children(FxData* d) {
  for (size_t i = 0; i < d->params.size(); ++i) {
    const FxValue v = d->params[i];
    if (v.cls == PC_STRUCT) {
      for (size_t s = 0; s < d->structs.size(); ++s) {
        if (d->structs[s].name != v.type_name) continue;
        u32 offset = 0;
        for (size_t m = 0; m < d->structs[s].members.size(); ++m) {
          FxValue member = d->structs[s].members[m];
          member.parent = (int)i;
          member.offset = offset;
          member.data.clear();
          offset += member.bytes;
          d->members.push_back(member);
        }
      }
    }
    if (v.elements > 1) {
      const u32 each = v.bytes / v.elements;
      for (u32 e = 0; e < v.elements; ++e) {
        FxValue el = v;
        el.elements = 0;
        el.bytes = each;
        el.parent = (int)i;
        el.offset = each * e;
        el.element_index = (int)e;
        el.data.clear();
        el.shared = nullptr;
        d->elements.push_back(el);
      }
    }
  }
}

bool parse_effect_text(const string& text, FxData* d, string* error) {
  d->source = text;
  FxParser ps;
  ps.s = text;
  ps.d = d;
  int guard = 0;
  while (!ps.eof() && ++guard < 200000) {
    if (ps.eat(';')) continue;
    const string word = lowered(ps.peek_ident());
    if (word == "technique" || word == "technique10") {
      ps.ident();
      parse_technique(ps);
      continue;
    }
    if (word == "struct") {
      ps.ident();
      const string name = ps.ident();
      if (ps.peek() == '{') {
        FxStruct st;
        st.name = name;
        FxParser inner;
        inner.s = ps.balanced('{', '}');
        inner.d = d;
        while (!inner.eof()) {
          if (inner.eat(';')) continue;
          vector<FxValue> values;
          if (!parse_declaration(inner, &values, false)) break;
          for (size_t i = 0; i < values.size(); ++i) st.members.push_back(values[i]);
        }
        if (!name.empty()) d->structs.push_back(st);
        // "struct S { ... } g_s;" declares a parameter too.
        if (!ps.peek_ident().empty()) {
          FxValue v;
          v.name = ps.ident();
          fill_type(d, name, &v);
          v.data.assign(v.bytes < 4 ? 4 : v.bytes, 0);
          add_parameter(d, v);
        }
        ps.eat(';');
        continue;
      }
      ps.until_top(";");
      ps.eat(';');
      continue;
    }
    if (word == "typedef" || word == "namespace") {
      ps.ident();
      if (ps.peek() == '{') ps.balanced('{', '}');
      else { ps.until_top(";"); ps.eat(';'); }
      continue;
    }
    if (word == "cbuffer" || word == "tbuffer") {
      ps.ident();
      ps.ident();
      while (ps.eat(':')) {
        ps.ident();
        if (ps.peek() == '(') ps.balanced('(', ')');
      }
      if (ps.peek() == '{') {
        FxParser inner;
        inner.s = ps.balanced('{', '}');
        inner.d = d;
        while (!inner.eof()) {
          if (inner.eat(';')) continue;
          vector<FxValue> values;
          if (!parse_declaration(inner, &values, false)) break;
          for (size_t i = 0; i < values.size(); ++i) add_parameter(d, values[i]);
        }
      }
      ps.eat(';');
      continue;
    }
    vector<FxValue> values;
    const size_t before = ps.p;
    if (!parse_declaration(ps, &values, true) && ps.p == before) ++ps.p;
    for (size_t i = 0; i < values.size(); ++i) add_parameter(d, values[i]);
  }
  build_children(d);
  if (d->techniques.empty() && d->params.empty() && d->functions.empty()) {
    *error = "d3dx9: no techniques, parameters or functions in effect source\n";
    return false;
  }
  return true;
}

// ---- handles and storage --------------------------------------------------
// D3DXHANDLE is a const char*, and games pass plain name strings as often as
// handles they were given, so a handle here is the object's own name pointer:
// identity first (which tells duplicate names apart), then a name match.
FxValue* find_value(FxData* d, const char* handle) {
  if (!handle) return nullptr;
  vector<FxValue>* sets[] = {&d->params, &d->members, &d->elements,
                             &d->annotations};
  for (int s = 0; s < 4; ++s)
    for (size_t i = 0; i < sets[s]->size(); ++i)
      if ((*sets[s])[i].name.c_str() == handle) return &(*sets[s])[i];
  const string name = handle;
  const size_t dot = name.find('.');
  if (dot != string::npos) {
    for (size_t i = 0; i < d->params.size(); ++i) {
      if (d->params[i].name != name.substr(0, dot)) continue;
      for (size_t m = 0; m < d->members.size(); ++m)
        if (d->members[m].parent == (int)i &&
            d->members[m].name == name.substr(dot + 1))
          return &d->members[m];
    }
  }
  const size_t br = name.find('[');
  if (br != string::npos) {
    const vector<double> n = numbers_in(name.substr(br));
    const int want = n.empty() ? 0 : (int)n[0];
    for (size_t i = 0; i < d->elements.size(); ++i)
      if (d->elements[i].name == name.substr(0, br) &&
          d->elements[i].element_index == want)
        return &d->elements[i];
  }
  for (size_t i = 0; i < d->params.size(); ++i)
    if (d->params[i].name == name) return &d->params[i];
  return nullptr;
}

int find_technique(FxData* d, const char* handle) {
  if (!handle) return -1;
  for (size_t i = 0; i < d->techniques.size(); ++i)
    if (d->techniques[i].name.c_str() == handle) return (int)i;
  for (size_t i = 0; i < d->techniques.size(); ++i)
    if (d->techniques[i].name == handle) return (int)i;
  return -1;
}

int find_pass(FxData* d, const char* handle) {
  if (!handle) return -1;
  for (size_t i = 0; i < d->passes.size(); ++i)
    if (d->passes[i].name.c_str() == handle) return (int)i;
  for (size_t i = 0; i < d->passes.size(); ++i)
    if (d->passes[i].name == handle) return (int)i;
  return -1;
}

int find_function(FxData* d, const char* handle) {
  if (!handle) return -1;
  for (size_t i = 0; i < d->functions.size(); ++i)
    if (d->functions[i].name.c_str() == handle) return (int)i;
  for (size_t i = 0; i < d->functions.size(); ++i)
    if (d->functions[i].name == handle) return (int)i;
  return -1;
}

u8* value_data(FxData* d, FxValue* v) {
  if (v->parent >= 0 && v->parent < (int)d->params.size()) {
    FxValue* p = &d->params[v->parent];
    u8* base = p->shared ? p->shared->data.data() : p->data.data();
    return base ? base + v->offset : nullptr;
  }
  return v->shared ? v->shared->data.data() : v->data.data();
}

string* value_string(FxValue* v) { return v->shared ? &v->shared->str : &v->str; }
void** value_texture(FxValue* v) {
  return v->shared ? &v->shared->texture : &v->texture;
}

u32 annotation_count(FxData* d, int kind, int idx) {
  u32 n = 0;
  for (size_t i = 0; i < d->annotations.size(); ++i)
    if (d->annotations[i].owner_kind == kind && d->annotations[i].owner_idx == idx)
      ++n;
  return n;
}

// Typed scalar access with the conversion D3DX does between bool/int/float.
double read_word(FxValue* v, const u8* p, u32 i) {
  if (v->type == PT_FLOAT) {
    float f = 0;
    memcpy(&f, p + i * 4, 4);
    return f;
  }
  i32 k = 0;
  memcpy(&k, p + i * 4, 4);
  return k;
}
void write_word(FxValue* v, u8* p, u32 i, double x) {
  if (v->type == PT_FLOAT) {
    const float f = (float)x;
    memcpy(p + i * 4, &f, 4);
  } else if (v->type == PT_BOOL) {
    const i32 k = x != 0.0 ? 1 : 0;
    memcpy(p + i * 4, &k, 4);
  } else {
    const i32 k = (i32)x;
    memcpy(p + i * 4, &k, 4);
  }
}

// SDK description structures (d3dx9effect.h / d3dx9shader.h).
struct FxEffectDesc { const char* creator; u32 parameters, techniques, functions; };
struct FxParamDesc {
  const char* name;
  const char* semantic;
  u32 cls, type, rows, columns, elements, annotations, struct_members, flags, bytes;
};
struct FxTechniqueDesc { const char* name; u32 passes, annotations; };
struct FxPassDesc {
  const char* name;
  u32 annotations;
  const u32* vertex_shader;
  const u32* pixel_shader;
};
struct FxFunctionDesc { const char* name; u32 annotations; };

// ---- ID3DXBaseEffect (shared by the effect and the effect compiler) ------
int param_index(FxData* d, FxValue* v) {
  for (size_t i = 0; i < d->params.size(); ++i)
    if (&d->params[i] == v) return (int)i;
  return -1;
}

u32 TRT_GUEST_ABI fx_AddRef(void* self) { return ++((FxObject*)self)->ref; }

u32 TRT_GUEST_ABI fx_Release(void* self) {
  FxObject* o = (FxObject*)self;
  if (o->ref) --o->ref;
  if (o->ref) return o->ref;
  com_release(o->vs_obj);
  com_release(o->ps_obj);
  com_release(o->state_manager);
  if (o->pool) com_release(o->pool);
  com_release(o->device);
  delete o;
  return 0;
}

int fx_query(void* self, const void* iid, void** out, bool compiler) {
  if (!out) return E_INVALIDARG_FX;
  *out = nullptr;
  static const u8 base_d[8] = {0x8c, 0x51, 0x6b, 0xf6, 0xef, 0x1e, 0x56, 0xbe};
  static const u8 effect_d[8] = {0xb8, 0x83, 0x8d, 0x8d, 0xe5, 0xea, 0x0c, 0xd5};
  static const u8 compiler_d[8] = {0xbe, 0xa0, 0x4b, 0x30, 0xdb, 0x53, 0xf1, 0xe0};
  const bool ok =
      iid_unknown(iid) ||
      guid_eq(iid, 0x017c18acu, 0x103f, 0x4417, base_d) ||
      (compiler ? guid_eq(iid, 0x51b8a949u, 0x1a31, 0x47e6, compiler_d)
                : guid_eq(iid, 0xf6ceb4b3u, 0x4e4c, 0x40dd, effect_d));
  if (!ok) return E_NOINTERFACE_FX;
  fx_AddRef(self);
  *out = self;
  return 0;
}
int TRT_GUEST_ABI fx_effect_QI(void* self, const void* iid, void** out) {
  return fx_query(self, iid, out, false);
}
int TRT_GUEST_ABI fx_compiler_QI(void* self, const void* iid, void** out) {
  return fx_query(self, iid, out, true);
}

int TRT_GUEST_ABI be_GetDesc(void* self, FxEffectDesc* desc) {
  if (!desc) return D3DERR_INVALIDCALL_FX;
  FxData* d = &((FxObject*)self)->data;
  desc->creator = "Tiramisu D3DX9";
  desc->parameters = (u32)d->params.size();
  desc->techniques = (u32)d->techniques.size();
  desc->functions = (u32)d->functions.size();
  return 0;
}

int TRT_GUEST_ABI be_GetParameterDesc(void* self, const char* handle,
                                      FxParamDesc* desc) {
  FxData* d = &((FxObject*)self)->data;
  FxValue* v = find_value(d, handle);
  if (!v || !desc) return D3DERR_INVALIDCALL_FX;
  const int idx = param_index(d, v);
  desc->name = v->name.c_str();
  desc->semantic = v->semantic.empty() ? nullptr : v->semantic.c_str();
  desc->cls = v->cls;
  desc->type = v->type;
  desc->rows = v->rows;
  desc->columns = v->cols;
  desc->elements = v->elements;
  desc->annotations = idx >= 0 ? annotation_count(d, 0, idx) : 0;
  desc->struct_members = v->struct_members;
  desc->flags = v->flags | (v->literal ? 2u : 0u);
  desc->bytes = v->bytes;
  return 0;
}

int TRT_GUEST_ABI be_GetTechniqueDesc(void* self, const char* handle,
                                      FxTechniqueDesc* desc) {
  FxData* d = &((FxObject*)self)->data;
  const int i = find_technique(d, handle);
  if (i < 0 || !desc) return D3DERR_INVALIDCALL_FX;
  desc->name = d->techniques[i].name.c_str();
  desc->passes = (u32)d->techniques[i].passes.size();
  desc->annotations = annotation_count(d, 1, i);
  return 0;
}

int TRT_GUEST_ABI be_GetPassDesc(void* self, const char* handle,
                                 FxPassDesc* desc) {
  FxData* d = &((FxObject*)self)->data;
  const int i = find_pass(d, handle);
  if (i < 0 || !desc) return D3DERR_INVALIDCALL_FX;
  desc->name = d->passes[i].name.c_str();
  desc->annotations = annotation_count(d, 2, i);
  // Embedded .fxo bytecode (or the assigned shader parameter's) is real
  // bytecode; a text pass has none until a compiler runs, and null is the
  // honest answer there, not a pointer to source text.
  const FxPass& p = d->passes[i];
  const vector<u32>* vs = &p.vs_code;
  const vector<u32>* ps = &p.ps_code;
  if (vs->empty() && !p.vs_param.empty()) {
    FxValue* v = find_value(d, p.vs_param.c_str());
    if (v) vs = &v->shader_code;
  }
  if (ps->empty() && !p.ps_param.empty()) {
    FxValue* v = find_value(d, p.ps_param.c_str());
    if (v) ps = &v->shader_code;
  }
  desc->vertex_shader = vs->empty() ? nullptr : vs->data();
  desc->pixel_shader = ps->empty() ? nullptr : ps->data();
  return 0;
}

int TRT_GUEST_ABI be_GetFunctionDesc(void* self, const char* handle,
                                     FxFunctionDesc* desc) {
  FxData* d = &((FxObject*)self)->data;
  const int i = find_function(d, handle);
  if (i < 0 || !desc) return D3DERR_INVALIDCALL_FX;
  desc->name = d->functions[i].name.c_str();
  desc->annotations = annotation_count(d, 3, i);
  return 0;
}

const char* TRT_GUEST_ABI be_GetParameter(void* self, const char* handle,
                                          u32 index) {
  FxData* d = &((FxObject*)self)->data;
  if (!handle)
    return index < d->params.size() ? d->params[index].name.c_str() : nullptr;
  FxValue* v = find_value(d, handle);
  const int idx = v ? param_index(d, v) : -1;
  if (idx < 0) return nullptr;
  u32 n = 0;
  for (size_t i = 0; i < d->members.size(); ++i)
    if (d->members[i].parent == idx && n++ == index)
      return d->members[i].name.c_str();
  return nullptr;
}

const char* TRT_GUEST_ABI be_GetParameterByName(void* self, const char* handle,
                                                const char* name) {
  FxData* d = &((FxObject*)self)->data;
  if (!name) return nullptr;
  if (handle) {
    FxValue* v = find_value(d, handle);
    const int idx = v ? param_index(d, v) : -1;
    if (idx < 0) return nullptr;
    for (size_t i = 0; i < d->members.size(); ++i)
      if (d->members[i].parent == idx && d->members[i].name == name)
        return d->members[i].name.c_str();
    return nullptr;
  }
  FxValue* v = find_value(d, name);
  return v ? v->name.c_str() : nullptr;
}

const char* TRT_GUEST_ABI be_GetParameterBySemantic(void* self,
                                                    const char* handle,
                                                    const char* semantic) {
  FxData* d = &((FxObject*)self)->data;
  if (!semantic) return nullptr;
  if (handle) {
    FxValue* v = find_value(d, handle);
    const int idx = v ? param_index(d, v) : -1;
    if (idx < 0) return nullptr;
    for (size_t i = 0; i < d->members.size(); ++i)
      if (d->members[i].parent == idx && ieq(d->members[i].semantic, semantic))
        return d->members[i].name.c_str();
    return nullptr;
  }
  for (size_t i = 0; i < d->params.size(); ++i)
    if (!d->params[i].semantic.empty() && ieq(d->params[i].semantic, semantic))
      return d->params[i].name.c_str();
  return nullptr;
}

const char* TRT_GUEST_ABI be_GetParameterElement(void* self, const char* handle,
                                                 u32 index) {
  FxData* d = &((FxObject*)self)->data;
  FxValue* v = find_value(d, handle);
  const int idx = v ? param_index(d, v) : -1;
  if (idx < 0) return nullptr;
  if (d->params[idx].elements <= 1)
    return index == 0 ? d->params[idx].name.c_str() : nullptr;
  for (size_t i = 0; i < d->elements.size(); ++i)
    if (d->elements[i].parent == idx && d->elements[i].element_index == (int)index)
      return d->elements[i].name.c_str();
  return nullptr;
}

const char* TRT_GUEST_ABI be_GetTechnique(void* self, u32 index) {
  FxData* d = &((FxObject*)self)->data;
  return index < d->techniques.size() ? d->techniques[index].name.c_str() : nullptr;
}
const char* TRT_GUEST_ABI be_GetTechniqueByName(void* self, const char* name) {
  FxData* d = &((FxObject*)self)->data;
  const int i = find_technique(d, name);
  return i >= 0 ? d->techniques[i].name.c_str() : nullptr;
}
const char* TRT_GUEST_ABI be_GetPass(void* self, const char* technique,
                                     u32 index) {
  FxData* d = &((FxObject*)self)->data;
  const int t = find_technique(d, technique);
  if (t < 0 || index >= d->techniques[t].passes.size()) return nullptr;
  return d->passes[d->techniques[t].passes[index]].name.c_str();
}
const char* TRT_GUEST_ABI be_GetPassByName(void* self, const char* technique,
                                           const char* name) {
  FxData* d = &((FxObject*)self)->data;
  const int t = find_technique(d, technique);
  if (t < 0 || !name) return nullptr;
  for (size_t i = 0; i < d->techniques[t].passes.size(); ++i) {
    FxPass& p = d->passes[d->techniques[t].passes[i]];
    if (p.name == name) return p.name.c_str();
  }
  return nullptr;
}
const char* TRT_GUEST_ABI be_GetFunction(void* self, u32 index) {
  FxData* d = &((FxObject*)self)->data;
  return index < d->functions.size() ? d->functions[index].name.c_str() : nullptr;
}
const char* TRT_GUEST_ABI be_GetFunctionByName(void* self, const char* name) {
  FxData* d = &((FxObject*)self)->data;
  const int i = find_function(d, name);
  return i >= 0 ? d->functions[i].name.c_str() : nullptr;
}

// Which annotated object a handle names, by identity before name.
bool annotation_owner(FxData* d, const char* handle, int* kind, int* idx) {
  if (!handle) return false;
  for (size_t i = 0; i < d->params.size(); ++i)
    if (d->params[i].name.c_str() == handle) { *kind = 0; *idx = (int)i; return true; }
  for (size_t i = 0; i < d->techniques.size(); ++i)
    if (d->techniques[i].name.c_str() == handle) { *kind = 1; *idx = (int)i; return true; }
  for (size_t i = 0; i < d->passes.size(); ++i)
    if (d->passes[i].name.c_str() == handle) { *kind = 2; *idx = (int)i; return true; }
  for (size_t i = 0; i < d->functions.size(); ++i)
    if (d->functions[i].name.c_str() == handle) { *kind = 3; *idx = (int)i; return true; }
  const int p = param_index(d, find_value(d, handle));
  if (p >= 0) { *kind = 0; *idx = p; return true; }
  const int t = find_technique(d, handle);
  if (t >= 0) { *kind = 1; *idx = t; return true; }
  const int q = find_pass(d, handle);
  if (q >= 0) { *kind = 2; *idx = q; return true; }
  const int f = find_function(d, handle);
  if (f >= 0) { *kind = 3; *idx = f; return true; }
  return false;
}

const char* TRT_GUEST_ABI be_GetAnnotation(void* self, const char* handle,
                                           u32 index) {
  FxData* d = &((FxObject*)self)->data;
  int kind = -1, idx = -1;
  if (!annotation_owner(d, handle, &kind, &idx)) return nullptr;
  u32 n = 0;
  for (size_t i = 0; i < d->annotations.size(); ++i)
    if (d->annotations[i].owner_kind == kind &&
        d->annotations[i].owner_idx == idx && n++ == index)
      return d->annotations[i].name.c_str();
  return nullptr;
}
const char* TRT_GUEST_ABI be_GetAnnotationByName(void* self, const char* handle,
                                                 const char* name) {
  FxData* d = &((FxObject*)self)->data;
  int kind = -1, idx = -1;
  if (!name || !annotation_owner(d, handle, &kind, &idx)) return nullptr;
  for (size_t i = 0; i < d->annotations.size(); ++i)
    if (d->annotations[i].owner_kind == kind &&
        d->annotations[i].owner_idx == idx && d->annotations[i].name == name)
      return d->annotations[i].name.c_str();
  return nullptr;
}

int TRT_GUEST_ABI be_SetValue(void* self, const char* handle, const void* data,
                              u32 bytes) {
  FxData* d = &((FxObject*)self)->data;
  FxValue* v = find_value(d, handle);
  if (!v || !data || !bytes) return D3DERR_INVALIDCALL_FX;
  u8* p = value_data(d, v);
  if (!p) return D3DERR_INVALIDCALL_FX;
  memcpy(p, data, bytes < v->bytes ? bytes : v->bytes);
  return 0;
}
int TRT_GUEST_ABI be_GetValue(void* self, const char* handle, void* data,
                              u32 bytes) {
  FxData* d = &((FxObject*)self)->data;
  FxValue* v = find_value(d, handle);
  if (!v || !data || !bytes) return D3DERR_INVALIDCALL_FX;
  const u8* p = value_data(d, v);
  if (!p) return D3DERR_INVALIDCALL_FX;
  memset(data, 0, bytes);
  memcpy(data, p, bytes < v->bytes ? bytes : v->bytes);
  return 0;
}

int set_scalars(FxData* d, const char* handle, const vector<double>& values) {
  FxValue* v = find_value(d, handle);
  if (!v || v->cls == PC_OBJECT) return D3DERR_INVALIDCALL_FX;
  u8* p = value_data(d, v);
  if (!p) return D3DERR_INVALIDCALL_FX;
  const u32 words = v->bytes / 4;
  for (u32 i = 0; i < words && i < values.size(); ++i)
    write_word(v, p, i, values[i]);
  return 0;
}
int get_scalars(FxData* d, const char* handle, u32 count, vector<double>* out) {
  FxValue* v = find_value(d, handle);
  if (!v || v->cls == PC_OBJECT) return D3DERR_INVALIDCALL_FX;
  const u8* p = value_data(d, v);
  if (!p) return D3DERR_INVALIDCALL_FX;
  const u32 words = v->bytes / 4;
  out->assign(count, 0.0);
  for (u32 i = 0; i < count && i < words; ++i) (*out)[i] = read_word(v, p, i);
  return 0;
}

int TRT_GUEST_ABI be_SetBool(void* self, const char* h, int b) {
  return set_scalars(&((FxObject*)self)->data, h, vector<double>(1, b ? 1.0 : 0.0));
}
int TRT_GUEST_ABI be_GetBool(void* self, const char* h, int* b) {
  if (!b) return D3DERR_INVALIDCALL_FX;
  vector<double> v;
  const int hr = get_scalars(&((FxObject*)self)->data, h, 1, &v);
  if (hr == 0) *b = v[0] != 0.0 ? 1 : 0;
  return hr;
}
int TRT_GUEST_ABI be_SetBoolArray(void* self, const char* h, const int* b, u32 n) {
  if (!b) return D3DERR_INVALIDCALL_FX;
  vector<double> v(n);
  for (u32 i = 0; i < n; ++i) v[i] = b[i] ? 1.0 : 0.0;
  return set_scalars(&((FxObject*)self)->data, h, v);
}
int TRT_GUEST_ABI be_GetBoolArray(void* self, const char* h, int* b, u32 n) {
  if (!b) return D3DERR_INVALIDCALL_FX;
  vector<double> v;
  const int hr = get_scalars(&((FxObject*)self)->data, h, n, &v);
  if (hr == 0) for (u32 i = 0; i < n; ++i) b[i] = v[i] != 0.0 ? 1 : 0;
  return hr;
}
int TRT_GUEST_ABI be_SetInt(void* self, const char* h, int n) {
  return set_scalars(&((FxObject*)self)->data, h, vector<double>(1, (double)n));
}
int TRT_GUEST_ABI be_GetInt(void* self, const char* h, int* n) {
  if (!n) return D3DERR_INVALIDCALL_FX;
  vector<double> v;
  const int hr = get_scalars(&((FxObject*)self)->data, h, 1, &v);
  if (hr == 0) *n = (int)v[0];
  return hr;
}
int TRT_GUEST_ABI be_SetIntArray(void* self, const char* h, const int* n, u32 count) {
  if (!n) return D3DERR_INVALIDCALL_FX;
  vector<double> v(count);
  for (u32 i = 0; i < count; ++i) v[i] = (double)n[i];
  return set_scalars(&((FxObject*)self)->data, h, v);
}
int TRT_GUEST_ABI be_GetIntArray(void* self, const char* h, int* n, u32 count) {
  if (!n) return D3DERR_INVALIDCALL_FX;
  vector<double> v;
  const int hr = get_scalars(&((FxObject*)self)->data, h, count, &v);
  if (hr == 0) for (u32 i = 0; i < count; ++i) n[i] = (int)v[i];
  return hr;
}
int TRT_GUEST_ABI be_SetFloat(void* self, const char* h, float f) {
  return set_scalars(&((FxObject*)self)->data, h, vector<double>(1, (double)f));
}
int TRT_GUEST_ABI be_GetFloat(void* self, const char* h, float* f) {
  if (!f) return D3DERR_INVALIDCALL_FX;
  vector<double> v;
  const int hr = get_scalars(&((FxObject*)self)->data, h, 1, &v);
  if (hr == 0) *f = (float)v[0];
  return hr;
}
int TRT_GUEST_ABI be_SetFloatArray(void* self, const char* h, const float* f, u32 n) {
  if (!f) return D3DERR_INVALIDCALL_FX;
  vector<double> v(n);
  for (u32 i = 0; i < n; ++i) v[i] = (double)f[i];
  return set_scalars(&((FxObject*)self)->data, h, v);
}
int TRT_GUEST_ABI be_GetFloatArray(void* self, const char* h, float* f, u32 n) {
  if (!f) return D3DERR_INVALIDCALL_FX;
  vector<double> v;
  const int hr = get_scalars(&((FxObject*)self)->data, h, n, &v);
  if (hr == 0) for (u32 i = 0; i < n; ++i) f[i] = (float)v[i];
  return hr;
}

// D3DXVECTOR4 in and out, however wide the parameter really is.
int set_vectors(FxData* d, const char* h, const float* in, u32 count) {
  FxValue* v = find_value(d, h);
  if (!v || !in || v->cls == PC_OBJECT) return D3DERR_INVALIDCALL_FX;
  u8* p = value_data(d, v);
  if (!p) return D3DERR_INVALIDCALL_FX;
  const u32 each = v->rows * v->cols;
  const u32 room = v->elements ? v->elements : 1u;
  for (u32 e = 0; e < count && e < room; ++e)
    for (u32 i = 0; i < each && i < 4; ++i)
      write_word(v, p, e * each + i, (double)in[e * 4 + i]);
  return 0;
}
int get_vectors(FxData* d, const char* h, float* out, u32 count) {
  FxValue* v = find_value(d, h);
  if (!v || !out || v->cls == PC_OBJECT) return D3DERR_INVALIDCALL_FX;
  const u8* p = value_data(d, v);
  if (!p) return D3DERR_INVALIDCALL_FX;
  const u32 each = v->rows * v->cols;
  const u32 room = v->elements ? v->elements : 1u;
  for (u32 e = 0; e < count; ++e) {
    for (u32 i = 0; i < 4; ++i) out[e * 4 + i] = 0.0f;
    if (e >= room) continue;
    for (u32 i = 0; i < each && i < 4; ++i)
      out[e * 4 + i] = (float)read_word(v, p, e * each + i);
  }
  return 0;
}
int TRT_GUEST_ABI be_SetVector(void* self, const char* h, const float* v) {
  return set_vectors(&((FxObject*)self)->data, h, v, 1);
}
int TRT_GUEST_ABI be_GetVector(void* self, const char* h, float* v) {
  return get_vectors(&((FxObject*)self)->data, h, v, 1);
}
int TRT_GUEST_ABI be_SetVectorArray(void* self, const char* h, const float* v, u32 n) {
  return set_vectors(&((FxObject*)self)->data, h, v, n);
}
int TRT_GUEST_ABI be_GetVectorArray(void* self, const char* h, float* v, u32 n) {
  return get_vectors(&((FxObject*)self)->data, h, v, n);
}

// D3DXMATRIX is 4x4 row-major; parameter storage is rows x columns.
int set_matrices(FxData* d, const char* h, const float* const* in, u32 count,
                 bool transpose) {
  FxValue* v = find_value(d, h);
  if (!v || !in || v->cls == PC_OBJECT) return D3DERR_INVALIDCALL_FX;
  u8* p = value_data(d, v);
  if (!p) return D3DERR_INVALIDCALL_FX;
  const u32 room = v->elements ? v->elements : 1u;
  for (u32 e = 0; e < count && e < room; ++e) {
    if (!in[e]) continue;
    for (u32 r = 0; r < v->rows && r < 4; ++r)
      for (u32 c = 0; c < v->cols && c < 4; ++c)
        write_word(v, p, e * v->rows * v->cols + r * v->cols + c,
                   (double)in[e][transpose ? c * 4 + r : r * 4 + c]);
  }
  return 0;
}
int get_matrices(FxData* d, const char* h, float* const* out, u32 count,
                 bool transpose) {
  FxValue* v = find_value(d, h);
  if (!v || !out || v->cls == PC_OBJECT) return D3DERR_INVALIDCALL_FX;
  const u8* p = value_data(d, v);
  if (!p) return D3DERR_INVALIDCALL_FX;
  const u32 room = v->elements ? v->elements : 1u;
  for (u32 e = 0; e < count; ++e) {
    if (!out[e]) continue;
    for (int i = 0; i < 16; ++i) out[e][i] = 0.0f;
    if (e >= room) continue;
    for (u32 r = 0; r < v->rows && r < 4; ++r)
      for (u32 c = 0; c < v->cols && c < 4; ++c)
        out[e][transpose ? c * 4 + r : r * 4 + c] =
            (float)read_word(v, p, e * v->rows * v->cols + r * v->cols + c);
  }
  return 0;
}

int set_matrix_flat(void* self, const char* h, const float* m, u32 n, bool tr) {
  if (!m) return D3DERR_INVALIDCALL_FX;
  vector<const float*> ptrs(n);
  for (u32 i = 0; i < n; ++i) ptrs[i] = m + i * 16;
  return set_matrices(&((FxObject*)self)->data, h, ptrs.data(), n, tr);
}
int get_matrix_flat(void* self, const char* h, float* m, u32 n, bool tr) {
  if (!m) return D3DERR_INVALIDCALL_FX;
  vector<float*> ptrs(n);
  for (u32 i = 0; i < n; ++i) ptrs[i] = m + i * 16;
  return get_matrices(&((FxObject*)self)->data, h, ptrs.data(), n, tr);
}

int TRT_GUEST_ABI be_SetMatrix(void* s, const char* h, const float* m) {
  return set_matrix_flat(s, h, m, 1, false);
}
int TRT_GUEST_ABI be_GetMatrix(void* s, const char* h, float* m) {
  return get_matrix_flat(s, h, m, 1, false);
}
int TRT_GUEST_ABI be_SetMatrixArray(void* s, const char* h, const float* m, u32 n) {
  return set_matrix_flat(s, h, m, n, false);
}
int TRT_GUEST_ABI be_GetMatrixArray(void* s, const char* h, float* m, u32 n) {
  return get_matrix_flat(s, h, m, n, false);
}
int TRT_GUEST_ABI be_SetMatrixPointerArray(void* s, const char* h,
                                           const float* const* m, u32 n) {
  return set_matrices(&((FxObject*)s)->data, h, m, n, false);
}
int TRT_GUEST_ABI be_GetMatrixPointerArray(void* s, const char* h, float** m, u32 n) {
  FxData* d = &((FxObject*)s)->data;
  FxValue* v = find_value(d, h);
  if (!v || !m) return D3DERR_INVALIDCALL_FX;
  u8* p = value_data(d, v);
  if (!p) return D3DERR_INVALIDCALL_FX;
  const u32 room = v->elements ? v->elements : 1u;
  for (u32 e = 0; e < n; ++e)
    m[e] = e < room ? (float*)(p + e * v->rows * v->cols * 4) : nullptr;
  return 0;
}
int TRT_GUEST_ABI be_SetMatrixTranspose(void* s, const char* h, const float* m) {
  return set_matrix_flat(s, h, m, 1, true);
}
int TRT_GUEST_ABI be_GetMatrixTranspose(void* s, const char* h, float* m) {
  return get_matrix_flat(s, h, m, 1, true);
}
int TRT_GUEST_ABI be_SetMatrixTransposeArray(void* s, const char* h, const float* m, u32 n) {
  return set_matrix_flat(s, h, m, n, true);
}
int TRT_GUEST_ABI be_GetMatrixTransposeArray(void* s, const char* h, float* m, u32 n) {
  return get_matrix_flat(s, h, m, n, true);
}
int TRT_GUEST_ABI be_SetMatrixTransposePointerArray(void* s, const char* h,
                                                    const float* const* m, u32 n) {
  return set_matrices(&((FxObject*)s)->data, h, m, n, true);
}
int TRT_GUEST_ABI be_GetMatrixTransposePointerArray(void* s, const char* h,
                                                    float** m, u32 n) {
  // Pointers into storage cannot be transposed, so this is the one getter
  // that cannot be honest without a second copy per parameter.
  (void)s; (void)h;
  if (m) for (u32 i = 0; i < n; ++i) m[i] = nullptr;
  return E_NOTIMPL_FX;
}

int TRT_GUEST_ABI be_SetString(void* self, const char* h, const char* text) {
  FxData* d = &((FxObject*)self)->data;
  FxValue* v = find_value(d, h);
  if (!v || !text) return D3DERR_INVALIDCALL_FX;
  *value_string(v) = text;
  return 0;
}
int TRT_GUEST_ABI be_GetString(void* self, const char* h, const char** text) {
  FxData* d = &((FxObject*)self)->data;
  FxValue* v = find_value(d, h);
  if (!v || !text) return D3DERR_INVALIDCALL_FX;
  *text = value_string(v)->c_str();
  return 0;
}
int TRT_GUEST_ABI be_SetTexture(void* self, const char* h, void* texture) {
  FxData* d = &((FxObject*)self)->data;
  FxValue* v = find_value(d, h);
  if (!v) return D3DERR_INVALIDCALL_FX;
  void** slot = value_texture(v);
  if (*slot != texture) {
    com_addref(texture);
    com_release(*slot);
    *slot = texture;
  }
  return 0;
}
int TRT_GUEST_ABI be_GetTexture(void* self, const char* h, void** texture) {
  FxData* d = &((FxObject*)self)->data;
  FxValue* v = find_value(d, h);
  if (!v || !texture) return D3DERR_INVALIDCALL_FX;
  *texture = *value_texture(v);
  com_addref(*texture);
  return 0;
}
int get_shader_param(void* self, const char* h, void** shader, bool vertex) {
  FxObject* o = (FxObject*)self;
  if (shader) *shader = nullptr;
  FxValue* v = find_value(&o->data, h);
  if (!v || !shader) return D3DERR_INVALIDCALL_FX;
  if (v->shader_code.empty() || !o->device)
    return E_NOTIMPL_FX;  // text shader: no bytecode without a compiler
  void** vt = *(void***)o->device;
  void* fn = vt ? vt[vertex ? 91 : 106] : nullptr;  // CreateVertex/PixelShader
  if (!fn) return E_NOTIMPL_FX;
  return ((int(TRT_GUEST_ABI*)(void*, const u32*, void**))fn)(
      o->device, v->shader_code.data(), shader);
}
int TRT_GUEST_ABI be_GetPixelShader(void* self, const char* h, void** shader) {
  return get_shader_param(self, h, shader, false);
}
int TRT_GUEST_ABI be_GetVertexShader(void* self, const char* h, void** shader) {
  return get_shader_param(self, h, shader, true);
}
int TRT_GUEST_ABI be_SetArrayRange(void* self, const char* h, u32 start, u32 end) {
  FxData* d = &((FxObject*)self)->data;
  FxValue* v = find_value(d, h);
  if (!v || end < start) return D3DERR_INVALIDCALL_FX;
  v->array_start = start;
  v->array_end = end;
  return 0;
}

// ---- ID3DXEffect ----------------------------------------------------------
// IDirect3DDevice9 slots (bridge_d3d9.cpp) and ID3DXEffectStateManager slots.
constexpr u32 DEV_SET_TRANSFORM = 44, DEV_SET_MATERIAL = 49,
              DEV_SET_LIGHT = 51, DEV_LIGHT_ENABLE = 53,
              DEV_SET_RENDER_STATE = 57, DEV_SET_TEXTURE = 65,
              DEV_SET_TEXTURE_STAGE_STATE = 67, DEV_SET_SAMPLER_STATE = 69,
              DEV_SET_NPATCH_MODE = 79, DEV_SET_FVF = 89,
              DEV_CREATE_VS = 91, DEV_SET_VS = 92, DEV_CREATE_PS = 106,
              DEV_SET_PS = 107;
// ID3DXEffectStateManager slots, in interface order.
constexpr u32 SM_SET_TRANSFORM = 3, SM_SET_MATERIAL = 4, SM_SET_LIGHT = 5,
              SM_LIGHT_ENABLE = 6, SM_SET_RENDER_STATE = 7,
              SM_SET_TEXTURE = 8, SM_SET_TEXTURE_STAGE_STATE = 9,
              SM_SET_SAMPLER_STATE = 10, SM_SET_NPATCH_MODE = 11,
              SM_SET_FVF = 12;

void* vtable_slot(void* obj, u32 slot) {
  if (!obj || (uintptr_t)obj < 65536u) return nullptr;
  void** vt = *(void***)obj;
  return vt ? vt[slot] : nullptr;
}
void call_u32_u32(void* obj, u32 slot, u32 a, u32 b) {
  void* fn = vtable_slot(obj, slot);
  if (fn) ((int(TRT_GUEST_ABI*)(void*, u32, u32))fn)(obj, a, b);
}
void call_u32_u32_u32(void* obj, u32 slot, u32 a, u32 b, u32 c) {
  void* fn = vtable_slot(obj, slot);
  if (fn) ((int(TRT_GUEST_ABI*)(void*, u32, u32, u32))fn)(obj, a, b, c);
}
void call_u32_ptr(void* obj, u32 slot, u32 a, void* b) {
  void* fn = vtable_slot(obj, slot);
  if (fn) ((int(TRT_GUEST_ABI*)(void*, u32, void*))fn)(obj, a, b);
}

void apply_render_state(FxObject* o, u32 id, u32 value) {
  if (o->state_manager) call_u32_u32(o->state_manager, SM_SET_RENDER_STATE, id, value);
  else call_u32_u32(o->device, DEV_SET_RENDER_STATE, id, value);
}
void apply_sampler_state(FxObject* o, u32 stage, u32 id, u32 value) {
  if (o->state_manager)
    call_u32_u32_u32(o->state_manager, SM_SET_SAMPLER_STATE, stage, id, value);
  else
    call_u32_u32_u32(o->device, DEV_SET_SAMPLER_STATE, stage, id, value);
}
void apply_texture(FxObject* o, u32 stage, void* texture) {
  if (o->state_manager) call_u32_ptr(o->state_manager, SM_SET_TEXTURE, stage, texture);
  else call_u32_ptr(o->device, DEV_SET_TEXTURE, stage, texture);
}

vector<float> state_floats(FxObject* o, const FxState& st, u32 count);

u32 state_word(FxObject* o, const FxState& st, bool is_float) {
  if (st.preshader >= 0) {
    const vector<float> v = state_floats(o, st, 1);
    const float f = v.empty() ? 0.0f : v[0];
    if (is_float) {
      u32 bits = 0;
      memcpy(&bits, &f, 4);
      return bits;
    }
    return (u32)(i32)f;
  }
  if (st.param.empty()) return st.value;
  FxValue* v = find_value(&o->data, st.param.c_str());
  if (!v) return st.value;
  const u8* p = value_data(&o->data, v);
  if (!p) return st.value;
  if (is_float) {
    const float f = (float)read_word(v, p, 0);
    u32 bits = 0;
    memcpy(&bits, &f, 4);
    return bits;
  }
  return (u32)(i32)read_word(v, p, 0);
}


// ---- shader CTAB, preshaders, constant upload ----------------------------
// CTAB layout is d3dx9shader.h (see the constant-table object below); this
// is the lightweight reader the effect runtime needs at BeginPass time.
struct CtabInfo {
  string name;
  u32 regset = 0, regidx = 0, regcnt = 0;
  u32 cls = 0, type = 3, rows = 1, cols = 1, elements = 1;
  vector<u32> def_words;
};

u32 rd32(const u8* p) {
  u32 v;
  memcpy(&v, p, 4);
  return v;
}
u32 rd16(const u8* p) {
  u16 v;
  memcpy(&v, p, 2);
  return v;
}

bool parse_ctab_blob(const u8* base, u32 size, vector<CtabInfo>* out) {
  if (!base || size < 28 || rd32(base) != 28) return false;
  const u32 constants = rd32(base + 12);
  const u32 infos = rd32(base + 16);
  if (constants > 65536 || infos > size ||
      constants > (size - infos) / 20)
    return false;
  for (u32 i = 0; i < constants; ++i) {
    const u8* info = base + infos + i * 20;
    const u32 name_off = rd32(info);
    const u32 type_off = rd32(info + 12);
    const u32 def_off = rd32(info + 16);
    if (type_off > size || size - type_off < 16) return false;
    const u8* t = base + type_off;
    CtabInfo c;
    if (name_off && name_off < size) {
      const char* s = (const char*)base + name_off;
      const size_t room = size - name_off;
      size_t n = 0;
      while (n < room && s[n]) ++n;
      c.name.assign(s, n);
    }
    c.regset = rd16(info + 4);
    c.regidx = rd16(info + 6);
    c.regcnt = rd16(info + 8);
    c.cls = rd16(t);
    c.type = rd16(t + 2);
    c.rows = rd16(t + 4) ? rd16(t + 4) : 1;
    c.cols = rd16(t + 6) ? rd16(t + 6) : 1;
    c.elements = rd16(t + 8) ? rd16(t + 8) : 1;
    if (def_off && def_off < size) {
      const u32 words = c.cls == PC_STRUCT
                            ? c.regcnt * 4
                            : c.rows * c.cols * c.elements;
      for (u32 w = 0; w < words && def_off + w * 4 + 4 <= size; ++w)
        c.def_words.push_back(rd32(base + def_off + w * 4));
    }
    out->push_back(c);
  }
  return true;
}

bool parse_shader_ctab(const vector<u32>& code, vector<CtabInfo>* out) {
  if (code.size() < 2) return false;
  const void* data = nullptr;
  u32 size = 0;
  if (dx_FindShaderComment(code.data(), 0x42415443u /* 'CTAB' */, &data,
                           &size) != 0 ||
      !data)
    return false;
  return parse_ctab_blob((const u8*)data, size, out);
}

// Preshader opcodes, in the order run_preshader switches on them.
enum {
  PSOP_MOV = 1, PSOP_NEG, PSOP_RCP, PSOP_FRC, PSOP_EXP, PSOP_LOG, PSOP_RSQ,
  PSOP_SIN, PSOP_COS, PSOP_ASIN, PSOP_ACOS, PSOP_ATAN, PSOP_MIN, PSOP_MAX,
  PSOP_LT, PSOP_GE, PSOP_ADD, PSOP_MUL, PSOP_ATAN2, PSOP_DIV, PSOP_CMP,
  PSOP_DOT = 23, PSOP_MIN_SCALAR = 25, PSOP_MAX_SCALAR, PSOP_LT_SCALAR,
  PSOP_GE_SCALAR, PSOP_ADD_SCALAR, PSOP_MUL_SCALAR, PSOP_ATAN2_SCALAR,
  PSOP_DIV_SCALAR
};

bool parse_preshader_blob(const u32* tok, u32 count, FxPreshader* out,
                          string* err) {
  char line[160];
  if (count < 2 || (tok[0] >> 16) != 0x4658u ||
      (tok[0] & 0xffffu) < 0x200u || (tok[0] & 0xffffu) > 0x201u) {
    *err = "unsupported preshader version token";
    return false;
  }
  const u32* section[4] = {nullptr, nullptr, nullptr, nullptr};
  u32 section_len[4] = {0, 0, 0, 0};
  // 0 CTAB, 1 PRSI, 2 FXLC, 3 CLIT
  static const u32 fourcc[4] = {0x42415443u, 0x49535250u, 0x434c5846u,
                                0x54494c43u};
  u32 i = 1;
  while (i < count) {
    if (tok[i] == 0xffffu) break;  // standalone preshader EOS token
    if ((tok[i] & 0xffffu) != 0xfffeu) {
      *err = "malformed preshader section token";
      return false;
    }
    const u32 len = tok[i] >> 16;
    if (len < 1 || i + 1 + len > count) {
      *err = "preshader section overruns the blob";
      return false;
    }
    int which = -1;
    for (int k = 0; k < 4; ++k)
      if (tok[i + 1] == fourcc[k]) which = k;
    if (which < 0) {
      snprintf(line, sizeof(line), "unknown preshader section 0x%08x",
               tok[i + 1]);
      *err = line;
      return false;
    }
    if (section[which]) {
      *err = "duplicate preshader section";
      return false;
    }
    section[which] = tok + i + 1;
    section_len[which] = len;
    i += 1 + len;
  }
  if (!section[0] || !section[2] || !section[3]) {
    *err = "preshader is missing its CTAB, FXLC or CLIT section";
    return false;
  }
  // CLIT: literal doubles.
  if (section_len[3] < 2 || section[3][1] > (section_len[3] - 2) / 2) {
    *err = "malformed preshader CLIT section";
    return false;
  }
  out->literals.resize(section[3][1]);
  if (!out->literals.empty())
    memcpy(out->literals.data(), section[3] + 2,
           out->literals.size() * sizeof(double));
  // CTAB: the input symbols.
  vector<CtabInfo> infos;
  if (!parse_ctab_blob((const u8*)(section[0] + 1),
                       (section_len[0] - 1) * 4, &infos)) {
    *err = "malformed preshader CTAB section";
    return false;
  }
  for (size_t k = 0; k < infos.size(); ++k) {
    if (infos[k].regset != RS_FLOAT4) {
      *err = "preshader input '" + infos[k].name +
             "' is not in the float register set";
      return false;
    }
    FxPreshader::Symbol sym;
    sym.name = infos[k].name;
    sym.reg_index = infos[k].regidx;
    sym.reg_count = infos[k].regcnt;
    sym.cls = infos[k].cls;
    sym.type = infos[k].type;
    sym.rows = infos[k].rows;
    sym.cols = infos[k].cols;
    sym.elements = infos[k].elements;
    out->symbols.push_back(sym);
    if (sym.reg_index + sym.reg_count > out->register_count)
      out->register_count = sym.reg_index + sym.reg_count;
  }
  // PRSI: which output registers the preshader writes.
  if (section[1]) {
    if (section_len[1] < 8 ||
        section[1][7] > (section_len[1] - 8) / 2) {
      *err = "malformed preshader PRSI section";
      return false;
    }
    for (u32 k = 0; k < section[1][7]; ++k) {
      const u32 base = section[1][8 + k * 2];
      const u32 cnt = section[1][9 + k * 2];
      out->output_map.push_back(std::make_pair(base, cnt));
      if (base + cnt > out->register_count)
        out->register_count = base + cnt;
    }
  }
  // FXLC: the instructions. Operand order is sources, then destination.
  const u32* fx = section[2];
  const u32 fx_len = section_len[2];
  if (fx_len < 2 || fx[1] > fx_len / 2) {
    *err = "malformed preshader FXLC section";
    return false;
  }
  u32 p = 2;
  for (u32 inst_i = 0; inst_i < fx[1]; ++inst_i) {
    if (p + 2 > fx_len) {
      *err = "preshader instruction overruns the FXLC section";
      return false;
    }
    const u32 op_tok = fx[p];
    const u32 operand_count = fx[p + 1] + 1;
    p += 2;
    int opcode = 0;
    switch ((op_tok >> 16) & 0xffffu) {
      case 0x1000: opcode = PSOP_MOV; break;
      case 0x1010: opcode = PSOP_NEG; break;
      case 0x1030: opcode = PSOP_RCP; break;
      case 0x1040: opcode = PSOP_FRC; break;
      case 0x1050: opcode = PSOP_EXP; break;
      case 0x1060: opcode = PSOP_LOG; break;
      case 0x1070: opcode = PSOP_RSQ; break;
      case 0x1080: opcode = PSOP_SIN; break;
      case 0x1090: opcode = PSOP_COS; break;
      case 0x10a0: opcode = PSOP_ASIN; break;
      case 0x10b0: opcode = PSOP_ACOS; break;
      case 0x10c0: opcode = PSOP_ATAN; break;
      case 0x2000: opcode = PSOP_MIN; break;
      case 0x2010: opcode = PSOP_MAX; break;
      case 0x2020: opcode = PSOP_LT; break;
      case 0x2030: opcode = PSOP_GE; break;
      case 0x2040: opcode = PSOP_ADD; break;
      case 0x2050: opcode = PSOP_MUL; break;
      case 0x2060: opcode = PSOP_ATAN2; break;
      case 0x2080: opcode = PSOP_DIV; break;
      case 0x3000: opcode = PSOP_CMP; break;
      case 0x5000: opcode = PSOP_DOT; break;
      case 0xa000: opcode = PSOP_MIN_SCALAR; break;
      case 0xa010: opcode = PSOP_MAX_SCALAR; break;
      case 0xa020: opcode = PSOP_LT_SCALAR; break;
      case 0xa030: opcode = PSOP_GE_SCALAR; break;
      case 0xa040: opcode = PSOP_ADD_SCALAR; break;
      case 0xa050: opcode = PSOP_MUL_SCALAR; break;
      case 0xa060: opcode = PSOP_ATAN2_SCALAR; break;
      case 0xa080: opcode = PSOP_DIV_SCALAR; break;
      default:
        snprintf(line, sizeof(line),
                 "unsupported preshader opcode 0x%04x",
                 (op_tok >> 16) & 0xffffu);
        *err = line;
        return false;
    }
    FxPreshader::Inst inst;
    inst.opcode = opcode;
    inst.elems = op_tok & 0xffu;
    if (inst.elems < 1 || inst.elems > 4 || operand_count < 2 ||
        operand_count > 4) {
      *err = "malformed preshader instruction shape";
      return false;
    }
    for (u32 o = 0; o < operand_count; ++o) {
      if (p + 3 > fx_len) {
        *err = "preshader operand overruns the FXLC section";
        return false;
      }
      const u32 num_arrays = fx[p];
      const u32 kind = fx[p + 1];
      const u32 item = fx[p + 2];
      FxPreshader::Operand operand;
      operand.index = item;
      if (kind == 1) {
        operand.type = 2;
        if (item >= out->literals.size()) {
          *err = "preshader literal index out of range";
          return false;
        }
      } else if (kind == 2) {
        operand.type = 0;
      } else if (kind == 4) {
        operand.type = 1;
        const u32 regs = (item + inst.elems + 3) / 4;
        if (regs > out->register_count) out->register_count = regs;
      } else if (kind == 7) {
        operand.type = 3;
        if (item + inst.elems > out->temp_count)
          out->temp_count = item + inst.elems;
      } else {
        snprintf(line, sizeof(line),
                 "unsupported preshader operand kind %u", kind);
        *err = line;
        return false;
      }
      if (num_arrays) {
        if (operand.type != 0 || p + 3 + num_arrays * 2 > fx_len) {
          *err = "malformed preshader relative addressing";
          return false;
        }
        for (u32 a = 0; a < num_arrays; ++a) {
          const u32 jmp = fx[p + 4 + a * 2];
          operand.array_regs.push_back(((jmp >> 4) * 4) + ((jmp >> 2) & 3));
        }
      }
      inst.ops.push_back(operand);
      p += 3 + num_arrays * 2;
    }
    out->insts.push_back(inst);
  }
  return true;
}

// 1 = preshader found and parsed, 0 = none, -1 = present but unsupported.
int find_shader_preshader(const vector<u32>& code, FxPreshader* out,
                          string* err) {
  size_t i = 1;  // skip the version token; comments lead the bytecode
  while (i < code.size()) {
    const u32 tok = code[i];
    if ((tok & 0xffffu) != 0xfffeu) break;
    const u32 len = tok >> 16;
    if (i + 1 + len > code.size()) break;
    if (len >= 1 && (code[i + 1] >> 16) == 0x4658u)
      return parse_preshader_blob(code.data() + i + 1, len, out, err) ? 1
                                                                       : -1;
    i += 1 + len;
  }
  return 0;
}

float param_word_as_float(FxValue* v, const u8* p, u32 i) {
  return (float)read_word(v, p, i);
}

// Pack a parameter (or CTAB defaults) into float constant registers.
vector<float> pack_float_regs(FxObject* o, FxValue* v, const CtabInfo& c) {
  vector<float> regs((size_t)c.regcnt * 4, 0.0f);
  const u8* data = v ? value_data(&o->data, v) : nullptr;
  const u32 words = v ? v->bytes / 4 : (u32)c.def_words.size();
  const auto word = [&](u32 i) -> float {
    if (i >= words) return 0.0f;
    if (v && data) return param_word_as_float(v, data, i);
    if (c.type == PT_FLOAT) {
      float f;
      const u32 bits = c.def_words[i];
      memcpy(&f, &bits, 4);
      return f;
    }
    return (float)(i32)c.def_words[i];
  };
  if (c.cls == PC_MATRIX_ROWS || c.cls == PC_MATRIX_COLUMNS) {
    for (u32 e = 0; e < c.elements; ++e)
      for (u32 r = 0; r < c.rows && r < 4; ++r)
        for (u32 k = 0; k < c.cols && k < 4; ++k) {
          const u32 reg = c.cls == PC_MATRIX_ROWS ? e * c.rows + r
                                                  : e * c.cols + k;
          const u32 comp = c.cls == PC_MATRIX_ROWS ? k : r;
          if (reg < c.regcnt)
            regs[reg * 4 + comp] = word(e * c.rows * c.cols + r * c.cols + k);
        }
  } else if (c.cls == PC_STRUCT) {
    // Members are packed tight in the parameter; registers take the words
    // in order (exact when members are float4-sized, the common case).
    for (u32 i = 0; i < words && i < c.regcnt * 4; ++i) regs[i] = word(i);
  } else {
    for (u32 e = 0; e < c.elements && e < c.regcnt; ++e)
      for (u32 k = 0; k < c.cols && k < 4; ++k)
        regs[e * 4 + k] = word(e * c.cols + k);
  }
  return regs;
}

bool run_preshader(FxObject* o, const FxPreshader& ps,
                   vector<float>* out_regs) {
  vector<float> inregs((size_t)ps.register_count * 4, 0.0f);
  for (size_t s = 0; s < ps.symbols.size(); ++s) {
    const FxPreshader::Symbol& sym = ps.symbols[s];
    CtabInfo c;
    c.name = sym.name;
    c.regset = RS_FLOAT4;
    c.regidx = sym.reg_index;
    c.regcnt = sym.reg_count;
    c.cls = sym.cls;
    c.type = sym.type;
    c.rows = sym.rows;
    c.cols = sym.cols;
    c.elements = sym.elements;
    FxValue* v = find_value(&o->data, sym.name.c_str());
    const vector<float> regs = pack_float_regs(o, v, c);
    for (size_t i = 0; i < regs.size() &&
                       sym.reg_index * 4 + i < inregs.size();
         ++i)
      inregs[sym.reg_index * 4 + i] = regs[i];
  }
  out_regs->assign((size_t)ps.register_count * 4, 0.0f);
  vector<double> temps(ps.temp_count, 0.0);
  for (size_t ii = 0; ii < ps.insts.size(); ++ii) {
    const FxPreshader::Inst& inst = ps.insts[ii];
    const u32 elems = inst.elems;
    const bool scalar_op = inst.opcode >= PSOP_MIN_SCALAR;
    double src[3][4] = {};
    const size_t sources = inst.ops.size() - 1;
    for (size_t o_i = 0; o_i < sources; ++o_i) {
      const FxPreshader::Operand& operand = inst.ops[o_i];
      const bool scalar = scalar_op && o_i == 0;
      if (!operand.array_regs.empty()) {
        // Relative addressing: the operand index names an int input
        // holding the array element, chained through array_regs.
        const auto in_int = [&](u32 at) -> i32 {
          if (at >= inregs.size()) return 0;
          i32 v;
          memcpy(&v, &inregs[at], 4);
          return v;
        };
        i32 index = in_int(((operand.index >> 4) * 4) +
                           ((operand.index >> 2) & 3));
        for (size_t a = 0; a < operand.array_regs.size(); ++a)
          index = in_int(operand.array_regs[a] + (u32)index);
        src[o_i][0] = index;
        continue;
      }
      for (u32 e = 0; e < elems; ++e) {
        const u32 at = operand.index + (scalar ? 0 : e);
        double value = 0.0;
        if (operand.type == 2) {
          value = at < ps.literals.size() ? ps.literals[at] : 0.0;
        } else if (operand.type == 0) {
          value = at < inregs.size() ? inregs[at] : 0.0;
        } else if (operand.type == 1) {
          value = at < out_regs->size() ? (*out_regs)[at] : 0.0;
        } else {
          value = at < temps.size() ? temps[at] : 0.0;
        }
        src[o_i][e] = value;
      }
    }
    double dst[4] = {};
    for (u32 e = 0; e < elems; ++e) {
      const double a = scalar_op ? src[0][0] : src[0][e];
      const double b = src[1][e];
      switch (inst.opcode) {
        case PSOP_MOV: dst[e] = src[0][e]; break;
        case PSOP_NEG: dst[e] = -src[0][e]; break;
        case PSOP_RCP: dst[e] = 1.0 / src[0][e]; break;
        case PSOP_FRC: dst[e] = src[0][e] - floor(src[0][e]); break;
        case PSOP_EXP: dst[e] = exp(src[0][e]); break;
        case PSOP_LOG: dst[e] = log(src[0][e]); break;
        case PSOP_RSQ: dst[e] = 1.0 / sqrt(src[0][e]); break;
        case PSOP_SIN: dst[e] = sin(src[0][e]); break;
        case PSOP_COS: dst[e] = cos(src[0][e]); break;
        case PSOP_ASIN: dst[e] = asin(src[0][e]); break;
        case PSOP_ACOS: dst[e] = acos(src[0][e]); break;
        case PSOP_ATAN: dst[e] = atan(src[0][e]); break;
        case PSOP_MIN: case PSOP_MIN_SCALAR:
          dst[e] = a < b ? a : b; break;
        case PSOP_MAX: case PSOP_MAX_SCALAR:
          dst[e] = a > b ? a : b; break;
        case PSOP_LT: case PSOP_LT_SCALAR:
          dst[e] = a < b ? 1.0 : 0.0; break;
        case PSOP_GE: case PSOP_GE_SCALAR:
          dst[e] = a >= b ? 1.0 : 0.0; break;
        case PSOP_ADD: case PSOP_ADD_SCALAR: dst[e] = a + b; break;
        case PSOP_MUL: case PSOP_MUL_SCALAR: dst[e] = a * b; break;
        case PSOP_ATAN2: case PSOP_ATAN2_SCALAR:
          dst[e] = atan2(a, b); break;
        case PSOP_DIV: case PSOP_DIV_SCALAR: dst[e] = a / b; break;
        case PSOP_CMP: dst[e] = src[0][e] >= 0.0 ? src[1][e] : src[2][e];
          break;
        case PSOP_DOT: {
          double sum = 0.0;
          for (u32 k = 0; k < elems; ++k) sum += src[0][k] * src[1][k];
          dst[e] = sum;
          break;
        }
        default: return false;
      }
    }
    const FxPreshader::Operand& dest = inst.ops.back();
    for (u32 e = 0; e < elems; ++e) {
      const u32 at = dest.index + e;
      if (dest.type == 3) {
        if (at < temps.size()) temps[at] = dst[e];
      } else if (dest.type == 1) {
        if (at >= out_regs->size()) out_regs->resize(at + 1, 0.0f);
        (*out_regs)[at] = (float)dst[e];
      } else {
        return false;
      }
    }
  }
  return true;
}

void bind_texture_param_elem(FxObject* o, u32 stage, FxValue* v, u32 elem) {
  if (!v) return;
  string ref = v->texture_ref;
  if (elem < v->texture_refs_elem.size() &&
      !v->texture_refs_elem[elem].empty())
    ref = v->texture_refs_elem[elem];
  if (!ref.empty()) {
    FxValue* tex = find_value(&o->data, ref.c_str());
    if (tex) apply_texture(o, stage, *value_texture(tex));
  } else {
    apply_texture(o, stage, *value_texture(v));
  }
  const vector<std::pair<u32, u32> >* states = &v->sampler_states;
  if (elem < v->sampler_states_elem.size() &&
      !v->sampler_states_elem[elem].empty())
    states = &v->sampler_states_elem[elem];
  for (size_t i = 0; i < states->size(); ++i)
    apply_sampler_state(o, stage, (*states)[i].first, (*states)[i].second);
}

// Upload every CTAB constant of a bound shader from the effect parameters
// (samplers bind their texture and sampler states), then run the shader's
// preshader and upload the registers it computes.
void upload_shader_constants(FxObject* o, bool vertex,
                             const vector<u32>& code) {
  if (code.empty() || !o->device) return;
  const u32 slot_f = vertex ? 94 : 109;   // SetVertex/PixelShaderConstantF
  const u32 slot_i = vertex ? 96 : 111;  // Set*ShaderConstantI
  const u32 slot_b = vertex ? 98 : 113;  // Set*ShaderConstantB
  vector<CtabInfo> infos;
  if (parse_shader_ctab(code, &infos)) {
    for (size_t i = 0; i < infos.size(); ++i) {
      const CtabInfo& c = infos[i];
      bool skip = false;
      for (size_t s = 0; s < o->data.skip_constants.size(); ++s)
        if (o->data.skip_constants[s] == c.name) skip = true;
      if (skip || !c.regcnt) continue;
      FxValue* v = find_value(&o->data, c.name.c_str());
      if (c.regset == RS_SAMPLER) {
        if (!v) continue;
        for (u32 e = 0; e < c.regcnt; ++e) {
          if (v->type >= PT_SAMPLER && v->type <= PT_SAMPLERCUBE)
            bind_texture_param_elem(o, c.regidx + e, v, e);
          else
            apply_texture(o, c.regidx + e, *value_texture(v));
        }
      } else if (c.regset == RS_FLOAT4) {
        const vector<float> regs = pack_float_regs(o, v, c);
        void* fn = vtable_slot(o->device, slot_f);
        if (fn)
          ((int(TRT_GUEST_ABI*)(void*, u32, const float*, u32))fn)(
              o->device, c.regidx, regs.data(), c.regcnt);
      } else if (c.regset == RS_INT4) {
        const vector<float> packed = pack_float_regs(o, v, c);
        vector<i32> regs(packed.size());
        for (size_t k = 0; k < packed.size(); ++k)
          regs[k] = (i32)packed[k];
        void* fn = vtable_slot(o->device, slot_i);
        if (fn)
          ((int(TRT_GUEST_ABI*)(void*, u32, const i32*, u32))fn)(
              o->device, c.regidx, regs.data(), c.regcnt);
      } else if (c.regset == RS_BOOL) {
        const vector<float> packed = pack_float_regs(o, v, c);
        vector<i32> regs(c.regcnt, 0);
        for (u32 k = 0; k < c.regcnt && k * 4 < packed.size(); ++k)
          regs[k] = packed[k * 4] != 0.0f ? 1 : 0;
        void* fn = vtable_slot(o->device, slot_b);
        if (fn)
          ((int(TRT_GUEST_ABI*)(void*, u32, const i32*, u32))fn)(
              o->device, c.regidx, regs.data(), c.regcnt);
      }
    }
  }
  FxPreshader preshader;
  string err;
  const int found = find_shader_preshader(code, &preshader, &err);
  if (found < 0) {
    trt_core_log(("d3dx9: shader preshader not run: " + err).c_str());
    return;
  }
  if (!found) return;
  vector<float> regs;
  if (!run_preshader(o, preshader, &regs)) return;
  void* fn = vtable_slot(o->device, slot_f);
  if (!fn) return;
  const auto upload = [&](u32 first, u32 count) {
    if (!count || first * 4 >= regs.size()) return;
    if ((first + count) * 4 > regs.size())
      count = (u32)regs.size() / 4 - first;
    if (count)
      ((int(TRT_GUEST_ABI*)(void*, u32, const float*, u32))fn)(
          o->device, first, regs.data() + first * 4, count);
  };
  if (preshader.output_map.empty()) {
    upload(0, preshader.register_count);
  } else {
    for (size_t i = 0; i < preshader.output_map.size(); ++i)
      upload(preshader.output_map[i].first, preshader.output_map[i].second);
  }
}

vector<float> state_floats(FxObject* o, const FxState& st, u32 count) {
  vector<float> out(count, 0.0f);
  if (st.preshader >= 0 &&
      st.preshader < (int)o->data.preshaders.size()) {
    vector<float> regs;
    if (run_preshader(o, o->data.preshaders[st.preshader], &regs))
      for (u32 i = 0; i < count && i < regs.size(); ++i) out[i] = regs[i];
    return out;
  }
  if (!st.param.empty()) {
    FxValue* v = find_value(&o->data, st.param.c_str());
    const u8* p = v ? value_data(&o->data, v) : nullptr;
    if (v && p) {
      const u32 words = v->bytes / 4;
      // A float4x3 parameter feeding a 4x4 transform keeps its rows.
      if (count == 16 && v->rows == 4 && v->cols == 3 && words >= 12) {
        for (u32 r = 0; r < 4; ++r)
          for (u32 k = 0; k < 3; ++k)
            out[r * 4 + k] = param_word_as_float(v, p, r * 3 + k);
        out[15] = 1.0f;
        return out;
      }
      for (u32 i = 0; i < count && i < words; ++i)
        out[i] = param_word_as_float(v, p, i);
      if (count == 16 && words < 16) out[15] = 1.0f;
    }
    return out;
  }
  for (u32 i = 0; i < count && i < st.vec.size(); ++i) out[i] = st.vec[i];
  if (count == 16 && st.vec.size() < 16 && !st.vec.empty()) out[15] = 1.0f;
  return out;
}

void apply_pass_state(FxObject* o, const FxState& st) {
  switch (st.kind) {
    case 0:
      apply_render_state(o, st.a,
                         state_word(o, st, render_state_is_float(st.a)));
      break;
    case 1:
      apply_sampler_state(o, st.a, st.b, state_word(o, st, st.b == 8));
      break;
    case 2: {  // Texture[stage]
      FxValue* v = st.param.empty()
                       ? nullptr
                       : find_value(&o->data, st.param.c_str());
      if (v) {
        if (v->type >= PT_SAMPLER && v->type <= PT_SAMPLERCUBE)
          bind_texture_param_elem(o, st.a, v, 0);
        else
          apply_texture(o, st.a, *value_texture(v));
      }
      if (!v && st.text.empty() && !st.value)
        apply_texture(o, st.a, nullptr);  // Texture[stage] = NULL
      // A file name in the effect is not loaded by D3DX either; the
      // application sets the texture itself.
      break;
    }
    case 3: {  // Sampler[stage] = sampler parameter or inline block
      FxValue* v = st.param.empty()
                       ? nullptr
                       : find_value(&o->data, st.param.c_str());
      if (v) {
        bind_texture_param_elem(o, st.a, v, 0);
      } else {
        if (st.text.empty() && !st.value && st.samp_states.empty())
          apply_texture(o, st.a, nullptr);  // Sampler[stage] = NULL
        if (!st.text.empty()) {
          FxValue* tex = find_value(&o->data, st.text.c_str());
          if (tex) apply_texture(o, st.a, *value_texture(tex));
        }
        for (size_t i = 0; i < st.samp_states.size(); ++i)
          apply_sampler_state(o, st.a, st.samp_states[i].first,
                              st.samp_states[i].second);
      }
      break;
    }
    case 4: {  // texture stage state
      const u32 value = state_word(o, st, st.b == 7 || st.b == 8 ||
                                               st.b == 9 || st.b == 10 ||
                                               st.b == 22 || st.b == 23);
      if (o->state_manager)
        call_u32_u32_u32(o->state_manager, SM_SET_TEXTURE_STAGE_STATE, st.a,
                         st.b, value);
      else
        call_u32_u32_u32(o->device, DEV_SET_TEXTURE_STAGE_STATE, st.a, st.b,
                         value);
      break;
    }
    case 5: {  // transform
      vector<float> m = state_floats(o, st, 16);
      void* obj = o->state_manager ? o->state_manager : o->device;
      void* fn = vtable_slot(obj, o->state_manager ? SM_SET_TRANSFORM
                                                   : DEV_SET_TRANSFORM);
      if (fn)
        ((int(TRT_GUEST_ABI*)(void*, u32, const float*))fn)(obj, st.a,
                                                            m.data());
      break;
    }
    case 6: {  // material field; the whole D3DMATERIAL9 goes out each time
      if (st.a < 4) {
        const vector<float> v = state_floats(o, st, 4);
        for (int i = 0; i < 4; ++i) o->material[st.a * 4 + i] = v[i];
      } else {
        o->material[16] = state_floats(o, st, 1)[0];
      }
      void* obj = o->state_manager ? o->state_manager : o->device;
      void* fn = vtable_slot(obj, o->state_manager ? SM_SET_MATERIAL
                                                   : DEV_SET_MATERIAL);
      if (fn)
        ((int(TRT_GUEST_ABI*)(void*, const float*))fn)(obj, o->material);
      break;
    }
    case 7: {  // light field; D3DLIGHT9 is 27 floats with a u32 type first
      if (st.a >= o->lights.size()) o->lights.resize(st.a + 1);
      vector<float>& light = o->lights[st.a];
      if (light.size() != 27) light.assign(27, 0.0f);
      if (st.b == 0) {
        const u32 type = state_word(o, st, false);
        memcpy(&light[0], &type, 4);
      } else if (st.b >= 1 && st.b <= 3) {
        const vector<float> v = state_floats(o, st, 4);
        for (int i = 0; i < 4; ++i) light[1 + (st.b - 1) * 4 + i] = v[i];
      } else if (st.b == 4 || st.b == 5) {
        const vector<float> v = state_floats(o, st, 3);
        for (int i = 0; i < 3; ++i)
          light[13 + (st.b - 4) * 3 + i] = v[i];
      } else if (st.b >= 6 && st.b <= 12) {
        light[19 + (st.b - 6)] = state_floats(o, st, 1)[0];
      }
      void* obj = o->state_manager ? o->state_manager : o->device;
      void* fn = vtable_slot(obj, o->state_manager ? SM_SET_LIGHT
                                                   : DEV_SET_LIGHT);
      if (fn)
        ((int(TRT_GUEST_ABI*)(void*, u32, const float*))fn)(obj, st.a,
                                                            light.data());
      break;
    }
    case 8: {  // LightEnable[index]
      void* obj = o->state_manager ? o->state_manager : o->device;
      void* fn = vtable_slot(obj, o->state_manager ? SM_LIGHT_ENABLE
                                                   : DEV_LIGHT_ENABLE);
      if (fn)
        ((int(TRT_GUEST_ABI*)(void*, u32, i32))fn)(
            obj, st.a, state_word(o, st, false) ? 1 : 0);
      break;
    }
    case 9: {  // FVF
      void* obj = o->state_manager ? o->state_manager : o->device;
      void* fn =
          vtable_slot(obj, o->state_manager ? SM_SET_FVF : DEV_SET_FVF);
      if (fn)
        ((int(TRT_GUEST_ABI*)(void*, u32))fn)(obj,
                                              state_word(o, st, false));
      break;
    }
    case 10: {  // NPatch mode (a float segment count)
      void* obj = o->state_manager ? o->state_manager : o->device;
      void* fn = vtable_slot(obj, o->state_manager ? SM_SET_NPATCH_MODE
                                                   : DEV_SET_NPATCH_MODE);
      if (fn)
        ((int(TRT_GUEST_ABI*)(void*, float))fn)(
            obj, state_floats(o, st, 1)[0]);
      break;
    }
    case 11: {  // Vertex/PixelShaderConstant{F,B,I}[register]
      static const u32 slots[6] = {94, 98, 96, 109, 113, 111};
      if (st.a >= 6 || !o->device) break;
      const u32 count = st.value ? st.value : 1;
      const vector<float> v = state_floats(o, st, count * 4);
      void* fn = vtable_slot(o->device, slots[st.a]);
      if (!fn) break;
      if (st.a == 0 || st.a == 3) {
        ((int(TRT_GUEST_ABI*)(void*, u32, const float*, u32))fn)(
            o->device, st.b, v.data(), count);
      } else if (st.a == 1 || st.a == 4) {
        vector<i32> regs(count);
        for (u32 i = 0; i < count; ++i) regs[i] = v[i * 4] != 0.0f;
        ((int(TRT_GUEST_ABI*)(void*, u32, const i32*, u32))fn)(
            o->device, st.b, regs.data(), count);
      } else {
        vector<i32> regs(v.size());
        for (size_t i = 0; i < v.size(); ++i) regs[i] = (i32)v[i];
        ((int(TRT_GUEST_ABI*)(void*, u32, const i32*, u32))fn)(
            o->device, st.b, regs.data(), count);
      }
      break;
    }
  }
}

// A missing compiler leaves the shader unbound. Allow another attempt
// after the swap chain binds a compiler.
void bind_pass_shader(FxObject* o, bool vertex, const FxPass& pass) {
  vector<u32>& bound_code = vertex ? o->vs_bound_code : o->ps_bound_code;
  const vector<u32>* code = vertex ? &pass.vs_code : &pass.ps_code;
  const string& param_name = vertex ? pass.vs_param : pass.ps_param;
  string profile = vertex ? pass.vs_profile : pass.ps_profile;
  string entry = vertex ? pass.vs_entry : pass.ps_entry;
  if (code->empty() && !param_name.empty()) {
    FxValue* param = find_value(&o->data, param_name.c_str());
    if (param && !param->shader_code.empty()) code = &param->shader_code;
    else if (param && param->shader_entry.empty()) {
      // A shader parameter holding NULL: bind no shader.
      void* fn = vtable_slot(o->device, vertex ? DEV_SET_VS : DEV_SET_PS);
      if (fn) ((int(TRT_GUEST_ABI*)(void*, void*))fn)(o->device, nullptr);
      bound_code.clear();
      return;
    }
  }
  if (code->empty() && entry.empty()) {
    bound_code.clear();  // no shader assignment in this pass
    return;
  }
  if (!o->device) return;
  if (code->empty()) {
    FxValue* param = find_value(&o->data, entry.c_str());
    if (param && !param->shader_entry.empty()) {
      profile = param->shader_profile;
      entry = param->shader_entry;
    } else if (param && !param->shader_code.empty()) {
      code = &param->shader_code;
    }
  }
  string& key = vertex ? o->vs_key : o->ps_key;
  void*& cached = vertex ? o->vs_obj : o->ps_obj;
  char code_key[64];
  if (!code->empty())
    snprintf(code_key, sizeof(code_key), "code:%p:%zu",
             (const void*)code->data(), code->size());
  const string want = code->empty() ? profile + ":" + entry : code_key;
  if (key != want) {
    key = want;
    com_release(cached);
    cached = nullptr;
    bound_code.clear();
    vector<u32> compiled;
    const vector<u32>* words = code;
    if (words->empty()) {
      void* code_buf = nullptr;
      void* errors = nullptr;
      void* ctab = nullptr;
      if (dx_CompileShader(o->data.source.c_str(),
                           (u32)o->data.source.size(), nullptr, nullptr,
                           entry.c_str(),
                           profile.empty() ? nullptr : profile.c_str(), 0,
                           &code_buf, &errors, &ctab) == 0 &&
          code_buf) {
        FxBuf* b = (FxBuf*)code_buf;
        const u32* w = (const u32*)(b + 1);
        if (b->bytes >= 4 && b->bytes % 4 == 0)
          compiled.assign(w, w + b->bytes / 4);
      }
      com_release(code_buf);
      com_release(errors);
      com_release(ctab);
      words = &compiled;
    }
    if (!words->empty()) {
      const u32 version = (*words)[0] >> 16;
      if (version == 0xfffeu || version == 0xffffu) {
        bound_code = *words;
        void* fn =
            vtable_slot(o->device, vertex ? DEV_CREATE_VS : DEV_CREATE_PS);
        if (fn)
          ((int(TRT_GUEST_ABI*)(void*, const u32*, void**))fn)(
              o->device, words->data(), &cached);
      }
    }
    if (!cached && bound_code.empty()) key.clear();
  }
  if (cached) {
    void* fn = vtable_slot(o->device, vertex ? DEV_SET_VS : DEV_SET_PS);
    if (fn) ((int(TRT_GUEST_ABI*)(void*, void*))fn)(o->device, cached);
  }
  upload_shader_constants(o, vertex, bound_code);
}

int TRT_GUEST_ABI fx_GetPool(void* self, void** pool) {
  FxObject* o = (FxObject*)self;
  if (!pool) return D3DERR_INVALIDCALL_FX;
  *pool = o->pool;
  if (o->pool) com_addref(o->pool);
  return 0;
}
int TRT_GUEST_ABI fx_SetTechnique(void* self, const char* handle) {
  FxObject* o = (FxObject*)self;
  const int i = find_technique(&o->data, handle);
  if (i < 0) return E_FAIL_FX;
  o->current_technique = i;
  return 0;
}
const char* TRT_GUEST_ABI fx_GetCurrentTechnique(void* self) {
  FxObject* o = (FxObject*)self;
  return o->current_technique >= 0
             ? o->data.techniques[o->current_technique].name.c_str()
             : nullptr;
}

bool technique_valid(FxData* d, int t) {
  if (t < 0 || t >= (int)d->techniques.size()) return false;
  for (size_t i = 0; i < d->techniques[t].passes.size(); ++i) {
    const FxPass& p = d->passes[d->techniques[t].passes[i]];
    const string entries[2] = {p.vs_entry, p.ps_entry};
    const string params[2] = {p.vs_param, p.ps_param};
    const bool has_code[2] = {!p.vs_code.empty(), !p.ps_code.empty()};
    for (int e = 0; e < 2; ++e) {
      if (has_code[e]) continue;
      if (!params[e].empty()) {
        if (!find_value(d, params[e].c_str())) return false;
        continue;
      }
      if (entries[e].empty()) continue;
      if (find_function(d, entries[e].c_str()) < 0 &&
          !find_value(d, entries[e].c_str()))
        return false;
    }
  }
  return true;
}

int TRT_GUEST_ABI fx_ValidateTechnique(void* self, const char* handle) {
  FxObject* o = (FxObject*)self;
  const int t = handle ? find_technique(&o->data, handle) : o->current_technique;
  return technique_valid(&o->data, t) ? 0 : E_FAIL_FX;
}
int TRT_GUEST_ABI fx_FindNextValidTechnique(void* self, const char* handle,
                                            const char** next) {
  FxObject* o = (FxObject*)self;
  if (!next) return D3DERR_INVALIDCALL_FX;
  *next = nullptr;
  int start = handle ? find_technique(&o->data, handle) + 1 : 0;
  if (start < 0) start = 0;
  for (int t = start; t < (int)o->data.techniques.size(); ++t) {
    if (!technique_valid(&o->data, t)) continue;
    *next = o->data.techniques[t].name.c_str();
    return 0;
  }
  return E_FAIL_FX;
}

int TRT_GUEST_ABI fx_IsParameterUsed(void* self, const char* parameter,
                                     const char* technique) {
  FxObject* o = (FxObject*)self;
  FxValue* v = find_value(&o->data, parameter);
  if (!v) return 0;
  const int t = technique ? find_technique(&o->data, technique)
                          : o->current_technique;
  if (t < 0) return 0;
  for (size_t i = 0; i < o->data.techniques[t].passes.size(); ++i) {
    const FxPass& p = o->data.passes[o->data.techniques[t].passes[i]];
    for (size_t s = 0; s < p.states.size(); ++s) {
      const FxState& st = p.states[s];
      if (st.param == v->name ||
          st.param.compare(0, v->name.size() + 1, v->name + ".") == 0 ||
          st.param.compare(0, v->name.size() + 1, v->name + "[") == 0)
        return 1;
      if (st.preshader >= 0 &&
          st.preshader < (int)o->data.preshaders.size()) {
        const FxPreshader& ps = o->data.preshaders[st.preshader];
        for (size_t q = 0; q < ps.symbols.size(); ++q)
          if (ps.symbols[q].name == v->name) return 1;
      }
    }
    if (p.vs_param == v->name || p.ps_param == v->name) return 1;
    const vector<u32>* codes[2] = {&p.vs_code, &p.ps_code};
    for (int e = 0; e < 2; ++e) {
      vector<CtabInfo> infos;
      if (parse_shader_ctab(*codes[e], &infos))
        for (size_t q = 0; q < infos.size(); ++q)
          if (infos[q].name == v->name) return 1;
      FxPreshader ps;
      string err;
      if (find_shader_preshader(*codes[e], &ps, &err) == 1)
        for (size_t q = 0; q < ps.symbols.size(); ++q)
          if (ps.symbols[q].name == v->name) return 1;
    }
    const string entries[2] = {p.vs_entry, p.ps_entry};
    for (int e = 0; e < 2; ++e) {
      const int f = find_function(&o->data, entries[e].c_str());
      if (f >= 0 && contains_word(o->data.functions[f].body, v->name)) return 1;
      // A sampler the shader reads pulls its texture in with it.
      for (size_t q = 0; q < o->data.params.size(); ++q)
        if (o->data.params[q].texture_ref == v->name && f >= 0 &&
            contains_word(o->data.functions[f].body, o->data.params[q].name))
          return 1;
    }
  }
  return 0;
}

int TRT_GUEST_ABI fx_Begin(void* self, u32* passes, u32 flags) {
  FxObject* o = (FxObject*)self;
  (void)flags;  // D3DXFX_DONOTSAVE* : nothing here saves device state
  if (o->current_technique < 0 && !o->data.techniques.empty())
    o->current_technique = 0;
  if (o->current_technique < 0) return E_FAIL_FX;
  if (passes)
    *passes = (u32)o->data.techniques[o->current_technique].passes.size();
  o->in_begin = true;
  return 0;
}

int TRT_GUEST_ABI fx_BeginPass(void* self, u32 index) {
  FxObject* o = (FxObject*)self;
  if (o->current_technique < 0) return E_FAIL_FX;
  const FxTechnique& t = o->data.techniques[o->current_technique];
  if (index >= t.passes.size()) return D3DERR_INVALIDCALL_FX;
  const FxPass& p = o->data.passes[t.passes[index]];
  o->current_pass = t.passes[index];
  for (size_t i = 0; i < p.states.size(); ++i) apply_pass_state(o, p.states[i]);
  if (p.vs_null) {
    void* fn = vtable_slot(o->device, DEV_SET_VS);
    if (fn) ((int(TRT_GUEST_ABI*)(void*, void*))fn)(o->device, nullptr);
    o->vs_bound_code.clear();
  } else {
    bind_pass_shader(o, true, p);
  }
  if (p.ps_null) {
    void* fn = vtable_slot(o->device, DEV_SET_PS);
    if (fn) ((int(TRT_GUEST_ABI*)(void*, void*))fn)(o->device, nullptr);
    o->ps_bound_code.clear();
  } else {
    bind_pass_shader(o, false, p);
  }
  o->in_pass = true;
  return 0;
}

// Push current parameter values into the bound shaders' constant registers
// and re-apply pass states that read a parameter or a preshader.
int TRT_GUEST_ABI fx_CommitChanges(void* self) {
  FxObject* o = (FxObject*)self;
  if (!o->in_begin) return E_FAIL_FX;
  if (o->in_pass && o->current_pass >= 0 &&
      o->current_pass < (int)o->data.passes.size()) {
    const FxPass& p = o->data.passes[o->current_pass];
    for (size_t i = 0; i < p.states.size(); ++i)
      if (!p.states[i].param.empty() || p.states[i].preshader >= 0)
        apply_pass_state(o, p.states[i]);
  }
  upload_shader_constants(o, true, o->vs_bound_code);
  upload_shader_constants(o, false, o->ps_bound_code);
  return 0;
}
int TRT_GUEST_ABI fx_EndPass(void* self) {
  FxObject* o = (FxObject*)self;
  o->in_pass = false;
  o->current_pass = -1;
  return 0;
}
int TRT_GUEST_ABI fx_End(void* self) {
  FxObject* o = (FxObject*)self;
  o->in_pass = false;
  o->in_begin = false;
  o->current_pass = -1;
  return 0;
}
int TRT_GUEST_ABI fx_GetDevice(void* self, void** device) {
  FxObject* o = (FxObject*)self;
  if (!device) return D3DERR_INVALIDCALL_FX;
  *device = o->device;
  com_addref(o->device);
  return 0;
}
int TRT_GUEST_ABI fx_OnLostDevice(void* self) {
  FxObject* o = (FxObject*)self;
  com_release(o->vs_obj);
  com_release(o->ps_obj);
  o->vs_obj = o->ps_obj = nullptr;
  o->vs_key.clear();
  o->ps_key.clear();
  o->vs_bound_code.clear();
  o->ps_bound_code.clear();
  return 0;
}
int TRT_GUEST_ABI fx_OnResetDevice(void* self) {
  (void)self;  // pass shaders are recreated lazily by BeginPass
  return 0;
}
int TRT_GUEST_ABI fx_SetStateManager(void* self, void* manager) {
  FxObject* o = (FxObject*)self;
  com_addref(manager);
  com_release(o->state_manager);
  o->state_manager = manager;
  return 0;
}
int TRT_GUEST_ABI fx_GetStateManager(void* self, void** manager) {
  FxObject* o = (FxObject*)self;
  if (!manager) return D3DERR_INVALIDCALL_FX;
  *manager = o->state_manager;
  com_addref(o->state_manager);
  return 0;
}

void snapshot_params(FxObject* o, vector<vector<u8> >* values,
                     vector<string>* strings, vector<void*>* textures) {
  values->clear();
  strings->clear();
  textures->clear();
  for (size_t i = 0; i < o->data.params.size(); ++i) {
    FxValue& v = o->data.params[i];
    const u8* p = value_data(&o->data, &v);
    values->push_back(p ? vector<u8>(p, p + v.bytes) : vector<u8>());
    strings->push_back(*value_string(&v));
    textures->push_back(*value_texture(&v));
  }
}

int TRT_GUEST_ABI fx_BeginParameterBlock(void* self) {
  FxObject* o = (FxObject*)self;
  snapshot_params(o, &o->capture_values, &o->capture_strings,
                  &o->capture_textures);
  o->capturing = true;
  return 0;
}

const char* TRT_GUEST_ABI fx_EndParameterBlock(void* self) {
  FxObject* o = (FxObject*)self;
  if (!o->capturing) return nullptr;
  o->capturing = false;
  vector<vector<u8> > values;
  vector<string> strings;
  vector<void*> textures;
  snapshot_params(o, &values, &strings, &textures);
  FxBlock block;
  char id[48];
  snprintf(id, sizeof(id), "tiramisu-parameter-block-%u",
           (unsigned)o->blocks.size());
  block.id = id;
  for (size_t i = 0; i < values.size(); ++i) {
    if (values[i] == o->capture_values[i] &&
        strings[i] == o->capture_strings[i] &&
        textures[i] == o->capture_textures[i])
      continue;
    block.params.push_back((int)i);
    block.values.push_back(values[i]);
    block.strings.push_back(strings[i]);
    block.textures.push_back(textures[i]);
  }
  o->blocks.push_back(block);
  return o->blocks.back().id.c_str();
}

FxBlock* find_block(FxObject* o, const char* handle) {
  if (!handle) return nullptr;
  for (size_t i = 0; i < o->blocks.size(); ++i)
    if (!o->blocks[i].deleted &&
        (o->blocks[i].id.c_str() == handle || o->blocks[i].id == handle))
      return &o->blocks[i];
  return nullptr;
}

int TRT_GUEST_ABI fx_ApplyParameterBlock(void* self, const char* handle) {
  FxObject* o = (FxObject*)self;
  FxBlock* b = find_block(o, handle);
  if (!b) return D3DERR_INVALIDCALL_FX;
  for (size_t i = 0; i < b->params.size(); ++i) {
    FxValue& v = o->data.params[b->params[i]];
    u8* p = value_data(&o->data, &v);
    if (p && !b->values[i].empty())
      memcpy(p, b->values[i].data(),
             b->values[i].size() < v.bytes ? b->values[i].size() : v.bytes);
    *value_string(&v) = b->strings[i];
    *value_texture(&v) = b->textures[i];
  }
  return 0;
}
int TRT_GUEST_ABI fx_DeleteParameterBlock(void* self, const char* handle) {
  FxBlock* b = find_block((FxObject*)self, handle);
  if (!b) return D3DERR_INVALIDCALL_FX;
  b->deleted = true;
  return 0;
}

int TRT_GUEST_ABI fx_CloneEffect(void* self, void* device, void** out) {
  FxObject* o = (FxObject*)self;
  if (!out) return D3DERR_INVALIDCALL_FX;
  *out = nullptr;
  if (o->flags & FX_NOT_CLONEABLE) return E_FAIL_FX;
  FxObject* c = new FxObject();
  c->vtbl = effect_vtbl();
  c->ref = 1;
  c->data = o->data;  // shared parameters keep pointing into the pool
  c->device = device ? device : o->device;
  c->pool = o->pool;
  c->flags = o->flags;
  c->current_technique = o->current_technique;
  com_addref(c->device);
  if (c->pool) com_addref(c->pool);
  *out = c;
  return 0;
}

int TRT_GUEST_ABI fx_SetRawValue(void* self, const char* handle,
                                 const void* data, u32 offset, u32 bytes) {
  FxData* d = &((FxObject*)self)->data;
  FxValue* v = find_value(d, handle);
  if (!v || !data || offset >= v->bytes) return D3DERR_INVALIDCALL_FX;
  u8* p = value_data(d, v);
  if (!p) return D3DERR_INVALIDCALL_FX;
  const u32 room = v->bytes - offset;
  memcpy(p + offset, data, bytes < room ? bytes : room);
  return 0;
}

// ---- ID3DXEffectCompiler extras -------------------------------------------
int TRT_GUEST_ABI fxc_SetLiteral(void* self, const char* h, int literal) {
  FxValue* v = find_value(&((FxObject*)self)->data, h);
  if (!v) return D3DERR_INVALIDCALL_FX;
  v->literal = literal != 0;
  return 0;
}
int TRT_GUEST_ABI fxc_GetLiteral(void* self, const char* h, int* literal) {
  FxValue* v = find_value(&((FxObject*)self)->data, h);
  if (!v || !literal) return D3DERR_INVALIDCALL_FX;
  *literal = v->literal ? 1 : 0;
  return 0;
}
int TRT_GUEST_ABI fxc_CompileEffect(void* self, u32 flags, void** effect,
                                    void** errors) {
  FxObject* o = (FxObject*)self;
  (void)flags;
  if (errors) *errors = nullptr;
  if (!effect) return D3DERR_INVALIDCALL_FX;
  if (!o->data.binary.empty()) {
    // Created from .fxo: hand back the original compiled bytes.
    *effect = make_buffer((const char*)o->data.binary.data(),
                          (u32)o->data.binary.size());
    return *effect ? 0 : E_OUTOFMEMORY_FX;
  }
  // Preprocessed effect text, which our CreateEffect accepts back. It is
  // not Microsoft .fxo bytecode; producing that needs an HLSL compiler.
  *effect = make_buffer(o->data.source.c_str(), (u32)o->data.source.size());
  return *effect ? 0 : E_OUTOFMEMORY_FX;
}
int TRT_GUEST_ABI fxc_CompileShader(void* self, const char* function,
                                    const char* target, u32 flags,
                                    void** shader, void** errors,
                                    void** constant_table) {
  FxObject* o = (FxObject*)self;
  const int f = find_function(&o->data, function);
  if (f < 0) {
    if (shader) *shader = nullptr;
    set_error(errors, "d3dx9: no such function in effect\n");
    return E_FAIL_FX;
  }
  return dx_CompileShader(o->data.source.c_str(), (u32)o->data.source.size(),
                          nullptr, nullptr, o->data.functions[f].name.c_str(),
                          target, flags, shader, errors, constant_table);
}

// ---- ID3DXEffectPool ------------------------------------------------------
int TRT_GUEST_ABI pool_QI(void* self, const void* iid, void** out) {
  if (!out) return E_INVALIDARG_FX;
  *out = nullptr;
  static const u8 d[8] = {0x82, 0x13, 0xfc, 0xd2, 0xf8, 0x67, 0x79, 0x33};
  if (!iid_unknown(iid) && !guid_eq(iid, 0x9537ab04u, 0x3250, 0x412e, d))
    return E_NOINTERFACE_FX;
  ++((FxPool*)self)->ref;
  *out = self;
  return 0;
}
u32 TRT_GUEST_ABI pool_AddRef(void* self) { return ++((FxPool*)self)->ref; }
u32 TRT_GUEST_ABI pool_Release(void* self) {
  FxPool* p = (FxPool*)self;
  if (p->ref) --p->ref;
  if (p->ref) return p->ref;
  for (size_t i = 0; i < p->shared.size(); ++i) {
    com_release(p->shared[i]->texture);
    delete p->shared[i];
  }
  delete p;
  return 0;
}

void attach_pool(FxObject* o) {
  if (!o->pool) return;
  for (size_t i = 0; i < o->data.params.size(); ++i) {
    FxValue& v = o->data.params[i];
    if (!(v.flags & 1)) continue;  // D3DX_PARAMETER_SHARED
    FxShared* found = nullptr;
    for (size_t s = 0; s < o->pool->shared.size(); ++s)
      if (o->pool->shared[s]->name == v.name) found = o->pool->shared[s];
    if (!found) {
      found = new FxShared();
      found->name = v.name;
      found->data = v.data;
      found->str = v.str;
      o->pool->shared.push_back(found);
    }
    if (found->data.size() < v.data.size()) found->data.resize(v.data.size(), 0);
    v.shared = found;
  }
}

// ---- ID3DXConstantTable (CTAB) --------------------------------------------
// On-disk layout from d3dx9shader.h. Note the type info order: Class first,
// then Type. (bridge_d3dx9_io.cpp had them reversed; fixed in integration.)
struct CtabHeader {
  u32 size, creator, version, constants, constant_info, flags, target;
};
struct CtabConstantInfo {
  u32 name;
  u16 register_set, register_index, register_count, reserved;
  u32 type_info, default_value;
};
struct CtabTypeInfo {
  u16 cls, type, rows, columns, elements, struct_members;
  u32 struct_member_info;
};
struct CtabMemberInfo { u32 name, type_info; };

struct CtabConst {
  string name;
  u32 register_set = 0, register_index = 0, register_count = 0;
  u32 cls = 0, type = 0, rows = 1, cols = 1, elements = 1, members = 0;
  u32 bytes = 4;
  const void* default_value = nullptr;
  int parent = -1;
  int element_index = -1;
  bool is_member = false;
};

struct CtabObject {
  const void* vtbl;
  u32 ref;
  vector<u8> ctab;
  string creator;
  u32 version = 0, flags = 0, header_flags = 0;
  vector<CtabConst> constants;  // top level first, then members/elements
  u32 top_count = 0;
};

struct CtabDesc { const char* creator; u32 version, constants; };
struct CtabConstantDesc {
  const char* name;
  u32 register_set, register_index, register_count, cls, type, rows, columns,
      elements, struct_members, bytes;
  const void* default_value;
};

bool ctab_range(const CtabObject* o, u32 offset, u32 bytes) {
  return offset <= o->ctab.size() && bytes <= o->ctab.size() - offset;
}
string ctab_string(const CtabObject* o, u32 offset) {
  if (!offset || offset >= o->ctab.size()) return string();
  const char* p = (const char*)o->ctab.data() + offset;
  const size_t room = o->ctab.size() - offset;
  size_t n = 0;
  while (n < room && p[n]) ++n;
  return string(p, n);
}

u32 registers_for(u32 cls, u32 rows, u32 cols) {
  if (cls == PC_MATRIX_ROWS) return rows;
  if (cls == PC_MATRIX_COLUMNS) return cols;
  return 1;
}

// Members and array elements of one constant, appended after the top level.
void ctab_children(CtabObject* o, int index, u32 type_offset, int depth) {
  if (depth > 4 || !ctab_range(o, type_offset, sizeof(CtabTypeInfo))) return;
  const CtabTypeInfo* t =
      (const CtabTypeInfo*)(o->ctab.data() + type_offset);
  const CtabConst parent = o->constants[index];
  if (parent.elements > 1) {
    const u32 each_regs =
        parent.register_count >= parent.elements
            ? parent.register_count / parent.elements
            : registers_for(parent.cls, parent.rows, parent.cols);
    for (u32 e = 0; e < parent.elements; ++e) {
      CtabConst c = parent;
      c.elements = 1;
      c.register_index = parent.register_index + e * each_regs;
      c.register_count = each_regs;
      c.bytes = parent.bytes / parent.elements;
      c.parent = index;
      c.element_index = (int)e;
      if (parent.default_value)
        c.default_value = (const u8*)parent.default_value + e * c.bytes;
      o->constants.push_back(c);
    }
    return;
  }
  if (parent.cls != PC_STRUCT || !t->struct_members) return;
  u32 reg = parent.register_index;
  u32 byte_offset = 0;
  for (u32 m = 0; m < t->struct_members; ++m) {
    const u32 at = t->struct_member_info + m * (u32)sizeof(CtabMemberInfo);
    if (!ctab_range(o, at, sizeof(CtabMemberInfo))) return;
    const CtabMemberInfo* info =
        (const CtabMemberInfo*)(o->ctab.data() + at);
    if (!ctab_range(o, info->type_info, sizeof(CtabTypeInfo))) return;
    const CtabTypeInfo* mt =
        (const CtabTypeInfo*)(o->ctab.data() + info->type_info);
    CtabConst c;
    c.name = ctab_string(o, info->name);
    c.register_set = parent.register_set;
    c.register_index = reg;
    c.cls = mt->cls;
    c.type = mt->type;
    c.rows = mt->rows ? mt->rows : 1;
    c.cols = mt->columns ? mt->columns : 1;
    c.elements = mt->elements ? mt->elements : 1;
    c.members = mt->struct_members;
    c.bytes = 4u * c.elements * c.rows * c.cols;
    c.register_count =
        registers_for(c.cls, c.rows, c.cols) * c.elements;
    c.parent = index;
    c.is_member = true;
    if (parent.default_value)
      c.default_value = (const u8*)parent.default_value + byte_offset;
    reg += c.register_count;
    byte_offset += c.bytes;
    const int child = (int)o->constants.size();
    const u32 child_type = info->type_info;
    o->constants.push_back(c);
    ctab_children(o, child, child_type, depth + 1);
  }
}

CtabConst* find_constant(CtabObject* o, const char* handle) {
  if (!handle) return nullptr;
  for (size_t i = 0; i < o->constants.size(); ++i)
    if (o->constants[i].name.c_str() == handle) return &o->constants[i];
  const string name = handle;
  const size_t dot = name.find('.');
  if (dot != string::npos) {
    for (u32 i = 0; i < o->top_count; ++i) {
      if (o->constants[i].name != name.substr(0, dot)) continue;
      for (size_t m = 0; m < o->constants.size(); ++m)
        if (o->constants[m].parent == (int)i && o->constants[m].is_member &&
            o->constants[m].name == name.substr(dot + 1))
          return &o->constants[m];
    }
  }
  const size_t br = name.find('[');
  if (br != string::npos) {
    const vector<double> n = numbers_in(name.substr(br));
    const int want = n.empty() ? 0 : (int)n[0];
    for (size_t i = 0; i < o->constants.size(); ++i)
      if (o->constants[i].name == name.substr(0, br) &&
          o->constants[i].element_index == want)
        return &o->constants[i];
  }
  for (u32 i = 0; i < o->top_count; ++i)
    if (o->constants[i].name == name) return &o->constants[i];
  return nullptr;
}

int TRT_GUEST_ABI ct_QI(void* self, const void* iid, void** out) {
  if (!out) return E_INVALIDARG_FX;
  *out = nullptr;
  static const u8 buffer_d[8] = {0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02};
  static const u8 ctab43_d[8] = {0xb7, 0x62, 0x4d, 0xb1, 0x8f, 0x1b, 0x3a, 0x01};
  static const u8 ctab_old_d[8] = {0x92, 0xe3, 0x39, 0xc6, 0xdd, 0xfb, 0x35, 0x8b};
  if (!iid_unknown(iid) &&
      !guid_eq(iid, 0x8ba5fb08u, 0x5195, 0x40e2, buffer_d) &&
      !guid_eq(iid, 0xab3c758fu, 0x093e, 0x4356, ctab43_d) &&
      !guid_eq(iid, 0x9dca3190u, 0x38b9, 0x4fc3, ctab_old_d))
    return E_NOINTERFACE_FX;
  ++((CtabObject*)self)->ref;
  *out = self;
  return 0;
}
u32 TRT_GUEST_ABI ct_AddRef(void* self) { return ++((CtabObject*)self)->ref; }
u32 TRT_GUEST_ABI ct_Release(void* self) {
  CtabObject* o = (CtabObject*)self;
  if (o->ref) --o->ref;
  if (o->ref) return o->ref;
  delete o;
  return 0;
}
void* TRT_GUEST_ABI ct_GetBufferPointer(void* self) {
  return ((CtabObject*)self)->ctab.data();
}
u32 TRT_GUEST_ABI ct_GetBufferSize(void* self) {
  return (u32)((CtabObject*)self)->ctab.size();
}
int TRT_GUEST_ABI ct_GetDesc(void* self, CtabDesc* desc) {
  CtabObject* o = (CtabObject*)self;
  if (!desc) return D3DERR_INVALIDCALL_FX;
  desc->creator = o->creator.empty() ? nullptr : o->creator.c_str();
  desc->version = o->version;
  desc->constants = o->top_count;
  return 0;
}
int TRT_GUEST_ABI ct_GetConstantDesc(void* self, const char* handle,
                                     CtabConstantDesc* desc, u32* count) {
  CtabObject* o = (CtabObject*)self;
  CtabConst* c = find_constant(o, handle);
  if (!c) return D3DERR_INVALIDCALL_FX;
  if (count && *count == 0) { *count = 1; return 0; }
  if (!desc) return D3DERR_INVALIDCALL_FX;
  desc->name = c->name.c_str();
  desc->register_set = c->register_set;
  desc->register_index = c->register_index;
  desc->register_count = c->register_count;
  desc->cls = c->cls;
  desc->type = c->type;
  desc->rows = c->rows;
  desc->columns = c->cols;
  desc->elements = c->elements;
  desc->struct_members = c->members;
  desc->bytes = c->bytes;
  desc->default_value = c->default_value;
  if (count) *count = 1;
  return 0;
}
u32 TRT_GUEST_ABI ct_GetSamplerIndex(void* self, const char* handle) {
  CtabConst* c = find_constant((CtabObject*)self, handle);
  if (!c || c->register_set != RS_SAMPLER) return (u32)-1;
  return c->register_index;
}
const char* TRT_GUEST_ABI ct_GetConstant(void* self, const char* handle,
                                         u32 index) {
  CtabObject* o = (CtabObject*)self;
  if (!handle)
    return index < o->top_count ? o->constants[index].name.c_str() : nullptr;
  CtabConst* c = find_constant(o, handle);
  if (!c) return nullptr;
  const int parent = (int)(c - o->constants.data());
  u32 n = 0;
  for (size_t i = 0; i < o->constants.size(); ++i)
    if (o->constants[i].parent == parent && o->constants[i].is_member &&
        n++ == index)
      return o->constants[i].name.c_str();
  return nullptr;
}
const char* TRT_GUEST_ABI ct_GetConstantByName(void* self, const char* handle,
                                               const char* name) {
  CtabObject* o = (CtabObject*)self;
  if (!name) return nullptr;
  if (handle) {
    CtabConst* c = find_constant(o, handle);
    if (!c) return nullptr;
    const int parent = (int)(c - o->constants.data());
    for (size_t i = 0; i < o->constants.size(); ++i)
      if (o->constants[i].parent == parent && o->constants[i].is_member &&
          o->constants[i].name == name)
        return o->constants[i].name.c_str();
    return nullptr;
  }
  CtabConst* c = find_constant(o, name);
  return c ? c->name.c_str() : nullptr;
}
const char* TRT_GUEST_ABI ct_GetConstantElement(void* self, const char* handle,
                                                u32 index) {
  CtabObject* o = (CtabObject*)self;
  CtabConst* c = find_constant(o, handle);
  if (!c || index >= c->elements) return nullptr;
  if (c->elements <= 1) return c->name.c_str();
  const int parent = (int)(c - o->constants.data());
  for (size_t i = 0; i < o->constants.size(); ++i)
    if (o->constants[i].parent == parent &&
        o->constants[i].element_index == (int)index)
      return o->constants[i].name.c_str();
  return nullptr;
}

// Constant uploads: pack parameter-shaped data into 4-wide registers and
// hand it to the device's Set{Vertex,Pixel}ShaderConstant{F,I,B}.
int ct_upload(CtabObject* o, void* device, CtabConst* c,
              const vector<u32>& words) {
  if (!device || !c || c->register_set == RS_SAMPLER)
    return D3DERR_INVALIDCALL_FX;
  const bool vertex = (o->version >> 16) == 0xfffeu;
  u32 slot;
  if (c->register_set == RS_BOOL) slot = vertex ? 98 : 113;
  else if (c->register_set == RS_INT4) slot = vertex ? 96 : 111;
  else if (c->register_set == RS_FLOAT4) slot = vertex ? 94 : 109;
  else return D3DERR_INVALIDCALL_FX;
  void* fn = vtable_slot(device, slot);
  if (!fn) return D3DERR_INVALIDCALL_FX;
  const u32 regs = c->register_count ? c->register_count : 1u;
  if (c->register_set == RS_BOOL) {
    vector<int> bools(regs, 0);
    for (u32 i = 0; i < regs && i < words.size(); ++i) bools[i] = words[i] ? 1 : 0;
    return ((int(TRT_GUEST_ABI*)(void*, u32, const int*, u32))fn)(
        device, c->register_index, bools.data(), regs);
  }
  vector<u32> packed(regs * 4, 0);
  u32 reg = 0;
  for (u32 e = 0; e < c->elements; ++e) {
    const u32 base = e * c->rows * c->cols;
    if (c->cls == PC_MATRIX_ROWS) {
      for (u32 r = 0; r < c->rows && reg < regs; ++r, ++reg)
        for (u32 k = 0; k < c->cols && k < 4; ++k)
          if (base + r * c->cols + k < words.size())
            packed[reg * 4 + k] = words[base + r * c->cols + k];
    } else if (c->cls == PC_MATRIX_COLUMNS) {
      for (u32 k = 0; k < c->cols && reg < regs; ++k, ++reg)
        for (u32 r = 0; r < c->rows && r < 4; ++r)
          if (base + r * c->cols + k < words.size())
            packed[reg * 4 + r] = words[base + r * c->cols + k];
    } else if (c->cls == PC_STRUCT) {
      for (u32 i = 0; i < words.size() && i < packed.size(); ++i)
        packed[i] = words[i];
      reg = regs;
    } else {
      if (reg >= regs) break;
      for (u32 k = 0; k < c->cols && k < 4; ++k)
        if (base + k < words.size()) packed[reg * 4 + k] = words[base + k];
      ++reg;
    }
  }
  return ((int(TRT_GUEST_ABI*)(void*, u32, const void*, u32))fn)(
      device, c->register_index, packed.data(), regs);
}

vector<u32> ct_words(CtabConst* c, const vector<double>& values) {
  vector<u32> words(c->bytes / 4 ? c->bytes / 4 : 1, 0);
  for (size_t i = 0; i < values.size() && i < words.size(); ++i) {
    if (c->type == PT_FLOAT) {
      const float f = (float)values[i];
      memcpy(&words[i], &f, 4);
    } else if (c->type == PT_BOOL) {
      words[i] = values[i] != 0.0 ? 1u : 0u;
    } else {
      words[i] = (u32)(i32)values[i];
    }
  }
  return words;
}

int ct_set_scalars(void* self, void* device, const char* h,
                   const vector<double>& values) {
  CtabObject* o = (CtabObject*)self;
  CtabConst* c = find_constant(o, h);
  if (!c) return D3DERR_INVALIDCALL_FX;
  return ct_upload(o, device, c, ct_words(c, values));
}

int TRT_GUEST_ABI ct_SetValue(void* self, void* device, const char* h,
                              const void* data, u32 bytes) {
  CtabObject* o = (CtabObject*)self;
  CtabConst* c = find_constant(o, h);
  if (!c || !data) return D3DERR_INVALIDCALL_FX;
  vector<u32> words(c->bytes / 4 ? c->bytes / 4 : 1, 0);
  memcpy(words.data(), data, bytes < c->bytes ? bytes : c->bytes);
  return ct_upload(o, device, c, words);
}
int TRT_GUEST_ABI ct_SetDefaults(void* self, void* device) {
  CtabObject* o = (CtabObject*)self;
  if (!device) return D3DERR_INVALIDCALL_FX;
  for (u32 i = 0; i < o->top_count; ++i) {
    CtabConst* c = &o->constants[i];
    if (!c->default_value || c->register_set == RS_SAMPLER) continue;
    vector<u32> words(c->bytes / 4 ? c->bytes / 4 : 1, 0);
    memcpy(words.data(), c->default_value, c->bytes);
    ct_upload(o, device, c, words);
  }
  // A preshader in the CTAB would have to be evaluated to be complete;
  // defaults are applied either way, and the gap is reported, not hidden.
  return o->header_flags ? E_NOTIMPL_FX : 0;
}
int TRT_GUEST_ABI ct_SetBool(void* s, void* d, const char* h, int b) {
  return ct_set_scalars(s, d, h, vector<double>(1, b ? 1.0 : 0.0));
}
int TRT_GUEST_ABI ct_SetBoolArray(void* s, void* d, const char* h, const int* b, u32 n) {
  if (!b) return D3DERR_INVALIDCALL_FX;
  vector<double> v(n);
  for (u32 i = 0; i < n; ++i) v[i] = b[i] ? 1.0 : 0.0;
  return ct_set_scalars(s, d, h, v);
}
int TRT_GUEST_ABI ct_SetInt(void* s, void* d, const char* h, int n) {
  return ct_set_scalars(s, d, h, vector<double>(1, (double)n));
}
int TRT_GUEST_ABI ct_SetIntArray(void* s, void* d, const char* h, const int* n, u32 count) {
  if (!n) return D3DERR_INVALIDCALL_FX;
  vector<double> v(count);
  for (u32 i = 0; i < count; ++i) v[i] = (double)n[i];
  return ct_set_scalars(s, d, h, v);
}
int TRT_GUEST_ABI ct_SetFloat(void* s, void* d, const char* h, float f) {
  return ct_set_scalars(s, d, h, vector<double>(1, (double)f));
}
int TRT_GUEST_ABI ct_SetFloatArray(void* s, void* d, const char* h, const float* f, u32 n) {
  if (!f) return D3DERR_INVALIDCALL_FX;
  vector<double> v(n);
  for (u32 i = 0; i < n; ++i) v[i] = (double)f[i];
  return ct_set_scalars(s, d, h, v);
}
int ct_set_vectors(void* self, void* device, const char* h, const float* in,
                   u32 count) {
  CtabObject* o = (CtabObject*)self;
  CtabConst* c = find_constant(o, h);
  if (!c || !in) return D3DERR_INVALIDCALL_FX;
  vector<double> v(c->bytes / 4 ? c->bytes / 4 : 1, 0.0);
  for (u32 e = 0; e < count && e < c->elements; ++e)
    for (u32 k = 0; k < c->cols && k < 4; ++k)
      if (e * c->rows * c->cols + k < v.size())
        v[e * c->rows * c->cols + k] = (double)in[e * 4 + k];
  return ct_upload(o, device, c, ct_words(c, v));
}
int TRT_GUEST_ABI ct_SetVector(void* s, void* d, const char* h, const float* v) {
  return ct_set_vectors(s, d, h, v, 1);
}
int TRT_GUEST_ABI ct_SetVectorArray(void* s, void* d, const char* h, const float* v, u32 n) {
  return ct_set_vectors(s, d, h, v, n);
}
int ct_set_matrices(void* self, void* device, const char* h,
                    const float* const* in, u32 count, bool transpose) {
  CtabObject* o = (CtabObject*)self;
  CtabConst* c = find_constant(o, h);
  if (!c || !in) return D3DERR_INVALIDCALL_FX;
  vector<double> v(c->bytes / 4 ? c->bytes / 4 : 1, 0.0);
  for (u32 e = 0; e < count && e < c->elements; ++e) {
    if (!in[e]) continue;
    for (u32 r = 0; r < c->rows && r < 4; ++r)
      for (u32 k = 0; k < c->cols && k < 4; ++k) {
        const u32 at = e * c->rows * c->cols + r * c->cols + k;
        if (at < v.size())
          v[at] = (double)in[e][transpose ? k * 4 + r : r * 4 + k];
      }
  }
  return ct_upload(o, device, c, ct_words(c, v));
}
int ct_matrix_flat(void* s, void* d, const char* h, const float* m, u32 n,
                   bool tr) {
  if (!m) return D3DERR_INVALIDCALL_FX;
  vector<const float*> ptrs(n);
  for (u32 i = 0; i < n; ++i) ptrs[i] = m + i * 16;
  return ct_set_matrices(s, d, h, ptrs.data(), n, tr);
}
int TRT_GUEST_ABI ct_SetMatrix(void* s, void* d, const char* h, const float* m) {
  return ct_matrix_flat(s, d, h, m, 1, false);
}
int TRT_GUEST_ABI ct_SetMatrixArray(void* s, void* d, const char* h, const float* m, u32 n) {
  return ct_matrix_flat(s, d, h, m, n, false);
}
int TRT_GUEST_ABI ct_SetMatrixPointerArray(void* s, void* d, const char* h,
                                           const float* const* m, u32 n) {
  return ct_set_matrices(s, d, h, m, n, false);
}
int TRT_GUEST_ABI ct_SetMatrixTranspose(void* s, void* d, const char* h, const float* m) {
  return ct_matrix_flat(s, d, h, m, 1, true);
}
int TRT_GUEST_ABI ct_SetMatrixTransposeArray(void* s, void* d, const char* h,
                                             const float* m, u32 n) {
  return ct_matrix_flat(s, d, h, m, n, true);
}
int TRT_GUEST_ABI ct_SetMatrixTransposePointerArray(void* s, void* d,
                                                    const char* h,
                                                    const float* const* m,
                                                    u32 n) {
  return ct_set_matrices(s, d, h, m, n, true);
}

// ---- vtables, SDK order (d3dx9effect.h / d3dx9shader.h) ------------------
#define FX_BASE_EFFECT_SLOTS                                                    \
  (const void*)&be_GetDesc, (const void*)&be_GetParameterDesc,                  \
      (const void*)&be_GetTechniqueDesc, (const void*)&be_GetPassDesc,          \
      (const void*)&be_GetFunctionDesc, (const void*)&be_GetParameter,          \
      (const void*)&be_GetParameterByName,                                      \
      (const void*)&be_GetParameterBySemantic,                                  \
      (const void*)&be_GetParameterElement, (const void*)&be_GetTechnique,      \
      (const void*)&be_GetTechniqueByName, (const void*)&be_GetPass,            \
      (const void*)&be_GetPassByName, (const void*)&be_GetFunction,             \
      (const void*)&be_GetFunctionByName, (const void*)&be_GetAnnotation,       \
      (const void*)&be_GetAnnotationByName, (const void*)&be_SetValue,          \
      (const void*)&be_GetValue, (const void*)&be_SetBool,                      \
      (const void*)&be_GetBool, (const void*)&be_SetBoolArray,                  \
      (const void*)&be_GetBoolArray, (const void*)&be_SetInt,                   \
      (const void*)&be_GetInt, (const void*)&be_SetIntArray,                    \
      (const void*)&be_GetIntArray, (const void*)&be_SetFloat,                  \
      (const void*)&be_GetFloat, (const void*)&be_SetFloatArray,                \
      (const void*)&be_GetFloatArray, (const void*)&be_SetVector,               \
      (const void*)&be_GetVector, (const void*)&be_SetVectorArray,              \
      (const void*)&be_GetVectorArray, (const void*)&be_SetMatrix,              \
      (const void*)&be_GetMatrix, (const void*)&be_SetMatrixArray,              \
      (const void*)&be_GetMatrixArray, (const void*)&be_SetMatrixPointerArray,  \
      (const void*)&be_GetMatrixPointerArray,                                   \
      (const void*)&be_SetMatrixTranspose,                                      \
      (const void*)&be_GetMatrixTranspose,                                      \
      (const void*)&be_SetMatrixTransposeArray,                                 \
      (const void*)&be_GetMatrixTransposeArray,                                 \
      (const void*)&be_SetMatrixTransposePointerArray,                          \
      (const void*)&be_GetMatrixTransposePointerArray,                          \
      (const void*)&be_SetString, (const void*)&be_GetString,                   \
      (const void*)&be_SetTexture, (const void*)&be_GetTexture,                 \
      (const void*)&be_GetPixelShader, (const void*)&be_GetVertexShader,        \
      (const void*)&be_SetArrayRange

const void* const* effect_vtbl() {
  // ID3DXEffect, SDK version 43: 79 slots.
  static const void* vt[79] = {
      (const void*)&fx_effect_QI, (const void*)&fx_AddRef,
      (const void*)&fx_Release, FX_BASE_EFFECT_SLOTS,
      (const void*)&fx_GetPool, (const void*)&fx_SetTechnique,
      (const void*)&fx_GetCurrentTechnique,
      (const void*)&fx_ValidateTechnique,
      (const void*)&fx_FindNextValidTechnique,
      (const void*)&fx_IsParameterUsed, (const void*)&fx_Begin,
      (const void*)&fx_BeginPass, (const void*)&fx_CommitChanges,
      (const void*)&fx_EndPass, (const void*)&fx_End,
      (const void*)&fx_GetDevice, (const void*)&fx_OnLostDevice,
      (const void*)&fx_OnResetDevice, (const void*)&fx_SetStateManager,
      (const void*)&fx_GetStateManager,
      (const void*)&fx_BeginParameterBlock,
      (const void*)&fx_EndParameterBlock,
      (const void*)&fx_ApplyParameterBlock,
      (const void*)&fx_DeleteParameterBlock, (const void*)&fx_CloneEffect,
      (const void*)&fx_SetRawValue,
  };
  return vt;
}

const void* const* compiler_vtbl() {
  // ID3DXEffectCompiler: 61 slots.
  static const void* vt[61] = {
      (const void*)&fx_compiler_QI, (const void*)&fx_AddRef,
      (const void*)&fx_Release, FX_BASE_EFFECT_SLOTS,
      (const void*)&fxc_SetLiteral, (const void*)&fxc_GetLiteral,
      (const void*)&fxc_CompileEffect, (const void*)&fxc_CompileShader,
  };
  return vt;
}

const void* const* pool_vtbl() {
  static const void* vt[3] = {(const void*)&pool_QI,
                              (const void*)&pool_AddRef,
                              (const void*)&pool_Release};
  return vt;
}

const void* const* ctab_vtbl() {
  // ID3DXConstantTable: 27 slots.
  static const void* vt[27] = {
      (const void*)&ct_QI, (const void*)&ct_AddRef, (const void*)&ct_Release,
      (const void*)&ct_GetBufferPointer, (const void*)&ct_GetBufferSize,
      (const void*)&ct_GetDesc, (const void*)&ct_GetConstantDesc,
      (const void*)&ct_GetSamplerIndex, (const void*)&ct_GetConstant,
      (const void*)&ct_GetConstantByName,
      (const void*)&ct_GetConstantElement, (const void*)&ct_SetDefaults,
      (const void*)&ct_SetValue, (const void*)&ct_SetBool,
      (const void*)&ct_SetBoolArray, (const void*)&ct_SetInt,
      (const void*)&ct_SetIntArray, (const void*)&ct_SetFloat,
      (const void*)&ct_SetFloatArray, (const void*)&ct_SetVector,
      (const void*)&ct_SetVectorArray, (const void*)&ct_SetMatrix,
      (const void*)&ct_SetMatrixArray,
      (const void*)&ct_SetMatrixPointerArray,
      (const void*)&ct_SetMatrixTranspose,
      (const void*)&ct_SetMatrixTransposeArray,
      (const void*)&ct_SetMatrixTransposePointerArray,
  };
  return vt;
}

// ---- binary .fxo -----------------------------------------------------------
// Layout (Wine dlls/d3dx9_36/effect.c, mojoshader_effects.c): a tag and a
// table offset, a pool of type descriptions / strings / values addressed
// by offsets from byte 8, then parameter, technique/pass/state tables and
// the small/large object tables holding strings, texture names and shader
// bytecode. Large resources bind an object payload, a parameter reference
// or a preshader expression to one state.
struct FxoType {
  u32 cls = 0, type = 3, rows = 1, cols = 1, elements = 0;
  string name, semantic;
  vector<FxoType> members;
  u32 bytes = 4;
};

struct FxoParser {
  const u8* pool = nullptr;
  u32 pool_len = 0;
  const u8* cur = nullptr;
  const u8* end = nullptr;
  FxData* d = nullptr;
  string error;
  u32 object_count = 0;

  struct Object {
    const u8* payload = nullptr;
    u32 len = 0;
    bool defined = false;
  };
  vector<Object> objects;  // by object id; 0 is the null object

  // One slot per state record in a pass, in file order: resources name
  // states by this index, shader assignments included.
  struct Slot {
    int pass = -1;
    int state = -1;      // index into pass.states, or -1 for a shader
    int vertex = -1;     // 1 vertex shader, 0 pixel shader, -1 neither
    u32 object_id = 0;
    bool has_resource = false;
    bool resolved = false;
  };
  vector<vector<Slot> > pass_slots;  // per pass index

  // Sampler-state records inside a sampler parameter, in file order.
  struct SampRec {
    int param = -1;
    u32 elem = 0, rec = 0, op = 0, object_id = 0;
    bool has_resource = false;
    bool resolved = false;
  };
  vector<SampRec> samp_recs;

  struct Resource {
    u32 technique = 0, index = 0, element = 0, state = 0, usage = 0;
    const u8* payload = nullptr;
    u32 len = 0;
  };
  vector<Resource> resources;

  bool fail(const string& message) {
    if (error.empty()) error = "d3dx9: binary effect (.fxo): " + message + "\n";
    return false;
  }
  bool table_u32(u32* out) {
    if (end - cur < 4) return fail("table overruns the file");
    *out = rd32(cur);
    cur += 4;
    return true;
  }
  bool pool_bytes(u32 off, u32 len, const u8** out) {
    if (off > pool_len || len > pool_len - off) {
      char line[128];
      snprintf(line, sizeof(line),
               "pool offset %u+%u out of range (pool is %u bytes)", off, len,
               pool_len);
      return fail(line);
    }
    *out = pool + off;
    return true;
  }
  bool pool_string(u32 off, string* out) {
    out->clear();
    if (!off) return true;
    const u8* p = nullptr;
    if (!pool_bytes(off, 4, &p)) return false;
    const u32 len = rd32(p);
    if (!len) return true;
    if (!pool_bytes(off + 4, len, &p)) return false;
    size_t n = 0;
    while (n < len && p[n]) ++n;
    out->assign((const char*)p, n);
    return true;
  }
  bool pool_word(u32 off, u32* out) {
    const u8* p = nullptr;
    if (!pool_bytes(off, 4, &p)) return false;
    *out = rd32(p);
    return true;
  }

  bool read_type(u32 off, FxoType* out, int depth, u32* next) {
    if (depth > 8) return fail("type description nested too deep");
    const u8* p = nullptr;
    if (!pool_bytes(off, 20, &p)) return false;
    out->type = rd32(p);
    out->cls = rd32(p + 4);
    const u32 name_off = rd32(p + 8);
    const u32 semantic_off = rd32(p + 12);
    out->elements = rd32(p + 16);
    if (out->type == 17 || out->type == 18)
      return fail("fragment shader parameters are not supported");
    if (out->type > 16) return fail("unknown parameter type in .fxo");
    if (out->cls > PC_STRUCT) return fail("unknown parameter class in .fxo");
    if (out->elements > 65536) return fail("parameter array too large");
    if (!pool_string(name_off, &out->name) ||
        !pool_string(semantic_off, &out->semantic))
      return false;
    u32 at = off + 20;
    const u32 count = out->elements ? out->elements : 1;
    if (out->cls == PC_STRUCT) {
      u32 members = 0;
      if (!pool_word(at, &members)) return false;
      at += 4;
      if (members > 256) return fail("struct has too many members");
      u32 bytes = 0;
      for (u32 i = 0; i < members; ++i) {
        FxoType member;
        if (!read_type(at, &member, depth + 1, &at)) return false;
        bytes += member.bytes;
        out->members.push_back(member);
      }
      out->rows = out->cols = 1;
      out->bytes = bytes * count;
    } else if (out->cls == PC_OBJECT) {
      out->rows = out->cols = 1;
      out->bytes = 4 * count;
    } else {
      u32 first = 0, second = 0;
      if (!pool_word(at, &first) || !pool_word(at + 4, &second))
        return false;
      at += 8;
      // Scalar/vector: columns then rows. Matrix: rows then columns.
      if (out->cls == PC_MATRIX_ROWS || out->cls == PC_MATRIX_COLUMNS) {
        out->rows = first;
        out->cols = second;
      } else {
        out->cols = first;
        out->rows = second;
      }
      if (!out->rows || out->rows > 4 || !out->cols || out->cols > 4)
        return fail("parameter dimensions out of range");
      out->bytes = out->rows * out->cols * 4 * count;
    }
    if (next) *next = at;
    return true;
  }

  string type_name(const FxoType& t, const string& struct_name) {
    static const char* base[17] = {
        "void",   "bool",      "int",       "float",     "string",
        "texture", "texture1d", "texture2d", "texture3d", "texturecube",
        "sampler", "sampler1d", "sampler2d", "sampler3d", "samplercube",
        "pixelshader", "vertexshader"};
    if (t.cls == PC_STRUCT) return struct_name;
    string name = base[t.type];
    if (t.cls == PC_VECTOR && t.cols > 1)
      name += (char)('0' + t.cols);
    if (t.cls == PC_MATRIX_ROWS || t.cls == PC_MATRIX_COLUMNS) {
      name += (char)('0' + t.rows);
      name += 'x';
      name += (char)('0' + t.cols);
    }
    return name;
  }

  // Register struct shapes so member handles resolve like the text path.
  string register_struct(const FxoType& t, const string& hint) {
    const string name = "fxo_struct_" + hint;
    for (size_t i = 0; i < d->structs.size(); ++i)
      if (d->structs[i].name == name) return name;
    FxStruct st;
    st.name = name;
    d->structs.push_back(st);
    const size_t at = d->structs.size() - 1;
    for (size_t i = 0; i < t.members.size(); ++i) {
      const FxoType& m = t.members[i];
      FxValue v;
      v.name = m.name;
      v.semantic = m.semantic;
      v.cls = m.cls;
      v.type = m.type;
      v.rows = m.rows;
      v.cols = m.cols;
      v.elements = m.elements > 1 ? m.elements : 0;
      v.bytes = m.bytes;
      v.struct_members = (u32)m.members.size();
      v.type_name = type_name(
          m, m.cls == PC_STRUCT ? register_struct(m, hint + "_" + m.name)
                                : string());
      d->structs[at].members.push_back(v);
    }
    return name;
  }

  void fill_value_shape(const FxoType& t, FxValue* v) {
    v->name = t.name;
    v->semantic = t.semantic;
    v->cls = t.cls;
    v->type = t.type;
    v->rows = t.rows;
    v->cols = t.cols;
    v->elements = t.elements > 1 ? t.elements : 0;
    v->bytes = t.bytes;
    v->struct_members = (u32)t.members.size();
    v->type_name = type_name(
        t, t.cls == PC_STRUCT ? register_struct(t, t.name) : string());
  }

  // Sampler state records at a pool offset: a count, then records of
  // {operation, index, type offset, value offset}. Texture records are
  // reported through samp_recs (parameter) or the returned object id
  // (inline pass sampler); other records become D3DSAMP pairs.
  bool read_sampler_states(u32 value_off, u32 elements, int param,
                           vector<vector<std::pair<u32, u32> > >* per_elem,
                           vector<u32>* texture_ids) {
    u32 at = value_off;
    for (u32 e = 0; e < elements; ++e) {
      u32 count = 0;
      if (!pool_word(at, &count)) return false;
      at += 4;
      if (count > 64) return fail("sampler state block too large");
      vector<std::pair<u32, u32> > states;
      u32 texture_id = 0;
      for (u32 i = 0; i < count; ++i) {
        u32 op = 0, index = 0, type_off = 0, val_off = 0;
        if (!pool_word(at, &op) || !pool_word(at + 4, &index) ||
            !pool_word(at + 8, &type_off) || !pool_word(at + 12, &val_off))
          return false;
        at += 16;
        (void)index;
        FxoType t;
        if (!read_type(type_off, &t, 0, nullptr)) return false;
        u32 word = 0;
        if (!pool_word(val_off, &word)) return false;
        if (op == 164) {  // Texture
          texture_id = word;
          if (param >= 0) {
            SampRec rec;
            rec.param = param;
            rec.elem = e;
            rec.rec = i;
            rec.op = op;
            rec.object_id = word;
            samp_recs.push_back(rec);
          }
        } else if (op >= 165 && op <= 177) {
          states.push_back(std::make_pair(op - 164, word));
          if (param >= 0) {
            SampRec rec;
            rec.param = param;
            rec.elem = e;
            rec.rec = i;
            rec.op = op;
            rec.object_id = word;
            samp_recs.push_back(rec);
          }
        } else {
          char line[96];
          snprintf(line, sizeof(line),
                   "unsupported sampler state operation %u", op);
          return fail(line);
        }
      }
      per_elem->push_back(states);
      texture_ids->push_back(texture_id);
    }
    return true;
  }

  bool read_annotations(u32 count, int owner_kind, int owner_idx) {
    for (u32 i = 0; i < count; ++i) {
      u32 type_off = 0, value_off = 0;
      if (!table_u32(&type_off) || !table_u32(&value_off)) return false;
      FxoType t;
      if (!read_type(type_off, &t, 0, nullptr)) return false;
      FxValue v;
      fill_value_shape(t, &v);
      v.owner_kind = owner_kind;
      v.owner_idx = owner_idx;
      v.flags = 4;  // D3DX_PARAMETER_ANNOTATION
      const u8* p = nullptr;
      if (!pool_bytes(value_off, t.bytes, &p)) return false;
      v.data.assign(p, p + t.bytes);
      if (v.data.size() < 4) v.data.resize(4, 0);
      d->annotations.push_back(v);
    }
    return true;
  }

  bool validate_shader(const vector<u32>& code, int vertex,
                       const string& what) {
    if (code.size() < 2) return fail(what + " shader bytecode is truncated");
    const u32 version = code[0] >> 16;
    if (version != 0xfffeu && version != 0xffffu)
      return fail(what + " shader bytecode has no D3D9 version token");
    if (vertex == 1 && version != 0xfffeu)
      return fail(what + " holds pixel shader bytecode in a vertex slot");
    if (vertex == 0 && version != 0xffffu)
      return fail(what + " holds vertex shader bytecode in a pixel slot");
    if (code.back() != 0x0000ffffu)
      return fail(what + " shader bytecode has no END token");
    FxPreshader ps;
    string err;
    if (find_shader_preshader(code, &ps, &err) < 0)
      return fail(what + " shader preshader: " + err);
    // A CTAB comment that does not parse is malformed, not absent.
    size_t i = 1;
    while (i < code.size() && (code[i] & 0xffffu) == 0xfffeu) {
      const u32 len = code[i] >> 16;
      if (i + 1 + len > code.size()) break;
      if (len >= 1 && code[i + 1] == 0x42415443u) {
        vector<CtabInfo> infos;
        if (!parse_shader_ctab(code, &infos))
          return fail(what + " shader CTAB does not parse");
        break;
      }
      i += 1 + len;
    }
    return true;
  }

  bool object_payload(u32 id, const u8** payload, u32* len) {
    *payload = nullptr;
    *len = 0;
    if (!id) return true;
    if (id >= objects.size() || !objects[id].defined) {
      char line[96];
      snprintf(line, sizeof(line), "reference to undefined object %u", id);
      return fail(line);
    }
    *payload = objects[id].payload;
    *len = objects[id].len;
    return true;
  }

  string payload_string(const u8* payload, u32 len) {
    size_t n = 0;
    while (n < len && payload[n]) ++n;
    return string((const char*)payload, n);
  }

  bool assign_shader_code(vector<u32>* out, const u8* payload, u32 len,
                          int vertex, const string& what) {
    out->clear();
    if (!len) return true;  // empty shader object: NULL shader
    if (len % 4) return fail(what + " shader bytecode is not dword aligned");
    out->resize(len / 4);
    memcpy(out->data(), payload, len);
    return validate_shader(*out, vertex, what);
  }

  // A texture named by payload: a parameter reference when the name is a
  // parameter, otherwise the default file name (stored, never loaded).
  void assign_texture_name(FxValue* v, u32 elem, const string& name) {
    if (find_value(d, name.c_str())) {
      if (elem >= v->texture_refs_elem.size())
        v->texture_refs_elem.resize(elem + 1);
      v->texture_refs_elem[elem] = name;
      if (!elem) v->texture_ref = name;
    } else if (!elem) {
      v->texture_name = name;
    }
  }

  bool parse_parameters(u32 count) {
    for (u32 i = 0; i < count; ++i) {
      u32 type_off = 0, value_off = 0, flags = 0, annotations = 0;
      if (!table_u32(&type_off) || !table_u32(&value_off) ||
          !table_u32(&flags) || !table_u32(&annotations))
        return false;
      FxoType t;
      if (!read_type(type_off, &t, 0, nullptr)) return false;
      FxValue v;
      fill_value_shape(t, &v);
      v.flags = flags & 7;
      v.literal = (flags & 2) != 0;
      const u32 elements = t.elements ? t.elements : 1;
      if (t.cls == PC_OBJECT && t.type >= PT_SAMPLER &&
          t.type <= PT_SAMPLERCUBE) {
        vector<u32> texture_ids;
        if (!read_sampler_states(value_off, elements, (int)i,
                                 &v.sampler_states_elem, &texture_ids))
          return false;
        if (!v.sampler_states_elem.empty())
          v.sampler_states = v.sampler_states_elem[0];
        v.data.assign(v.bytes < 4 ? 4 : v.bytes, 0);
        // Texture object ids ride in the data words until resolution.
        for (u32 e = 0; e < elements && e < texture_ids.size(); ++e)
          memcpy(v.data.data() + e * 4, &texture_ids[e], 4);
      } else {
        const u8* p = nullptr;
        if (!pool_bytes(value_off, t.bytes, &p)) return false;
        v.data.assign(p, p + t.bytes);
        if (v.data.size() < 4) v.data.resize(4, 0);
      }
      d->params.push_back(v);
      if (!read_annotations(annotations, 0, (int)i)) return false;
    }
    return true;
  }

  // Decode one pass state record into the pass (shader assignments become
  // slots only; their bytecode resolves with the object tables).
  bool decode_state(u32 op, u32 index, const FxoType& t, u32 value_off,
                    FxPass* pass, int pass_idx, u32 slot_idx) {
    static const u32 render_ids[103] = {
        7, 8, 9, 14, 15, 16, 19, 20, 22, 23, 24, 25, 26, 27, 28, 29, 34, 35,
        36, 37, 38, 48, 52, 53, 54, 55, 56, 57, 58, 59, 60, 128, 129, 130,
        131, 132, 133, 134, 135, 136, 137, 139, 140, 141, 142, 143, 145, 146,
        147, 148, 151, 152, 154, 155, 156, 157, 158, 159, 160, 161, 162, 163,
        165, 166, 167, 168, 170, 171, 172, 173, 174, 175, 176, 178, 179, 180,
        181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193, 194,
        195, 198, 199, 200, 201, 202, 203, 204, 205, 206, 207, 208, 209};
    static const u32 tss_ids[18] = {1, 26, 2, 3, 4, 27, 5, 6, 28,
                                    7, 8, 9, 10, 11, 22, 23, 24, 32};
    Slot slot;
    slot.pass = pass_idx;
    if (op > 178) {
      char line[96];
      snprintf(line, sizeof(line), "unsupported pass state operation %u",
               op);
      return fail(line);
    }
    const bool is_object = t.cls == PC_OBJECT;
    const bool is_sampler = is_object && t.type >= PT_SAMPLER &&
                            t.type <= PT_SAMPLERCUBE;
    vector<u32> words;
    vector<float> floats;
    u32 object_id = 0;
    if (is_sampler) {
      // Inline sampler_state block; resolved below with the state.
    } else if (is_object) {
      if (!pool_word(value_off, &object_id)) return false;
    } else {
      const u8* p = nullptr;
      if (!pool_bytes(value_off, t.bytes, &p)) return false;
      words.resize(t.bytes / 4);
      if (!words.empty()) memcpy(words.data(), p, t.bytes);
      floats.resize(words.size());
      for (size_t i = 0; i < words.size(); ++i) {
        if (t.type == PT_FLOAT) {
          float f;
          memcpy(&f, &words[i], 4);
          floats[i] = f;
        } else {
          floats[i] = (float)(i32)words[i];
        }
      }
    }
    const auto scalar_word = [&]() -> u32 {
      if (words.empty()) return 0;
      if (floats.size() >= 3 && t.type == PT_FLOAT) {
        // A float4 colour state packs to an ARGB dword.
        const auto channel = [](float f) -> u32 {
          if (!(f > 0.0f)) return 0;
          if (f >= 1.0f) return 255;
          return (u32)(f * 255.0f + 0.5f);
        };
        const u32 a = floats.size() >= 4 ? channel(floats[3]) : 255;
        return (a << 24) | (channel(floats[0]) << 16) |
               (channel(floats[1]) << 8) | channel(floats[2]);
      }
      return words[0];
    };

    FxState st;
    char raw[160];
    if (op == 146 || op == 147) {
      slot.vertex = op == 146 ? 1 : 0;
      slot.object_id = object_id;
      snprintf(raw, sizeof(raw), "%sShader = <object %u>",
               slot.vertex ? "Vertex" : "Pixel", object_id);
      pass->raw.push_back(raw);
      pass_slots[pass_idx].push_back(slot);
      (void)slot_idx;
      return true;
    }
    if (op <= 102) {
      st.kind = 0;
      st.a = render_ids[op];
      st.value = scalar_word();
    } else if (op <= 120) {
      st.kind = 4;
      st.a = index;
      st.b = tss_ids[op - 103];
      st.value = scalar_word();
    } else if (op == 121) {
      st.kind = 10;
      st.vec = floats.empty() ? vector<float>(1, 0.0f) : floats;
    } else if (op == 122) {
      st.kind = 9;
      st.value = scalar_word();
    } else if (op <= 126) {
      st.kind = 5;
      st.a = op == 123 ? 3 : op == 124 ? 2 : op == 125 ? 256 + index
                                                        : 16 + index;
      st.vec = floats;
    } else if (op <= 131) {
      st.kind = 6;
      st.a = op - 127;
      st.vec = floats;
    } else if (op <= 144) {
      st.kind = 7;
      st.a = index;
      st.b = op - 132;
      st.value = scalar_word();
      st.vec = floats;
    } else if (op == 145) {
      st.kind = 8;
      st.a = index;
      st.value = scalar_word();
    } else if (op <= 163) {
      static const u32 kinds[16] = {0, 1, 2, 0, 0, 0, 0, 0,
                                    3, 4, 5, 3, 3, 3, 3, 3};
      st.kind = 11;
      st.a = kinds[op - 148];
      st.b = index;
      const u32 regs = t.cls == PC_MATRIX_ROWS ||
                               t.cls == PC_MATRIX_COLUMNS
                           ? t.rows * (t.elements ? t.elements : 1)
                           : (t.elements ? t.elements : 1);
      st.value = regs;
      st.vec.assign((size_t)regs * 4, 0.0f);
      if (t.cls == PC_MATRIX_ROWS || t.cls == PC_MATRIX_COLUMNS) {
        for (u32 r = 0; r < t.rows && r < regs; ++r)
          for (u32 k = 0; k < t.cols && k < 4; ++k) {
            const u32 reg = t.cls == PC_MATRIX_ROWS ? r : k;
            const u32 comp = t.cls == PC_MATRIX_ROWS ? k : r;
            if (reg < regs && r * t.cols + k < floats.size())
              st.vec[reg * 4 + comp] = floats[r * t.cols + k];
          }
      } else {
        for (size_t i = 0; i < floats.size() && i < st.vec.size(); ++i)
          st.vec[i] = floats[i];
      }
    } else if (op == 164) {
      st.kind = 2;
      st.a = index;
      st.value = object_id;
    } else if (op <= 177) {
      st.kind = 1;
      st.a = index;
      st.b = op - 164;
      st.value = scalar_word();
    } else {  // 178: Sampler[stage] assignment
      st.kind = 3;
      st.a = index;
      if (is_sampler) {
        vector<vector<std::pair<u32, u32> > > per_elem;
        vector<u32> texture_ids;
        if (!read_sampler_states(value_off, 1, -1, &per_elem, &texture_ids))
          return false;
        st.samp_states = per_elem.empty()
                             ? vector<std::pair<u32, u32> >()
                             : per_elem[0];
        st.value = texture_ids.empty() ? 0 : texture_ids[0];
        // Sentinel: an inline block, not a NULL sampler assignment. The
        // texture object id resolves into text/param below.
        st.text = "\x01inline";
      } else {
        st.value = object_id;
      }
    }
    slot.state = (int)pass->states.size();
    slot.object_id = (st.kind == 2 || st.kind == 3) ? st.value : 0;
    pass->states.push_back(st);
    pass_slots[pass_idx].push_back(slot);
    snprintf(raw, sizeof(raw), "state op %u[%u] = %u", op, index, st.value);
    pass->raw.push_back(raw);
    (void)slot_idx;
    return true;
  }

  bool parse_techniques(u32 count) {
    for (u32 ti = 0; ti < count; ++ti) {
      u32 name_off = 0, annotations = 0, passes = 0;
      if (!table_u32(&name_off) || !table_u32(&annotations) ||
          !table_u32(&passes))
        return false;
      FxTechnique technique;
      if (!pool_string(name_off, &technique.name)) return false;
      d->techniques.push_back(technique);
      if (!read_annotations(annotations, 1, (int)ti)) return false;
      if (passes > 4096) return fail("technique has too many passes");
      for (u32 pi = 0; pi < passes; ++pi) {
        u32 pass_name = 0, pass_annotations = 0, states = 0;
        if (!table_u32(&pass_name) || !table_u32(&pass_annotations) ||
            !table_u32(&states))
          return false;
        FxPass pass;
        pass.technique = (int)ti;
        if (!pool_string(pass_name, &pass.name)) return false;
        const int pass_idx = (int)d->passes.size();
        d->passes.push_back(pass);
        pass_slots.push_back(vector<Slot>());
        d->techniques[ti].passes.push_back(pass_idx);
        if (!read_annotations(pass_annotations, 2, pass_idx)) return false;
        if (states > 65536) return fail("pass has too many states");
        for (u32 si = 0; si < states; ++si) {
          u32 op = 0, index = 0, type_off = 0, value_off = 0;
          if (!table_u32(&op) || !table_u32(&index) ||
              !table_u32(&type_off) || !table_u32(&value_off))
            return false;
          FxoType t;
          if (!read_type(type_off, &t, 0, nullptr)) return false;
          if (!decode_state(op, index, t, value_off, &d->passes[pass_idx],
                            pass_idx, si))
            return false;
        }
      }
    }
    return true;
  }

  bool parse_objects() {
    u32 small = 0, large = 0;
    if (!table_u32(&small) || !table_u32(&large)) return false;
    if (small > 65536 || large > 65536)
      return fail("object table too large");
    for (u32 i = 0; i < small; ++i) {
      u32 id = 0, len = 0;
      if (!table_u32(&id) || !table_u32(&len)) return false;
      const u32 padded = (len + 3) & ~3u;
      if ((u32)(end - cur) < padded)
        return fail("small object overruns the file");
      if (!id || id >= objects.size())
        return fail("small object id out of range");
      if (objects[id].defined) return fail("duplicate object definition");
      objects[id].payload = cur;
      objects[id].len = len;
      objects[id].defined = true;
      cur += padded;
    }
    for (u32 i = 0; i < large; ++i) {
      Resource r;
      if (!table_u32(&r.technique) || !table_u32(&r.index) ||
          !table_u32(&r.element) || !table_u32(&r.state) ||
          !table_u32(&r.usage))
        return false;
      u32 len = 0;
      if (!table_u32(&len)) return false;
      const u32 padded = (len + 3) & ~3u;
      if ((u32)(end - cur) < padded)
        return fail("large object overruns the file");
      r.payload = cur;
      r.len = len;
      cur += padded;
      resources.push_back(r);
    }
    return true;
  }

  // Bind one resource payload to its target state.
  bool apply_resource(const Resource& r) {
    if (r.usage > 2) {
      char line[96];
      snprintf(line, sizeof(line), "unsupported object usage %u", r.usage);
      return fail(line);
    }
    if (r.technique == 0xffffffffu) {
      // A parameter's sampler state, or the parameter object itself.
      if (r.index >= d->params.size())
        return fail("resource names a parameter that does not exist");
      FxValue* v = &d->params[r.index];
      SampRec* rec = nullptr;
      for (size_t i = 0; i < samp_recs.size(); ++i)
        if (samp_recs[i].param == (int)r.index &&
            samp_recs[i].elem == r.element && samp_recs[i].rec == r.state)
          rec = &samp_recs[i];
      if (rec) {
        if (rec->has_resource) return fail("duplicate resource for a state");
        rec->has_resource = true;
        rec->resolved = true;
        if (rec->object_id && rec->object_id < objects.size() &&
            !objects[rec->object_id].defined) {
          objects[rec->object_id].payload = r.payload;
          objects[rec->object_id].len = r.len;
          objects[rec->object_id].defined = true;
        }
        if (r.usage == 2)
          return fail("preshader expression on a sampler state");
        const string name = payload_string(r.payload, r.len);
        if (rec->op == 164) {
          if (r.usage == 1 && !find_value(d, name.c_str()))
            return fail("sampler texture references unknown parameter '" +
                        name + "'");
          assign_texture_name(v, r.element, name);
        } else if (r.usage == 1) {
          // A sampler state taken from a parameter: resolve it now to the
          // parameter's current word is wrong (it can change), so this is
          // recorded as a pass-style state instead -- not representable in
          // the sampler block. Honest failure.
          return fail("sampler state from a parameter is not supported");
        }
        return true;
      }
      // The parameter object itself (shader bytecode, texture/string name).
      if (v->cls != PC_OBJECT)
        return fail("resource targets a non-object parameter");
      if (r.usage == 2) return fail("preshader expression on a parameter");
      const string name = payload_string(r.payload, r.len);
      if (v->type == PT_PIXELSHADER || v->type == PT_VERTEXSHADER) {
        if (r.usage != 0) return fail("shader parameter from a reference");
        return assign_shader_code(&v->shader_code, r.payload, r.len,
                                  v->type == PT_VERTEXSHADER ? 1 : 0,
                                  "parameter '" + v->name + "'");
      }
      if (r.usage == 1 && !find_value(d, name.c_str()))
        return fail("parameter references unknown parameter '" + name + "'");
      if (v->type == PT_STRING) {
        v->str = name;
      } else {
        assign_texture_name(v, r.element, name);
      }
      return true;
    }
    if (r.technique >= d->techniques.size())
      return fail("resource names a technique that does not exist");
    const FxTechnique& technique = d->techniques[r.technique];
    if (r.index >= technique.passes.size())
      return fail("resource names a pass that does not exist");
    const int pass_idx = technique.passes[r.index];
    FxPass& pass = d->passes[pass_idx];
    if (r.state >= pass_slots[pass_idx].size())
      return fail("resource names a state that does not exist");
    Slot& slot = pass_slots[pass_idx][r.state];
    if (slot.has_resource) return fail("duplicate resource for a state");
    slot.has_resource = true;
    slot.resolved = true;
    if (slot.object_id && slot.object_id < objects.size() &&
        !objects[slot.object_id].defined) {
      objects[slot.object_id].payload = r.payload;
      objects[slot.object_id].len = r.len;
      objects[slot.object_id].defined = true;
    }
    if (slot.vertex >= 0) {
      vector<u32>* code = slot.vertex ? &pass.vs_code : &pass.ps_code;
      string* param = slot.vertex ? &pass.vs_param : &pass.ps_param;
      if (r.usage == 0)
        return assign_shader_code(code, r.payload, r.len, slot.vertex,
                                  "pass '" + pass.name + "'");
      if (r.usage == 1) {
        const string name = payload_string(r.payload, r.len);
        if (!find_value(d, name.c_str()))
          return fail("shader references unknown parameter '" + name + "'");
        *param = name;
        return true;
      }
      return fail("preshader expression on a shader assignment");
    }
    FxState& st = pass.states[slot.state];
    if (r.usage == 2) {
      if (r.len < 4) return fail("preshader resource is truncated");
      const u32 name_len = rd32(r.payload);
      if (name_len > r.len || r.len - name_len < 4)
        return fail("preshader resource name overruns the payload");
      const string name =
          payload_string(r.payload + 4, name_len < r.len - 4
                                           ? name_len
                                           : r.len - 4);
      if (!name.empty() && (st.kind == 2 || st.kind == 3))
        return fail("array-selector preshader on an object state");
      const u8* blob = r.payload + 4 + name_len;
      const u32 blob_len = r.len - 4 - name_len;
      if (blob_len % 4) return fail("preshader blob is not dword aligned");
      FxPreshader ps;
      string err;
      if (!parse_preshader_blob((const u32*)blob, blob_len / 4, &ps, &err))
        return fail("pass state preshader: " + err);
      st.preshader = (int)d->preshaders.size();
      d->preshaders.push_back(ps);
      return true;
    }
    const string name = payload_string(r.payload, r.len);
    if (r.usage == 1) {
      if (!find_value(d, name.c_str()))
        return fail("state references unknown parameter '" + name + "'");
      FxValue* named = find_value(d, name.c_str());
      if (st.kind == 3 && !st.text.empty() && named &&
          !(named->type >= PT_SAMPLER && named->type <= PT_SAMPLERCUBE)) {
        // Inline sampler block whose Texture names a parameter.
        st.text = name;
      } else {
        st.param = name;
        if (st.kind == 3) st.text.clear();
      }
      return true;
    }
    // Usage 0: the payload is the object itself.
    if (st.kind == 2 || st.kind == 3) {
      if (find_value(d, name.c_str()))
        st.param = name;
      else
        st.text = name;
      return true;
    }
    return fail("object payload on a non-object pass state");
  }

  // Resolve every object-id reference that no resource claimed.
  bool resolve_objects() {
    for (size_t i = 0; i < resources.size(); ++i)
      if (!apply_resource(resources[i])) return false;
    // Parameters and annotations.
    for (size_t i = 0; i < d->params.size(); ++i) {
      FxValue& v = d->params[i];
      if (v.cls != PC_OBJECT) continue;
      const u32 elements = v.elements ? v.elements : 1;
      for (u32 e = 0; e < elements; ++e) {
        u32 id = 0;
        if (v.data.size() >= (e + 1) * 4)
          memcpy(&id, v.data.data() + e * 4, 4);
        if (!id) continue;
        const u8* payload = nullptr;
        u32 len = 0;
        if (!object_payload(id, &payload, &len)) return false;
        if (v.type == PT_PIXELSHADER || v.type == PT_VERTEXSHADER) {
          if (!e && !assign_shader_code(&v.shader_code, payload, len,
                                        v.type == PT_VERTEXSHADER ? 1 : 0,
                                        "parameter '" + v.name + "'"))
            return false;
        } else if (v.type == PT_STRING) {
          if (!e) v.str = payload_string(payload, len);
        } else if (v.type >= PT_SAMPLER && v.type <= PT_SAMPLERCUBE) {
          // The sampler's Texture object for this element, unless a
          // resource already named it.
          bool claimed = false;
          for (size_t s = 0; s < samp_recs.size(); ++s)
            if (samp_recs[s].param == (int)i && samp_recs[s].elem == e &&
                samp_recs[s].op == 164 && samp_recs[s].resolved)
              claimed = true;
          if (!claimed)
            assign_texture_name(&v, e, payload_string(payload, len));
        } else {
          assign_texture_name(&v, e, payload_string(payload, len));
        }
      }
    }
    for (size_t i = 0; i < d->annotations.size(); ++i) {
      FxValue& v = d->annotations[i];
      if (v.type != PT_STRING || v.data.size() < 4) continue;
      u32 id = 0;
      memcpy(&id, v.data.data(), 4);
      if (!id) continue;
      const u8* payload = nullptr;
      u32 len = 0;
      if (!object_payload(id, &payload, &len)) return false;
      v.str = payload_string(payload, len);
    }
    // Pass states and shader assignments.
    for (size_t pi = 0; pi < d->passes.size(); ++pi) {
      FxPass& pass = d->passes[pi];
      for (size_t si = 0; si < pass_slots[pi].size(); ++si) {
        Slot& slot = pass_slots[pi][si];
        if (slot.resolved) continue;
        const u8* payload = nullptr;
        u32 len = 0;
        if (!object_payload(slot.object_id, &payload, &len)) return false;
        if (slot.vertex >= 0) {
          vector<u32>* code = slot.vertex ? &pass.vs_code : &pass.ps_code;
          bool* null_flag = slot.vertex ? &pass.vs_null : &pass.ps_null;
          if (!slot.object_id || !len) {
            *null_flag = true;
          } else if (!assign_shader_code(code, payload, len, slot.vertex,
                                         "pass '" + pass.name + "'")) {
            return false;
          }
          continue;
        }
        FxState& st = pass.states[slot.state];
        if (st.kind == 2 || st.kind == 3) {
          const bool inline_sampler =
              st.kind == 3 && st.text == "\x01inline";
          if (!slot.object_id || !len) {
            if (inline_sampler) st.text.clear();
            // st.value stays 0: a NULL texture/sampler assignment.
          } else {
            const string name = payload_string(payload, len);
            if (inline_sampler) {
              st.text = name;
            } else if (find_value(d, name.c_str())) {
              st.param = name;
            } else {
              st.text = name;
            }
          }
        }
        // Numeric states carry their value inline; nothing to resolve.
      }
    }
    return true;
  }
};

bool parse_binary_effect(const u8* data, u32 len, FxData* d, string* error) {
  const u8* original = data;
  const u32 original_len = len;
  if (len < 8) {
    *error = "d3dx9: binary effect (.fxo) is truncated\n";
    return false;
  }
  u32 token = rd32(data);
  if (token == 0xbcf00bcfu) {  // XNA 4 wrapper around a plain .fxo
    const u32 inner = rd32(data + 4);
    if (inner < 8 || inner > len || len - inner < 8) {
      *error = "d3dx9: binary effect (.fxo) XNA wrapper is malformed\n";
      return false;
    }
    data += inner;
    len -= inner;
    token = rd32(data);
  }
  if (token != 0xfeff0901u) {
    char line[128];
    snprintf(line, sizeof(line),
             "d3dx9: unsupported binary effect version token 0x%08x "
             "(only fx_2_0 .fxo, 0xfeff0901)\n",
             token);
    *error = line;
    return false;
  }
  const u32 table_off = rd32(data + 4);
  if (table_off > len - 8) {
    *error = "d3dx9: binary effect (.fxo) table offset out of range\n";
    return false;
  }
  FxoParser parser;
  parser.pool = data + 8;
  parser.pool_len = table_off;
  parser.cur = data + 8 + table_off;
  parser.end = data + len;
  parser.d = d;
  u32 params = 0, techniques = 0, functions = 0, objects = 0;
  if (!parser.table_u32(&params) || !parser.table_u32(&techniques) ||
      !parser.table_u32(&functions) || !parser.table_u32(&objects)) {
    *error = parser.error;
    return false;
  }
  (void)functions;  // not reported: no function table is stored
  if (params > 65536 || techniques > 4096 || objects > 65536) {
    *error = "d3dx9: binary effect (.fxo) table counts out of range\n";
    return false;
  }
  parser.object_count = objects;
  parser.objects.resize(objects ? objects : 1);
  if (!parser.parse_parameters(params) ||
      !parser.parse_techniques(techniques) || !parser.parse_objects() ||
      !parser.resolve_objects()) {
    *error = parser.error;
    return false;
  }
  build_children(d);
  d->binary.assign(original, original + original_len);
  return true;
}

// ---- object creation ------------------------------------------------------
struct FxMacroIn { const char* name; const char* definition; };

// Effect text as ANSI, UTF-8 with a BOM, or UTF-16LE. Empty when the bytes
// are not text at all (a compiled .fxo).
string effect_text(const u8* data, u32 len) {
  if (len >= 2 && data[0] == 0xff && data[1] == 0xfe) {
    string out;
    for (u32 i = 2; i + 1 < len; i += 2) {
      const u16 c = (u16)(data[i] | (data[i + 1] << 8));
      out += c < 128 ? (char)c : '?';
    }
    return out;
  }
  u32 start = 0;
  if (len >= 3 && data[0] == 0xef && data[1] == 0xbb && data[2] == 0xbf) start = 3;
  u32 end = len;
  while (end > start && data[end - 1] == 0) --end;
  for (u32 i = start; i < end; ++i) {
    const u8 c = data[i];
    // NULs and other control bytes mean a compiled .fxo, not .fx source
    // (a short binary header can have only trailing NULs, so NUL alone
    // is not enough). High bytes stay: UTF-8 comments are real source.
    if ((c < 0x20 && c != '\t' && c != '\n' && c != '\r' && c != '\f' &&
         c != '\v') ||
        c == 0x7f)
      return string();
  }
  return string((const char*)data + start, end - start);
}

int create_object(const void* src, u32 len, const void* defines, void* include,
                  const char* skip_constants, u32 flags, bool compiler,
                  void* device, void* pool, void** errors, void** out) {
  FxObject* o = new FxObject();
  o->vtbl = compiler ? compiler_vtbl() : effect_vtbl();
  o->ref = 1;
  o->compiler = compiler;
  o->device = device;
  o->pool = (FxPool*)pool;
  o->flags = flags;
  if (skip_constants) {
    const string all = skip_constants;
    size_t pos = 0;
    while (pos < all.size()) {
      size_t e = all.find(';', pos);
      if (e == string::npos) e = all.size();
      const string name = trimmed(all.substr(pos, e - pos));
      if (!name.empty()) o->data.skip_constants.push_back(name);
      pos = e + 1;
    }
  }
  string error;
  const u32 token = len >= 4 ? rd32((const u8*)src) : 0;
  const bool binary = token == 0xfeff0901u || token == 0xbcf00bcfu ||
                      (token >> 16) == 0xfeffu;
  if (binary) {
    // Compiled .fxo: defines and includes do not apply.
    if (!parse_binary_effect((const u8*)src, len, &o->data, &error)) {
      trt_core_log(error.c_str());
      set_error(errors, error);
      delete o;
      return D3DXERR_INVALIDDATA_FX;
    }
  } else {
    const string raw = effect_text((const u8*)src, len);
    if (raw.empty()) {
      set_error(errors,
                "d3dx9: effect data is neither .fx source nor a binary "
                ".fxo (fx_2_0)\n");
      delete o;
      return D3DXERR_INVALIDDATA_FX;
    }
    vector<FxMacro> macros;
    if (defines) {
      const FxMacroIn* in = (const FxMacroIn*)defines;
      for (int i = 0; in[i].name && i < 256; ++i) {
        FxMacro m;
        m.name = in[i].name;
        m.value = in[i].definition ? in[i].definition : "1";
        macros.push_back(m);
      }
    }
    const string text = preprocess_fx(raw, &macros, include, 0);
    if (!parse_effect_text(text, &o->data, &error)) {
      set_error(errors, error);
      delete o;
      return E_FAIL_FX;
    }
  }
  o->current_technique = o->data.techniques.empty() ? -1 : 0;
  attach_pool(o);
  com_addref(device);
  if (o->pool) com_addref(o->pool);
  *out = o;
  return 0;
}

int create_effect(void* device, const void* src, u32 len, const void* defines,
                  void* include, const char* skip, u32 flags, void* pool,
                  void** effect, void** errors) {
  if (effect) *effect = nullptr;
  if (errors) *errors = nullptr;
  if (!device || !src) return D3DERR_INVALIDCALL_FX;
  if (!len) return E_FAIL_FX;
  if (!effect) return 0;  // native allows a null out pointer
  return create_object(src, len, defines, include, skip, flags, false, device,
                       pool, errors, effect);
}

int create_compiler(const void* src, u32 len, const void* defines, void* include,
                    u32 flags, void** compiler, void** errors) {
  if (compiler) *compiler = nullptr;
  if (errors) *errors = nullptr;
  if (!src || !compiler) return D3DERR_INVALIDCALL_FX;
  if (!len) return E_FAIL_FX;
  return create_object(src, len, defines, include, nullptr, flags, true,
                       nullptr, nullptr, errors, compiler);
}

int resource_bytes(void* module, const void* name, bool wide, u8** out, u32* len) {
  *out = nullptr;
  *len = 0;
  void* found = wide ? trt_FindResourceW(module, (const u16*)name,
                                         (const u16*)(uintptr_t)RT_RCDATA_FX)
                     : trt_FindResourceA(module, (const char*)name,
                                         (const char*)(uintptr_t)RT_RCDATA_FX);
  if (!found) return D3DXERR_INVALIDDATA_FX;
  const u32 size = trt_SizeofResource(module, found);
  void* loaded = size ? trt_LoadResource(module, found) : nullptr;
  const void* locked = loaded ? trt_LockResource(loaded) : nullptr;
  if (!locked) return D3DXERR_INVALIDDATA_FX;
  u8* copy = (u8*)malloc(size);
  if (!copy) return E_OUTOFMEMORY_FX;
  memcpy(copy, locked, size);
  *out = copy;
  *len = size;
  return 0;
}

u32 ctab_type_bytes(CtabObject* o, u32 type_offset, int depth) {
  if (depth > 4 || !ctab_range(o, type_offset, sizeof(CtabTypeInfo))) return 4;
  const CtabTypeInfo* t = (const CtabTypeInfo*)(o->ctab.data() + type_offset);
  const u32 elements = t->elements ? t->elements : 1;
  if (t->cls != PC_STRUCT || !t->struct_members)
    return 4u * elements * (t->rows ? t->rows : 1) * (t->columns ? t->columns : 1);
  u32 bytes = 0;
  for (u32 m = 0; m < t->struct_members; ++m) {
    const u32 at = t->struct_member_info + m * (u32)sizeof(CtabMemberInfo);
    if (!ctab_range(o, at, sizeof(CtabMemberInfo))) break;
    bytes += ctab_type_bytes(
        o, ((const CtabMemberInfo*)(o->ctab.data() + at))->type_info, depth + 1);
  }
  return (bytes ? bytes : 4) * elements;
}

int create_constant_table(const u32* byte_code, u32 flags, void** out) {
  if (out) *out = nullptr;
  if (!byte_code || !out) return D3DERR_INVALIDCALL_FX;
  const u32 version = byte_code[0] >> 16;
  if (version != 0xfffeu && version != 0xffffu && version != 0x7ffeu &&
      version != 0x7fffu && version != 0x4658u && version != 0x5458u)
    return 0;  // not shader bytecode: native and Wine both return no table
  const void* data = nullptr;
  u32 size = 0;
  if (dx_FindShaderComment(byte_code, 0x42415443u /* 'CTAB' */, &data, &size) != 0 ||
      !data || size < sizeof(CtabHeader))
    return D3DXERR_INVALIDDATA_FX;
  CtabObject* o = new CtabObject();
  o->vtbl = ctab_vtbl();
  o->ref = 1;
  o->flags = flags;  // D3DXCONSTTABLE_LARGEADDRESSAWARE needs no different work
  o->ctab.assign((const u8*)data, (const u8*)data + size);
  const CtabHeader* h = (const CtabHeader*)o->ctab.data();
  if (h->size != sizeof(CtabHeader) ||
      !ctab_range(o, h->constant_info,
                  h->constants * (u32)sizeof(CtabConstantInfo))) {
    delete o;
    return D3DXERR_INVALIDDATA_FX;
  }
  o->creator = ctab_string(o, h->creator);
  o->version = h->version ? h->version : byte_code[0];
  o->header_flags = h->flags;
  o->top_count = h->constants;
  vector<u32> type_offsets;
  for (u32 i = 0; i < h->constants; ++i) {
    const CtabConstantInfo* info =
        (const CtabConstantInfo*)(o->ctab.data() + h->constant_info) + i;
    if (!ctab_range(o, info->type_info, sizeof(CtabTypeInfo))) {
      delete o;
      return D3DXERR_INVALIDDATA_FX;
    }
    const CtabTypeInfo* t =
        (const CtabTypeInfo*)(o->ctab.data() + info->type_info);
    CtabConst c;
    c.name = ctab_string(o, info->name);
    c.register_set = info->register_set;
    c.register_index = info->register_index;
    c.register_count = info->register_count;
    c.cls = t->cls;
    c.type = t->type;
    c.rows = t->rows ? t->rows : 1;
    c.cols = t->columns ? t->columns : 1;
    c.elements = t->elements ? t->elements : 1;
    c.members = t->struct_members;
    c.bytes = ctab_type_bytes(o, info->type_info, 0);
    if (info->default_value && ctab_range(o, info->default_value, c.bytes))
      c.default_value = o->ctab.data() + info->default_value;
    type_offsets.push_back(info->type_info);
    o->constants.push_back(c);
  }
  for (u32 i = 0; i < o->top_count; ++i) ctab_children(o, (int)i, type_offsets[i], 0);
  *out = o;
  return 0;
}

string disassemble(FxObject* o) {
  FxData* d = &o->data;
  string out = "// Tiramisu D3DX9 effect disassembly\n";
  char line[512];
  snprintf(line, sizeof(line), "// %u parameters, %u techniques, %u functions\n\n",
           (unsigned)d->params.size(), (unsigned)d->techniques.size(),
           (unsigned)d->functions.size());
  out += line;
  for (size_t i = 0; i < d->params.size(); ++i) {
    FxValue& v = d->params[i];
    snprintf(line, sizeof(line), "%s%s %s", (v.flags & 1) ? "shared " : "",
             v.type_name.c_str(), v.name.c_str());
    out += line;
    if (v.elements) {
      snprintf(line, sizeof(line), "[%u]", v.elements);
      out += line;
    }
    if (!v.semantic.empty()) out += " : " + v.semantic;
    if (v.type == PT_STRING) out += " = \"" + *value_string(&v) + "\"";
    else if (v.cls != PC_OBJECT && v.cls != PC_STRUCT) {
      const u8* p = value_data(d, &v);
      out += " = {";
      for (u32 k = 0; p && k < v.bytes / 4 && k < 16; ++k) {
        snprintf(line, sizeof(line), "%s%g", k ? ", " : "", read_word(&v, p, k));
        out += line;
      }
      out += "}";
    }
    if (!v.texture_ref.empty()) out += "  // texture <" + v.texture_ref + ">";
    out += ";\n";
  }
  out += "\n";
  for (size_t i = 0; i < d->functions.size(); ++i)
    out += d->functions[i].return_type + " " + d->functions[i].name +
           "(...) { ... }\n";
  out += "\n";
  for (size_t t = 0; t < d->techniques.size(); ++t) {
    out += "technique " + d->techniques[t].name + "\n{\n";
    for (size_t i = 0; i < d->techniques[t].passes.size(); ++i) {
      const FxPass& p = d->passes[d->techniques[t].passes[i]];
      out += "    pass " + p.name + "\n    {\n";
      for (size_t s = 0; s < p.raw.size(); ++s) out += "        " + p.raw[s] + ";\n";
      out += "    }\n";
    }
    out += "}\n\n";
  }
  return out;
}

}  // namespace

extern "C" {

// ---- the 17 exports -------------------------------------------------------
int TRT_GUEST_ABI dx_CreateEffectPool(void** pool) {
  if (!pool) return D3DERR_INVALIDCALL_FX;
  FxPool* p = new FxPool();
  p->vtbl = pool_vtbl();
  p->ref = 1;
  *pool = p;
  return 0;
}

int TRT_GUEST_ABI dx_CreateEffectEx(void* device, const void* src, u32 len,
                                    const void* defines, void* include,
                                    const char* skip_constants, u32 flags,
                                    void* pool, void** effect, void** errors) {
  return create_effect(device, src, len, defines, include, skip_constants,
                       flags, pool, effect, errors);
}

// Pre-existing E_NOTIMPL registration, not one of this batch's 17: the
// infrastructure completes it, so the coordinator can wire it if wanted.
int TRT_GUEST_ABI dx_CreateEffect_real(void* device, const void* src, u32 len,
                                       const void* defines, void* include,
                                       u32 flags, void* pool, void** effect,
                                       void** errors) {
  return create_effect(device, src, len, defines, include, nullptr, flags,
                       pool, effect, errors);
}

int TRT_GUEST_ABI dx_CreateEffectCompiler(const char* src, u32 len,
                                          const void* defines, void* include,
                                          u32 flags, void** compiler,
                                          void** errors) {
  return create_compiler(src, len, defines, include, flags, compiler, errors);
}

int TRT_GUEST_ABI dx_CreateEffectFromFileExA(void* device, const char* file,
                                             const void* defines, void* include,
                                             const char* skip_constants,
                                             u32 flags, void* pool,
                                             void** effect, void** errors) {
  if (effect) *effect = nullptr;
  if (!device || !file) return D3DERR_INVALIDCALL_FX;
  u32 len = 0;
  u8* data = read_guest_file_utf8(file, &len);
  if (!data) return D3DXERR_INVALIDDATA_FX;
  const int hr = create_effect(device, data, len, defines, include,
                               skip_constants, flags, pool, effect, errors);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_CreateEffectFromFileExW(void* device, const u16* file,
                                             const void* defines, void* include,
                                             const char* skip_constants,
                                             u32 flags, void* pool,
                                             void** effect, void** errors) {
  if (effect) *effect = nullptr;
  if (!device || !file) return D3DERR_INVALIDCALL_FX;
  u32 len = 0;
  u8* data = read_guest_file_utf16(file, &len);
  if (!data) return D3DXERR_INVALIDDATA_FX;
  const int hr = create_effect(device, data, len, defines, include,
                               skip_constants, flags, pool, effect, errors);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_CreateEffectFromFileA(void* device, const char* file,
                                           const void* defines, void* include,
                                           u32 flags, void* pool, void** effect,
                                           void** errors) {
  return dx_CreateEffectFromFileExA(device, file, defines, include, nullptr,
                                    flags, pool, effect, errors);
}
int TRT_GUEST_ABI dx_CreateEffectFromFileW(void* device, const u16* file,
                                           const void* defines, void* include,
                                           u32 flags, void* pool, void** effect,
                                           void** errors) {
  return dx_CreateEffectFromFileExW(device, file, defines, include, nullptr,
                                    flags, pool, effect, errors);
}

int TRT_GUEST_ABI dx_CreateEffectFromResourceExA(
    void* device, void* module, const char* resource, const void* defines,
    void* include, const char* skip_constants, u32 flags, void* pool,
    void** effect, void** errors) {
  if (effect) *effect = nullptr;
  if (!device) return D3DERR_INVALIDCALL_FX;
  u8* data = nullptr;
  u32 len = 0;
  const int found = resource_bytes(module, resource, false, &data, &len);
  if (found != 0) return found;
  const int hr = create_effect(device, data, len, defines, include,
                               skip_constants, flags, pool, effect, errors);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_CreateEffectFromResourceExW(
    void* device, void* module, const u16* resource, const void* defines,
    void* include, const char* skip_constants, u32 flags, void* pool,
    void** effect, void** errors) {
  if (effect) *effect = nullptr;
  if (!device) return D3DERR_INVALIDCALL_FX;
  u8* data = nullptr;
  u32 len = 0;
  const int found = resource_bytes(module, resource, true, &data, &len);
  if (found != 0) return found;
  const int hr = create_effect(device, data, len, defines, include,
                               skip_constants, flags, pool, effect, errors);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_CreateEffectFromResourceA(void* device, void* module,
                                               const char* resource,
                                               const void* defines,
                                               void* include, u32 flags,
                                               void* pool, void** effect,
                                               void** errors) {
  return dx_CreateEffectFromResourceExA(device, module, resource, defines,
                                        include, nullptr, flags, pool, effect,
                                        errors);
}
int TRT_GUEST_ABI dx_CreateEffectFromResourceW(void* device, void* module,
                                               const u16* resource,
                                               const void* defines,
                                               void* include, u32 flags,
                                               void* pool, void** effect,
                                               void** errors) {
  return dx_CreateEffectFromResourceExW(device, module, resource, defines,
                                        include, nullptr, flags, pool, effect,
                                        errors);
}

int TRT_GUEST_ABI dx_CreateEffectCompilerFromFileA(const char* file,
                                                   const void* defines,
                                                   void* include, u32 flags,
                                                   void** compiler,
                                                   void** errors) {
  if (compiler) *compiler = nullptr;
  if (!file) return D3DERR_INVALIDCALL_FX;
  u32 len = 0;
  u8* data = read_guest_file_utf8(file, &len);
  if (!data) return D3DXERR_INVALIDDATA_FX;
  const int hr =
      create_compiler(data, len, defines, include, flags, compiler, errors);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_CreateEffectCompilerFromFileW(const u16* file,
                                                   const void* defines,
                                                   void* include, u32 flags,
                                                   void** compiler,
                                                   void** errors) {
  if (compiler) *compiler = nullptr;
  if (!file) return D3DERR_INVALIDCALL_FX;
  u32 len = 0;
  u8* data = read_guest_file_utf16(file, &len);
  if (!data) return D3DXERR_INVALIDDATA_FX;
  const int hr =
      create_compiler(data, len, defines, include, flags, compiler, errors);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_CreateEffectCompilerFromResourceA(void* module,
                                                       const char* resource,
                                                       const void* defines,
                                                       void* include,
                                                       u32 flags,
                                                       void** compiler,
                                                       void** errors) {
  if (compiler) *compiler = nullptr;
  u8* data = nullptr;
  u32 len = 0;
  const int found = resource_bytes(module, resource, false, &data, &len);
  if (found != 0) return found;
  const int hr =
      create_compiler(data, len, defines, include, flags, compiler, errors);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_CreateEffectCompilerFromResourceW(void* module,
                                                       const u16* resource,
                                                       const void* defines,
                                                       void* include,
                                                       u32 flags,
                                                       void** compiler,
                                                       void** errors) {
  if (compiler) *compiler = nullptr;
  u8* data = nullptr;
  u32 len = 0;
  const int found = resource_bytes(module, resource, true, &data, &len);
  if (found != 0) return found;
  const int hr =
      create_compiler(data, len, defines, include, flags, compiler, errors);
  free(data);
  return hr;
}

int TRT_GUEST_ABI dx_DisassembleEffect(void* effect, int enable_color_code,
                                       void** disassembly) {
  (void)enable_color_code;  // plain text either way
  if (disassembly) *disassembly = nullptr;
  if (!effect || !disassembly) return D3DERR_INVALIDCALL_FX;
  FxObject* o = (FxObject*)effect;
  if (o->vtbl != effect_vtbl() && o->vtbl != compiler_vtbl())
    return D3DXERR_INVALIDDATA_FX;
  const string text = disassemble(o);
  *disassembly = make_buffer(text.c_str(), (u32)text.size() + 1);
  return *disassembly ? 0 : E_OUTOFMEMORY_FX;
}

int TRT_GUEST_ABI dx_GetShaderConstantTableEx(const u32* byte_code, u32 flags,
                                              void** constant_table) {
  return create_constant_table(byte_code, flags, constant_table);
}

// Pre-existing E_NOTIMPL registration, not one of this batch's 17.
int TRT_GUEST_ABI dx_GetShaderConstantTable_real(const u32* byte_code,
                                                 void** constant_table) {
  return create_constant_table(byte_code, 0, constant_table);
}

}  // extern "C"

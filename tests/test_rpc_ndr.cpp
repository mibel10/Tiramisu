// tiramisu/tests/test_rpc_ndr.cpp
// rpcrt4 NDR type-format engine: hand-built MIDL type format strings and
// stub descriptors exercising scalar / string / conformant+varying array /
// unique+full pointer / struct (incl. deferred embedded pointer) /
// encapsulated+non-encapsulated union / context handle marshal ->
// unmarshal round-trips with exact wire-byte assertions where NDR pins
// them, BufferSize agreement, NdrFree, and the honest-fail opcode case
// (unsupported format raises RPC_X_BAD_STUB_DATA, never fake success).
#include "../src/trt/trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_sys_extras(void);
}

static int g_failures = 0;
static int g_checks = 0;
#define CHECK(cond, msg)                                        \
  do {                                                          \
    ++g_checks;                                                 \
    if (!(cond)) {                                              \
      ++g_failures;                                             \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);            \
    }                                                           \
  } while (0)

static void* resolve(const char* sym) {
  return trt_resolve_module(nullptr, "rpcrt4.dll", sym, 0);
}
template <typename T> static T fn(const char* sym) { return (T)resolve(sym); }

// Minimal MIDL_STUB_MESSAGE / RPC_MESSAGE / MIDL_STUB_DESC mirrors at the
// documented x64 offsets the engine uses.
struct StubDesc {
  void* rpc_interface_information;
  void* pfn_allocate;
  void* pfn_free;
  void* implicit_handle_info[2];
  const void* rundown;
  const void* generic_pairs;
  const void* expr_eval;
  const void* xmit;
  const u8* p_format_types;
  i32 f_check_bounds;
  u32 version;
  u8 tail[64];
};
struct RpcMsg {
  void* handle;
  u32 data_representation;
  u32 pad0;
  void* buffer;
  u32 buffer_length;
  u32 proc_num;
  void* transfer_syntax;
  void* rpc_interface_information;
  void* reserved;
  void* manager_epv;
  void* import_context;
  u32 rpc_flags;
  u32 pad1;
};
struct StubMsg {
  RpcMsg* rpc_msg;
  u8* buffer;
  u8* buffer_start;
  u8* buffer_end;
  u8* buffer_mark;
  u32 buffer_length;
  u32 memory_size;
  u8* memory;
  u8 is_client;
  u8 pad;
  u16 u_flags;
  u32 reuse_buffer;
  void* alloc_all_nodes;
  void* pointer_queue;
  i32 ignore_embedded;
  u32 pad2;
  u8* pointer_buffer_mark;
  u8 f_buffer_valid;
  u8 f_has_extensions;
  u8 f_has_new_corr_desc;
  u8 pad3;
  u32 f_unused;
  i32 max_count;
  u32 offset;
  u32 actual_count;
  u32 pad4;
  void* pfn_allocate;
  void* pfn_free;
  u8* stack_top;
  u8* p_presented_type;
  u8* p_transmit_type;
  void* saved_handle;
  const StubDesc* stub_desc;
  void* full_ptr_xlat;
  u32 full_ptr_ref_id;
  u32 pointer_length;
  i32* p_array_info;
  void* size_ptr_count;
  void* size_ptr_offset;
  void* size_ptr_length;
  void* p_arg_queue;
  u32 dw_dest_context;
  u32 pad5;
  void* pv_dest_context;
  void* saved_context_handles;
  i32 param_number;
  u32 pad6;
  void* p_rpc_channel_buffer;
  void* p_corr_info;
  u8* conformance_mark;
  u8* variance_mark;
  void* p_user_marshal_list;
  void* p_proc_context;
  u8 f_client_alloc_done;
  u8 f_server_alloc_done;
  u8 f_unused2;
  u8 f_unused3;
  u32 pad7;
};
static_assert(sizeof(StubMsg) == 320, "stub msg size");
static_assert(offsetof(StubMsg, max_count) == 104, "max_count offset");

typedef void (TRT_STDCALL* MarshalFn)(void*, void*, const u8*);
typedef void (TRT_STDCALL* UnmarshalFn)(void*, void**, const u8*, u8);
typedef u32 (TRT_STDCALL* BufferSizeFn)(void*, void*, const u8*);
typedef void (TRT_STDCALL* FreeFn)(void*, void*, const u8*);

static StubDesc g_desc;
static RpcMsg g_rpc;
static StubMsg g_stub;
static u8 g_wire[4096];

static void setup_marshal() {
  memset(&g_desc, 0, sizeof(g_desc));
  memset(&g_rpc, 0, sizeof(g_rpc));
  memset(&g_stub, 0, sizeof(g_stub));
  memset(g_wire, 0xaa, sizeof(g_wire));
  auto init = fn<void (TRT_STDCALL*)(void*, void*, void*, u32)>(
      "NdrClientInitializeNew");
  init(&g_stub, &g_rpc, &g_desc, 0);
  g_stub.buffer = g_wire;
  g_stub.buffer_start = g_wire;
  g_stub.buffer_end = g_wire + sizeof(g_wire);
  g_stub.buffer_length = sizeof(g_wire);
}
static void setup_unmarshal(u32 wire_len) {
  // Keep g_wire contents; fresh stub message over the same bytes.
  memset(&g_rpc, 0, sizeof(g_rpc));
  memset(&g_stub, 0, sizeof(g_stub));
  auto init = fn<void (TRT_STDCALL*)(void*, void*, void*, u32)>(
      "NdrClientInitializeNew");
  init(&g_stub, &g_rpc, &g_desc, 0);
  g_stub.buffer = g_wire;
  g_stub.buffer_start = g_wire;
  g_stub.buffer_end = g_wire + wire_len;
  g_stub.buffer_length = wire_len;
}
static u32 wire_used() { return (u32)(g_stub.buffer - g_wire); }
static bool wire_eq(const u8* expected, u32 len) {
  return wire_used() == len && memcmp(g_wire, expected, len) == 0;
}

int main() {
  trt_bridge_register_sys_extras();

  // --- exports exist ---
  const char* kExports[] = {
      "NdrAllocate", "NdrFree", "NdrPointerMarshall",
      "NdrPointerUnmarshall", "NdrPointerBufferSize", "NdrPointerFree",
      "NdrConformantStringMarshall", "NdrConformantStringUnmarshall",
      "NdrConformantArrayMarshall", "NdrConformantArrayUnmarshall",
      "NdrVaryingArrayMarshall", "NdrFixedArrayMarshall",
      "NdrStructureMarshall", "NdrStructureUnmarshall",
      "NdrEncapsulatedUnionMarshall", "NdrNonEncapsulatedUnionMarshall",
      "NdrContextHandleMarshall", "NdrContextHandleUnmarshall",
      "NdrContextHandleSize", "NdrSimpleTypeMarshall",
      "NdrClientInitializeNew", "NdrGetBuffer", "NdrFreeBuffer",
      "NdrSendReceive", "NdrOleAllocate", "RpcSsAllocate",
  };
  for (const char* s : kExports) CHECK(resolve(s) != nullptr, s);

  auto ptr_marshal = fn<MarshalFn>("NdrPointerMarshall");
  auto ptr_unmarshal = fn<UnmarshalFn>("NdrPointerUnmarshall");
  auto ptr_bufsize = fn<BufferSizeFn>("NdrPointerBufferSize");
  auto str_marshal = fn<MarshalFn>("NdrConformantStringMarshall");
  auto str_unmarshal = fn<UnmarshalFn>("NdrConformantStringUnmarshall");
  auto arr_marshal = fn<MarshalFn>("NdrConformantArrayMarshall");
  auto arr_unmarshal = fn<UnmarshalFn>("NdrConformantArrayUnmarshall");
  auto struct_marshal = fn<MarshalFn>("NdrStructureMarshall");
  auto struct_unmarshal = fn<UnmarshalFn>("NdrStructureUnmarshall");
  auto struct_bufsize = fn<BufferSizeFn>("NdrStructureBufferSize");
  auto struct_free = fn<FreeFn>("NdrStructureFree");

  // --- scalar via simple type + enum16 widening ---
  {
    setup_marshal();
    auto simple = fn<void (TRT_STDCALL*)(void*, void*, u8)>(
        "NdrSimpleTypeMarshall");
    i32 v = 0x11223344;
    simple(&g_stub, &v, 0x08);  // FC_LONG
    i16 e = -5;
    simple(&g_stub, &e, 0x0d);  // FC_ENUM16 -> wire long
    const u8 expected[] = {0x44,0x33,0x22,0x11, 0xfb,0xff,0xff,0xff};
    CHECK(wire_eq(expected, sizeof(expected)), "scalar+enum16 wire bytes");
    setup_unmarshal(sizeof(expected));
    auto simple_un = fn<void (TRT_STDCALL*)(void*, void*, u8)>(
        "NdrSimpleTypeUnmarshall");
    i32 v2 = 0; i16 e2 = 0;
    simple_un(&g_stub, &v2, 0x08);
    simple_un(&g_stub, &e2, 0x0d);
    CHECK(v2 == v && e2 == e, "scalar+enum16 round-trip");
  }

  // --- unique pointer to long: referent ID then value ---
  {
    // FC_UP, flags=FC_SIMPLE_POINTER, FC_LONG
    static const u8 fmt[] = {0x12, 0x08, 0x08};
    i32 value = 0x0badf00d;
    i32* slot = &value;
    setup_marshal();
    u32 sized = ptr_bufsize(&g_stub, &slot, fmt);
    CHECK(sized == 8, "unique ptr BufferSize == 8");
    setup_marshal();
    ptr_marshal(&g_stub, &slot, fmt);
    const u8 expected[] = {0x00,0x00,0x02,0x00, 0x0d,0xf0,0xad,0x0b};
    CHECK(wire_eq(expected, sizeof(expected)),
          "unique ptr wire: id 0x20000 + value");
    setup_unmarshal(sizeof(expected));
    i32* out = nullptr;
    ptr_unmarshal(&g_stub, (void**)&out, fmt, 1);
    CHECK(out && *out == value, "unique ptr round-trip");
    // null unique pointer
    setup_marshal();
    i32* null_slot = nullptr;
    ptr_marshal(&g_stub, &null_slot, fmt);
    const u8 null_expected[] = {0,0,0,0};
    CHECK(wire_eq(null_expected, 4), "null unique ptr wire");
    setup_unmarshal(4);
    i32* out2 = &value;
    ptr_unmarshal(&g_stub, (void**)&out2, fmt, 1);
    CHECK(out2 == nullptr, "null unique ptr round-trip");
  }

  // --- full pointer aliasing: same pointee twice, second is ID only ---
  {
    static const u8 fmt[] = {0x14, 0x08, 0x08};  // FC_FP simple long
    i32 value = 77;
    i32* slot = &value;
    setup_marshal();
    ptr_marshal(&g_stub, &slot, fmt);
    ptr_marshal(&g_stub, &slot, fmt);
    const u8 expected[] = {0x00,0x00,0x02,0x00, 77,0,0,0,
                           0x00,0x00,0x02,0x00};
    CHECK(wire_eq(expected, sizeof(expected)), "full ptr alias wire");
    setup_unmarshal(sizeof(expected));
    i32* a = nullptr; i32* b = nullptr;
    ptr_unmarshal(&g_stub, (void**)&a, fmt, 1);
    ptr_unmarshal(&g_stub, (void**)&b, fmt, 1);
    CHECK(a && a == b && *a == 77, "full ptr alias round-trip (same alloc)");
  }

  // --- conformant wide string: max, offset, actual, chars ---
  {
    static const u8 fmt[] = {0x25, 0x5c};  // FC_C_WSTRING, FC_PAD
    u16 text[] = {'H', 'i', 0};
    setup_marshal();
    str_marshal(&g_stub, text, fmt);
    const u8 expected[] = {3,0,0,0, 0,0,0,0, 3,0,0,0,
                           'H',0,'i',0,0,0};
    CHECK(wire_eq(expected, sizeof(expected)), "conformant wstring wire");
    setup_unmarshal(sizeof(expected));
    u16* out = nullptr;
    str_unmarshal(&g_stub, (void**)&out, fmt, 1);
    CHECK(out && out[0] == 'H' && out[1] == 'i' && out[2] == 0,
          "conformant wstring round-trip");
  }
  // conformant narrow string through a unique pointer (the [string] LPSTR
  // shape): ID, then string header+data deferred inline at top level.
  {
    // FC_UP flags=0, i16 offset to string fmt at +4
    static const u8 fmt[] = {0x12, 0x00, 0x02, 0x00, 0x22, 0x5c};
    char text[] = "abc";
    char* slot = text;
    setup_marshal();
    ptr_marshal(&g_stub, &slot, fmt);
    const u8 expected[] = {0x00,0x00,0x02,0x00,
                           4,0,0,0, 0,0,0,0, 4,0,0,0,
                           'a','b','c',0};
    CHECK(wire_eq(expected, sizeof(expected)), "unique ptr to cstring wire");
    setup_unmarshal(sizeof(expected));
    char* out = nullptr;
    ptr_unmarshal(&g_stub, (void**)&out, fmt, 1);
    CHECK(out && strcmp(out, "abc") == 0, "unique ptr to cstring round-trip");
  }

  // --- conformant array of longs (count via stub MaxCount) ---
  {
    // FC_CARRAY, align=3, elem_size=4, correlation desc (normal form)
    static const u8 fmt[] = {0x1b, 0x03, 0x04,0x00,
                             0x00,0x00,0x00,0x00, 0x08};
    i32 elems[] = {10, 20, 30};
    setup_marshal();
    g_stub.max_count = 3;
    arr_marshal(&g_stub, elems, fmt);
    const u8 expected[] = {3,0,0,0, 10,0,0,0, 20,0,0,0, 30,0,0,0};
    CHECK(wire_eq(expected, sizeof(expected)), "conformant array wire");
    setup_unmarshal(sizeof(expected));
    i32* out = nullptr;
    arr_unmarshal(&g_stub, (void**)&out, fmt, 1);
    CHECK(out && out[0] == 10 && out[1] == 20 && out[2] == 30 &&
              g_stub.max_count == 3,
          "conformant array round-trip");
  }
  // conformant+varying array: max, offset, actual, slice
  {
    static const u8 fmt[] = {0x1c, 0x03, 0x04,0x00,
                             0x00,0x00,0x00,0x00,
                             0x00,0x00,0x00,0x00, 0x08};
    i32 elems[] = {1, 2, 3, 4, 5};
    setup_marshal();
    g_stub.max_count = 5;
    g_stub.offset = 1;
    g_stub.actual_count = 3;
    auto var_marshal = fn<MarshalFn>("NdrVaryingArrayMarshall");
    var_marshal(&g_stub, elems, fmt);
    const u8 expected[] = {5,0,0,0, 1,0,0,0, 3,0,0,0,
                           2,0,0,0, 3,0,0,0, 4,0,0,0};
    CHECK(wire_eq(expected, sizeof(expected)), "varying array wire");
    setup_unmarshal(sizeof(expected));
    auto var_unmarshal = fn<UnmarshalFn>("NdrVaryingArrayUnmarshall");
    i32* out = nullptr;
    var_unmarshal(&g_stub, (void**)&out, fmt, 1);
    CHECK(out && out[1] == 2 && out[2] == 3 && out[3] == 4 &&
              g_stub.offset == 1 && g_stub.actual_count == 3,
          "varying array round-trip");
  }
  // fixed array
  {
    // FC_SMFARRAY, align=1, total=6, FC_SHORT
    static const u8 fmt[] = {0x1d, 0x01, 0x06,0x00, 0x06};
    i16 elems[] = {7, 8, 9};
    setup_marshal();
    fn<MarshalFn>("NdrFixedArrayMarshall")(&g_stub, elems, fmt);
    const u8 expected[] = {7,0, 8,0, 9,0};
    CHECK(wire_eq(expected, sizeof(expected)), "fixed array wire");
    setup_unmarshal(sizeof(expected));
    i16 out[3] = {};
    fn<UnmarshalFn>("NdrFixedArrayUnmarshall")(&g_stub, (void**)out, fmt, 0);
    CHECK(out[0] == 7 && out[1] == 8 && out[2] == 9,
          "fixed array round-trip");
  }

  // --- simple struct { long; short; } with alignment padding ---
  {
    // FC_STRUCT, align=3, size=8, FC_LONG, FC_SHORT, FC_END
    static const u8 fmt[] = {0x15, 0x03, 0x08,0x00, 0x08, 0x06, 0x5b};
    struct { i32 a; i16 b; i16 pad; } s = {0x11223344, -2, 0};
    setup_marshal();
    u32 sized = struct_bufsize(&g_stub, &s, fmt);
    CHECK(sized == 6, "struct BufferSize == 6 (no trailing pad)");
    setup_marshal();
    struct_marshal(&g_stub, &s, fmt);
    const u8 expected[] = {0x44,0x33,0x22,0x11, 0xfe,0xff};
    CHECK(wire_eq(expected, sizeof(expected)), "struct wire bytes");
    setup_unmarshal(sizeof(expected));
    decltype(s) out = {};
    struct_unmarshal(&g_stub, (void**)&out, fmt, 0);
    CHECK(out.a == s.a && out.b == s.b, "struct round-trip");
  }
  // bogus struct with embedded unique pointer: ID in fixed part,
  // referent deferred past the whole struct.
  {
    // FC_BOGUS_STRUCT, align=7, size=16, layout_off=0,
    // FC_LONG, FC_STRUCTPAD4, FC_UP simple long, FC_END
    static const u8 fmt[] = {0x1a, 0x07, 0x10,0x00, 0x00,0x00,
                             0x08, 0x40, 0x12, 0x08, 0x08, 0x5b};
    struct { i32 a; i32 pad; i32* p; } s;
    i32 pointee = 4242;
    s.a = 9; s.pad = 0; s.p = &pointee;
    setup_marshal();
    struct_marshal(&g_stub, &s, fmt);
    const u8 expected[] = {9,0,0,0,            // a
                           0,0,0,0,            // wire align pad to 8? no:
                           0x00,0x00,0x02,0x00,  // referent ID
                           0x92,0x10,0x00,0x00}; // deferred 4242
    // The ID is 4-aligned; after `a` (4 bytes) no pad is needed before
    // it, so the real wire is 4+4+4=12 bytes. Assert that instead.
    const u8 expected12[] = {9,0,0,0, 0x00,0x00,0x02,0x00,
                             0x92,0x10,0x00,0x00};
    (void)expected;
    CHECK(wire_eq(expected12, sizeof(expected12)),
          "struct embedded unique ptr: ID inline, referent deferred");
    setup_unmarshal(sizeof(expected12));
    decltype(s) out = {};
    struct_unmarshal(&g_stub, (void**)&out, fmt, 0);
    CHECK(out.a == 9 && out.p && *out.p == 4242,
          "struct embedded unique ptr round-trip");
    setup_unmarshal(0);
    struct_free(&g_stub, &out, fmt);
    CHECK(out.p == nullptr, "NdrStructureFree releases embedded ptr");
  }
  // conformant struct: hoisted max_count, trailing array elements
  {
    // FC_CSTRUCT, align=3, size=8, conf desc, FC_LONG,
    // FC_EMBEDDED_COMPLEX -> carray fmt, FC_END, carray...
    // member fmt offset: embedded at index 13, offset field at 15,
    // carray at index 18 => offset 3.
    static const u8 fmt[] = {
        0x17, 0x03, 0x08,0x00,              // FC_CSTRUCT align size
        0x00,0x00,0x00,0x00,                // conformance descriptor
        0x08,                               // FC_LONG member
        0x4c, 0x5c, 0x05,0x00,              // embedded complex -> +3
        0x5b,                               // FC_END
        0x5c, 0x5c,                         // pad to carray at 18
        0x1b, 0x03, 0x04,0x00,              // FC_CARRAY align elem_size
        0x00,0x00,0x00,0x00,                // conformance descriptor
        0x08};                              // FC_LONG element
    struct { i32 n; i32 elems[3]; } s = {3, {5, 6, 7}};
    setup_marshal();
    g_stub.max_count = 3;
    struct_marshal(&g_stub, &s, fmt);
    const u8 expected[] = {3,0,0,0, 3,0,0,0, 5,0,0,0, 6,0,0,0, 7,0,0,0};
    CHECK(wire_eq(expected, sizeof(expected)),
          "conformant struct hoisted max_count wire");
    setup_unmarshal(sizeof(expected));
    decltype(s) out = {};
    struct_unmarshal(&g_stub, (void**)&out, fmt, 0);
    CHECK(out.n == 3 && out.elems[0] == 5 && out.elems[2] == 7,
          "conformant struct round-trip");
  }

  // --- encapsulated union: discriminant long, arm long / arm short ---
  {
    // FC_ENCAPSULATED_UNION, switch=(increment 8<<4)|FC_LONG(8),
    // mem_size=8, selector: align 0, 2 arms
    // arm case 1 -> simple FC_LONG (0x8008), case 2 -> simple FC_SHORT
    // default 0xffff
    static const u8 fmt[] = {
        0x2a, 0x88, 0x08,0x00,
        0x02,0x00,
        0x01,0x00,0x00,0x00, 0x08,0x80,
        0x02,0x00,0x00,0x00, 0x06,0x80,
        0xff,0xff};
    struct { i32 disc; i32 pad; union { i32 l; i16 s; } u; } s = {};
    s.disc = 1; s.u.l = 0x01020304;
    setup_marshal();
    fn<MarshalFn>("NdrEncapsulatedUnionMarshall")(&g_stub, &s, fmt);
    const u8 expected[] = {1,0,0,0, 0x04,0x03,0x02,0x01};
    CHECK(wire_eq(expected, sizeof(expected)), "encap union long arm wire");
    setup_unmarshal(sizeof(expected));
    decltype(s) out = {};
    fn<UnmarshalFn>("NdrEncapsulatedUnionUnmarshall")(
        &g_stub, (void**)&out, fmt, 0);
    CHECK(out.disc == 1 && out.u.l == 0x01020304, "encap union round-trip");
    s.disc = 2; s.u.s = -9;
    setup_marshal();
    fn<MarshalFn>("NdrEncapsulatedUnionMarshall")(&g_stub, &s, fmt);
    const u8 expected2[] = {2,0,0,0, 0xf7,0xff};
    CHECK(wire_eq(expected2, sizeof(expected2)), "encap union short arm wire");
  }
  // non-encapsulated union, discriminant via constant correlation desc
  {
    // FC_NON_ENCAPSULATED_UNION, FC_LONG, const desc (0x40|1),
    // i16 offset to size+selector (from offset field at index 6 -> 8)
    static const u8 fmt[] = {
        0x2b, 0x08, 0x40,0x00,0x01,0x00, 0x02,0x00,
        0x08,0x00,              // mem size
        0x01,0x00,              // 1 arm
        0x01,0x00,0x00,0x00, 0x08,0x80,
        0xff,0xff};
    i32 value = 123456;
    setup_marshal();
    fn<MarshalFn>("NdrNonEncapsulatedUnionMarshall")(&g_stub, &value, fmt);
    const u8 expected[] = {0x40,0xe2,0x01,0x00};
    CHECK(wire_eq(expected, sizeof(expected)), "non-encap union wire");
    setup_unmarshal(sizeof(expected));
    i32 out = 0;
    fn<UnmarshalFn>("NdrNonEncapsulatedUnionUnmarshall")(
        &g_stub, (void**)&out, fmt, 0);
    CHECK(out == value, "non-encap union round-trip");
  }

  // --- context handle: 20-byte wire, stable identity round-trip ---
  {
    static const u8 fmt[] = {0x30, 0x00, 0x00, 0x00};  // FC_BIND_CONTEXT..
    void* handle = (void*)(uintptr_t)0x1234;
    setup_marshal();
    fn<MarshalFn>("NdrContextHandleMarshall")(&g_stub, &handle, fmt);
    CHECK(wire_used() == 20, "context handle wire is 20 bytes");
    u8 saved[20];
    memcpy(saved, g_wire, 20);
    void* adopted = handle;  // engine stores its record back
    setup_unmarshal(20);
    void* out = nullptr;
    fn<MarshalFn>("NdrContextHandleUnmarshall")(&g_stub, &out, fmt);
    CHECK(out != nullptr && out == adopted,
          "context handle round-trip identity");
    // Re-marshal the unmarshalled handle: same UUID bytes.
    setup_marshal();
    fn<MarshalFn>("NdrContextHandleMarshall")(&g_stub, &out, fmt);
    CHECK(wire_used() == 20 && memcmp(g_wire, saved, 20) == 0,
          "context handle re-marshal stable UUID");
    // null context handle
    void* null_handle = nullptr;
    setup_marshal();
    fn<MarshalFn>("NdrContextHandleMarshall")(&g_stub, &null_handle, fmt);
    bool all_zero = wire_used() == 20;
    for (int i = 0; i < 20; ++i) if (g_wire[i]) all_zero = false;
    CHECK(all_zero, "null context handle wire zeros");
    CHECK(fn<u32 (TRT_STDCALL*)(void*, const u8*)>(
              "NdrContextHandleSize")(&g_stub, fmt) == 20,
          "NdrContextHandleSize == 20");
  }

  // --- NdrGetBuffer / NdrAllocate / NdrFreeBuffer lifecycle ---
  {
    setup_marshal();
    auto get_buffer = fn<u8* (TRT_STDCALL*)(void*, u32, void*)>(
        "NdrGetBuffer");
    u8* buf = get_buffer(&g_stub, 256, nullptr);
    CHECK(buf && g_stub.buffer == buf && g_rpc.buffer == buf &&
              g_rpc.data_representation == 0x10,
          "NdrGetBuffer sets stub+rpc message");
    auto ndr_alloc = fn<void* (TRT_STDCALL*)(void*, u64)>("NdrAllocate");
    auto ndr_free = fn<void (TRT_STDCALL*)(void*, void*)>("NdrFree");
    void* p = ndr_alloc(&g_stub, 64);
    CHECK(p != nullptr, "NdrAllocate");
    ndr_free(&g_stub, p);
    fn<void (TRT_STDCALL*)(void*)>("NdrFreeBuffer")(&g_stub);
    CHECK(g_stub.buffer == nullptr, "NdrFreeBuffer clears buffer");
  }

  // --- honest fail: unsupported opcode must raise, not fake success ---
  {
    pid_t pid = fork();
    if (pid == 0) {
      // Child: FC_TRANSMIT_AS is parked; marshalling must not return.
      setup_marshal();
      static const u8 fmt[] = {0x2d, 0x00, 0x00, 0x00};
      i32 v = 1;
      ptr_marshal(&g_stub, &v, fmt);
      _exit(99);  // reached only if it faked success
    }
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(!WIFEXITED(status) || WEXITSTATUS(status) != 99,
          "unsupported FC_TRANSMIT_AS raises (no fake success)");
  }
  {
    pid_t pid = fork();
    if (pid == 0) {
      // Truncated unmarshal buffer must raise, not zero-fill.
      setup_marshal();
      static const u8 fmt[] = {0x12, 0x08, 0x08};
      i32 value = 5;
      i32* slot = &value;
      ptr_marshal(&g_stub, &slot, fmt);
      setup_unmarshal(4);  // only the referent ID, value missing
      i32* out = nullptr;
      ptr_unmarshal(&g_stub, (void**)&out, fmt, 1);
      _exit(98);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(!WIFEXITED(status) || WEXITSTATUS(status) != 98,
          "truncated stub data raises (no zero-fill)");
  }

  printf("test_rpc_ndr: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures == 0) printf("ALL PASS\n");
  return g_failures ? 1 : 0;
}

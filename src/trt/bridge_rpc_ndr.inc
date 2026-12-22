// ---- rpcrt4 NDR type-format engine (2026-12-22) ---------------------------
// Real format-string interpretation for the common MIDL type system, the
// layer generated -Os stubs call directly (Ndr*Marshall/Unmarshall/
// BufferSize/Free, NdrAllocate/NdrFree, NdrClientInitializeNew,
// NdrGetBuffer/NdrFreeBuffer). Wire layout follows DCE NDR (C706) as
// emitted by MIDL: little-endian, natural alignment padding (zeroed),
// conformant max_count hoisted, varying offset/actual_count inline,
// unique/full pointer referent IDs (from 0x00020000, step 4) with the
// referent deferred past the containing aggregate, full-pointer aliasing
// through an ID table, context handles as attributes+UUID (20 bytes).
// Unsupported format opcodes (transmit_as, user_marshal, pipes, interface
// pointers, byte-count pointers, generic binding handles, pointer-layout
// repeat blocks, correlation expressions) FAIL NAMED: log + raise
// RPC_X_BAD_STUB_DATA (1783). Never a zeroed buffer passed off as valid
// marshalling. DCOM wire protocol / NdrClientCall proc-format dispatch
// stay parked: no RPC server or second process exists in Dev Mode, so
// NdrSendReceive raises RPC_S_SERVER_UNAVAILABLE (1722) like before.
//
// MIDL_STUB_MESSAGE / MIDL_STUB_DESC / RPC_MESSAGE use the documented
// x64 layouts (rpcndr.h); only the fields below are read/written.
struct ndr_stub_desc {
  void* rpc_interface_information;   // 0
  void* pfn_allocate;                // 8
  void* pfn_free;                    // 16
  void* implicit_handle_info[2];     // 24
  const void* rundown_routines;      // 40
  const void* generic_binding_pairs; // 48
  const void* expr_eval;             // 56
  const void* xmit_quintuple;        // 64
  const u8* p_format_types;          // 72
  i32 f_check_bounds;                // 80
  u32 version;                       // 84
};
struct ndr_rpc_message {
  void* handle;                      // 0
  u32 data_representation;           // 8
  u32 pad0;                          // 12
  void* buffer;                      // 16
  u32 buffer_length;                 // 24
  u32 proc_num;                      // 28
  void* transfer_syntax;             // 32
  void* rpc_interface_information;   // 40
  void* reserved_for_runtime;        // 48
  void* manager_epv;                 // 56
  void* import_context;              // 64
  u32 rpc_flags;                     // 72
  u32 pad1;                          // 76
};
struct ndr_stub_message {
  ndr_rpc_message* rpc_msg;          // 0
  u8* buffer;                        // 8
  u8* buffer_start;                  // 16
  u8* buffer_end;                   // 24
  u8* buffer_mark;                   // 32
  u32 buffer_length;                 // 40
  u32 memory_size;                   // 44
  u8* memory;                        // 48
  u8 is_client;                      // 56
  u8 pad;                            // 57
  u16 u_flags;                       // 58
  u32 reuse_buffer;                  // 60
  void* alloc_all_nodes_ctx;         // 64
  void* pointer_queue_state;         // 72
  i32 ignore_embedded_pointers;      // 80
  u32 pad2;                          // 84
  u8* pointer_buffer_mark;           // 88
  u8 f_buffer_valid;                 // 96
  u8 f_has_extensions;               // 97
  u8 f_has_new_corr_desc;            // 98
  u8 pad3;                           // 99
  u32 f_unused;                      // 100
  i32 max_count;                     // 104
  u32 offset;                        // 108
  u32 actual_count;                  // 112
  u32 pad4;                          // 116
  void* pfn_allocate;                // 120
  void* pfn_free;                    // 128
  u8* stack_top;                     // 136
  u8* p_presented_type;              // 144
  u8* p_transmit_type;               // 152
  void* saved_handle;                // 160
  const ndr_stub_desc* stub_desc;    // 168
  void* full_ptr_xlat_tables;        // 176
  u32 full_ptr_ref_id;               // 184
  u32 pointer_length;                // 188
  i32* p_array_info;                 // 192
  void* size_ptr_count_array;        // 200
  void* size_ptr_offset_array;       // 208
  void* size_ptr_length_array;       // 216
  void* p_arg_queue;                 // 224
  u32 dw_dest_context;               // 232
  u32 pad5;                          // 236
  void* pv_dest_context;             // 240
  void* saved_context_handles;       // 248
  i32 param_number;                  // 256
  u32 pad6;                          // 260
  void* p_rpc_channel_buffer;        // 264
  void* p_corr_info;                 // 272
  u8* conformance_mark;              // 280
  u8* variance_mark;                 // 288
  void* p_user_marshal_list;         // 296
  void* p_proc_context;              // 304
  u8 f_client_alloc_done;            // 312
  u8 f_server_alloc_done;            // 313
  u8 f_unused2;                      // 314
  u8 f_unused3;                      // 315
  u32 pad7;                          // 316
};
static_assert(sizeof(ndr_stub_message) == 320, "MIDL_STUB_MESSAGE x64 size");
static_assert(offsetof(ndr_stub_message, buffer) == 8, "Buffer offset");
static_assert(offsetof(ndr_stub_message, max_count) == 104, "MaxCount offset");
static_assert(offsetof(ndr_stub_message, pfn_allocate) == 120, "pfnAllocate");
static_assert(offsetof(ndr_stub_message, stub_desc) == 168, "StubDesc offset");
static_assert(offsetof(ndr_stub_desc, p_format_types) == 72, "pFormatTypes");

// Format characters (rpcndr.h FC_* values).
enum : u8 {
  FC_ZERO = 0x00, FC_BYTE = 0x01, FC_CHAR = 0x02, FC_SMALL = 0x03,
  FC_USMALL = 0x04, FC_WCHAR = 0x05, FC_SHORT = 0x06, FC_USHORT = 0x07,
  FC_LONG = 0x08, FC_ULONG = 0x09, FC_FLOAT = 0x0a, FC_HYPER = 0x0b,
  FC_DOUBLE = 0x0c, FC_ENUM16 = 0x0d, FC_ENUM32 = 0x0e, FC_IGNORE = 0x0f,
  FC_ERROR_STATUS_T = 0x10, FC_RP = 0x11, FC_UP = 0x12, FC_OP = 0x13,
  FC_FP = 0x14, FC_STRUCT = 0x15, FC_PSTRUCT = 0x16, FC_CSTRUCT = 0x17,
  FC_CPSTRUCT = 0x18, FC_CVSTRUCT = 0x19, FC_BOGUS_STRUCT = 0x1a,
  FC_CARRAY = 0x1b, FC_CVARRAY = 0x1c, FC_SMFARRAY = 0x1d,
  FC_LGFARRAY = 0x1e, FC_SMVARRAY = 0x1f, FC_LGVARRAY = 0x20,
  FC_BOGUS_ARRAY = 0x21, FC_C_CSTRING = 0x22, FC_C_BSTRING = 0x23,
  FC_C_SSTRING = 0x24, FC_C_WSTRING = 0x25, FC_CSTRING = 0x26,
  FC_BSTRING = 0x27, FC_SSTRING = 0x28, FC_WSTRING = 0x29,
  FC_ENCAPSULATED_UNION = 0x2a, FC_NON_ENCAPSULATED_UNION = 0x2b,
  FC_BYTE_COUNT_POINTER = 0x2c, FC_TRANSMIT_AS = 0x2d,
  FC_REPRESENT_AS = 0x2e, FC_IP = 0x2f, FC_BIND_CONTEXT = 0x30,
  FC_BIND_GENERIC = 0x31, FC_BIND_PRIMITIVE = 0x32,
  FC_AUTO_HANDLE = 0x33, FC_CALLBACK_HANDLE = 0x34, FC_POINTER = 0x36,
  FC_ALIGNM_2 = 0x37, FC_ALIGNM_4 = 0x38, FC_ALIGNM_8 = 0x39,
  FC_STRUCTPAD1 = 0x3d, FC_STRUCTPAD7 = 0x43, FC_STRING_SIZED = 0x44,
  FC_NO_REPEAT = 0x46, FC_FIXED_REPEAT = 0x47, FC_VARIABLE_REPEAT = 0x48,
  FC_PP = 0x4b, FC_EMBEDDED_COMPLEX = 0x4c, FC_END = 0x5b, FC_PAD = 0x5c,
  FC_INT3264 = 0xb8, FC_UINT3264 = 0xb9,
};
constexpr u32 RPC_X_BAD_STUB_DATA_ = 1783;
constexpr u32 kNdrFirstRefId = 0x00020000;

[[noreturn]] static void ndr_fail(const char* what, u8 fc) {
  char line[192];
  snprintf(line, sizeof(line),
           "[rpcrt4] NDR %s (fc=0x%02x) -> raise RPC_X_BAD_STUB_DATA "
           "(1783): unsupported/invalid format string, not faked",
           what, (unsigned)fc);
  trt_core_log(line);
  sysx_RpcRaiseException((i32)RPC_X_BAD_STUB_DATA_);
  // Raise returns only if a guest handler caught it; do not continue
  // marshalling on a corrupt format string.
  abort();
}

static u16 ndr_rd16(const u8* p) { u16 v; memcpy(&v, p, 2); return v; }
static i16 ndr_rdi16(const u8* p) { i16 v; memcpy(&v, p, 2); return v; }
static u32 ndr_rd32(const u8* p) { u32 v; memcpy(&v, p, 4); return v; }

// Size/alignment of a simple type in guest memory and on the wire (same
// for the NDR transfer syntax; enum16 is 2 in memory, 4 on the wire).
static u32 ndr_simple_mem_size(u8 fc) {
  switch (fc) {
    case FC_BYTE: case FC_CHAR: case FC_SMALL: case FC_USMALL: return 1;
    case FC_WCHAR: case FC_SHORT: case FC_USHORT: case FC_ENUM16: return 2;
    case FC_LONG: case FC_ULONG: case FC_FLOAT: case FC_ENUM32:
    case FC_ERROR_STATUS_T: case FC_IGNORE: return 4;
    case FC_HYPER: case FC_DOUBLE: case FC_INT3264: case FC_UINT3264:
      return 8;
    default: return 0;
  }
}
static u32 ndr_simple_wire_size(u8 fc) {
  if (fc == FC_ENUM16) return 4;  // transmitted as long
  return ndr_simple_mem_size(fc);
}
static bool ndr_is_simple(u8 fc) { return ndr_simple_mem_size(fc) != 0; }

// Full-pointer translation table (ours; stored in FullPtrXlatTables).
struct ndr_full_ptr_table {
  struct entry { void* ptr; u32 id; };
  std::vector<entry> entries;
};
// Context-handle registry: guest handle value <-> wire UUID.
struct ndr_ctx_handle {
  u8 uuid[16];
  u32 attributes;
};
std::mutex g_ndr_ctx_mu;
std::vector<ndr_ctx_handle*> g_ndr_ctx_handles;

struct ndr_deferred {
  u8* mem;          // marshal: pointee; unmarshal: allocated pointee
  const u8* fmt;    // pointee type format
  void** dest_slot = nullptr;  // unmarshal: allocate via wire counts, store here
};
struct ndr_ctx {
  ndr_stub_message* m = nullptr;
  bool marshal = true;
  bool count_only = false;   // BufferSize dry run (marshal semantics)
  u64 counted = 0;           // bytes counted from buffer_start alignment
  int depth = 0;
  std::vector<ndr_deferred> deferred;
  void* alloc(u64 size) {
    void* p = nullptr;
    if (m && m->pfn_allocate) {
      typedef void* (TRT_GUEST_ABI* alloc_fn)(u64);
      p = ((alloc_fn)m->pfn_allocate)(size ? size : 1);
    } else {
      p = malloc(size ? (size_t)size : 1);
    }
    if (p) memset(p, 0, size ? (size_t)size : 1);
    return p;
  }
  void free_mem(void* p) {
    if (!p) return;
    if (m && m->pfn_free) {
      typedef void (TRT_GUEST_ABI* free_fn)(void*);
      ((free_fn)m->pfn_free)(p);
    } else {
      free(p);
    }
  }
  // Current wire position as an offset for alignment purposes.
  u64 pos() const {
    if (count_only) return counted;
    return (u64)(m->buffer - m->buffer_start);
  }
  void align(u32 a) {
    if (a <= 1) return;
    u64 p = pos();
    u64 np = (p + a - 1) & ~(u64)(a - 1);
    if (np == p) return;
    if (count_only) { counted = np; return; }
    if (marshal) {
      if (m->buffer + (np - p) > m->buffer_end)
        ndr_fail("marshal buffer overrun", 0);
      memset(m->buffer, 0, (size_t)(np - p));
    } else {
      if (m->buffer + (np - p) > m->buffer_end)
        ndr_fail("unmarshal buffer overrun", 0);
    }
    m->buffer += (np - p);
  }
  void write(const void* src, u32 n) {
    if (count_only) { counted += n; return; }
    if (m->buffer + n > m->buffer_end) ndr_fail("marshal buffer overrun", 0);
    memcpy(m->buffer, src, n);
    m->buffer += n;
  }
  void read(void* dst, u32 n) {
    if (m->buffer + n > m->buffer_end)
      ndr_fail("unmarshal buffer overrun (truncated stub data)", 0);
    memcpy(dst, m->buffer, n);
    m->buffer += n;
  }
  void write_u32(u32 v) { align(4); write(&v, 4); }
  u32 read_u32() { align(4); u32 v; read(&v, 4); return v; }
  u32 next_ref_id() {
    if (m->full_ptr_ref_id < kNdrFirstRefId)
      m->full_ptr_ref_id = kNdrFirstRefId;
    u32 id = m->full_ptr_ref_id;
    m->full_ptr_ref_id += 4;
    return id;
  }
  ndr_full_ptr_table* full_table() {
    if (!m->full_ptr_xlat_tables)
      m->full_ptr_xlat_tables = new ndr_full_ptr_table();
    return (ndr_full_ptr_table*)m->full_ptr_xlat_tables;
  }
};

// Forward declarations for the recursive engine.
static void ndr_marshal(ndr_ctx& c, u8* mem, const u8* fmt, bool embedded);
static void ndr_unmarshal(ndr_ctx& c, u8* mem, const u8* fmt, bool embedded,
                          bool must_alloc);
static u32 ndr_mem_size(ndr_ctx& c, const u8* fmt);
static void ndr_free_value(ndr_ctx& c, u8* mem, const u8* fmt);

// Resolve a pointer format to its pointee format. Pointer format:
// FC_RP/UP/OP/FP, flags, then simple-type FC (FC_SIMPLE_POINTER 0x08)
// or i16 offset from the offset field to the pointee description.
static const u8* ndr_pointee_fmt(const u8* fmt, u8* simple_out) {
  u8 flags = fmt[1];
  if (flags & 0x08) {  // FC_SIMPLE_POINTER
    *simple_out = fmt[2];
    return nullptr;
  }
  *simple_out = 0;
  return fmt + 2 + ndr_rdi16(fmt + 2);
}
// Embedded-complex member: FC_EMBEDDED_COMPLEX, pad, i16 offset.
static const u8* ndr_embedded_fmt(const u8* fmt) {
  return fmt + 2 + ndr_rdi16(fmt + 2);
}
// Correlation descriptor: 4 bytes. Constant form carries the count in
// the low 24 bits; other forms reference a sibling/stack variable the
// stub has already evaluated into MaxCount/Offset/ActualCount before
// calling the Ndr* routine (the -Os stub contract). Expression forms
// with no pre-evaluated value are not guessed at.
static bool ndr_corr_constant(const u8* desc, u32* out) {
  // Descriptor: type|operator byte, operator byte, i16 offset/value.
  if ((desc[0] & 0xf0) == 0x40) {  // FC_CONSTANT_CONFORMANCE
    *out = ndr_rd16(desc + 2);
    return true;
  }
  return false;
}

static void ndr_marshal_simple(ndr_ctx& c, u8* mem, u8 fc) {
  u32 wire = ndr_simple_wire_size(fc);
  if (!wire) ndr_fail("marshal simple type", fc);
  c.align(wire == 8 ? 8 : wire);
  if (fc == FC_ENUM16) {
    i16 v; memcpy(&v, mem, 2);
    i32 w = v;
    c.write(&w, 4);
    return;
  }
  if (fc == FC_IGNORE) {
    u32 zero = 0;  // [ignore] pointer slot: transmitted as null referent
    c.write(&zero, 4);
    return;
  }
  c.write(mem, wire);
}
static void ndr_unmarshal_simple(ndr_ctx& c, u8* mem, u8 fc) {
  u32 wire = ndr_simple_wire_size(fc);
  if (!wire) ndr_fail("unmarshal simple type", fc);
  c.align(wire == 8 ? 8 : wire);
  if (fc == FC_ENUM16) {
    i32 w; c.read(&w, 4);
    i16 v = (i16)w;
    memcpy(mem, &v, 2);
    return;
  }
  if (fc == FC_IGNORE) {
    u32 v; c.read(&v, 4);
    memset(mem, 0, 4);
    return;
  }
  c.read(mem, wire);
}

// String element size for FC_*STRING flavours.
static u32 ndr_string_elem(u8 fc) {
  switch (fc) {
    case FC_C_CSTRING: case FC_C_BSTRING: case FC_CSTRING: case FC_BSTRING:
      return 1;
    case FC_C_SSTRING: case FC_C_WSTRING: case FC_SSTRING: case FC_WSTRING:
      return 2;
    default: return 0;
  }
}
static bool ndr_is_conformant_string(u8 fc) {
  return fc >= FC_C_CSTRING && fc <= FC_C_WSTRING;
}
static bool ndr_is_string(u8 fc) {
  return fc >= FC_C_CSTRING && fc <= FC_WSTRING;
}
// Length in elements including the terminator, from guest memory.
static u32 ndr_string_len(u8* mem, u32 elem) {
  u32 n = 0;
  if (elem == 1) { while (mem[n]) ++n; }
  else { while (ndr_rd16(mem + 2 * n)) ++n; }
  return n + 1;
}
// Conformant string format: FC_C_xSTRING, then FC_PAD, or
// FC_STRING_SIZED + correlation descriptor. Non-conformant:
// FC_xSTRING, pad, u16 element count capacity.
static void ndr_marshal_string(ndr_ctx& c, u8* mem, const u8* fmt) {
  u8 fc = fmt[0];
  u32 elem = ndr_string_elem(fc);
  if (!elem) ndr_fail("marshal string", fc);
  u32 len = mem ? ndr_string_len(mem, elem) : 1;
  u32 max_count = len;
  if (ndr_is_conformant_string(fc) && fmt[1] == FC_STRING_SIZED) {
    u32 k;
    if (ndr_corr_constant(fmt + 2, &k)) max_count = k;
    else if (c.m->max_count > 0) max_count = (u32)c.m->max_count;
    if (max_count < len) ndr_fail("string exceeds size_is bound", fc);
  }
  if (!ndr_is_conformant_string(fc)) {
    u32 cap = ndr_rd16(fmt + 2);
    if (cap && len > cap) ndr_fail("string exceeds fixed capacity", fc);
    max_count = cap ? cap : len;
  }
  c.align(4);
  if (ndr_is_conformant_string(fc)) c.write_u32(max_count);
  c.write_u32(0);    // offset
  c.write_u32(len);  // actual_count (incl. terminator)
  if (elem == 2) c.align(2);
  if (mem) c.write(mem, len * elem);
  else { u16 z = 0; c.write(&z, elem); }
}
static void ndr_unmarshal_string(ndr_ctx& c, u8* mem, const u8* fmt,
                                 bool must_alloc) {
  u8 fc = fmt[0];
  u32 elem = ndr_string_elem(fc);
  if (!elem) ndr_fail("unmarshal string", fc);
  c.align(4);
  u32 max_count = 0;
  if (ndr_is_conformant_string(fc)) max_count = c.read_u32();
  u32 offset = c.read_u32();
  u32 actual = c.read_u32();
  if (offset != 0) ndr_fail("string offset != 0 unsupported", fc);
  if (actual > 0x1000000u) ndr_fail("string actual_count implausible", fc);
  if (max_count && actual > max_count)
    ndr_fail("string actual_count exceeds max_count", fc);
  if (elem == 2) c.align(2);
  u32 cap = ndr_is_conformant_string(fc) ? max_count : ndr_rd16(fmt + 2);
  if (must_alloc) {
    u32 alloc_elems = cap > actual ? cap : actual;
    if (!alloc_elems) alloc_elems = 1;
    u8* p = (u8*)c.alloc((u64)alloc_elems * elem);
    if (!p) ndr_fail("string allocation failed", fc);
    memcpy(mem, &p, sizeof(p));
    mem = p;
  } else if (cap && actual > cap) {
    ndr_fail("string exceeds destination capacity", fc);
  }
  if (actual) c.read(mem, actual * elem);
  // Ensure termination even if the sender omitted it within actual.
  if (actual == 0) memset(mem, 0, elem);
}

// ---- arrays ---------------------------------------------------------------
struct ndr_array_info {
  u32 elem_size = 0;       // memory stride
  const u8* elem_fmt = nullptr;
  u8 elem_simple = 0;
  bool conformant = false;
  bool varying = false;
  u32 fixed_count = 0;     // 0 = conformant
  const u8* conf_desc = nullptr;
  const u8* var_desc = nullptr;
};
static bool ndr_parse_array(ndr_ctx& c, const u8* fmt, ndr_array_info* ai) {
  (void)c;
  u8 fc = fmt[0];
  const u8* p = fmt + 2;  // skip fc + alignment
  switch (fc) {
    case FC_CARRAY:
      ai->conformant = true;
      ai->elem_size = ndr_rd16(p); p += 2;
      ai->conf_desc = p; p += 4;
      break;
    case FC_CVARRAY:
      ai->conformant = ai->varying = true;
      ai->elem_size = ndr_rd16(p); p += 2;
      ai->conf_desc = p; p += 4;
      ai->var_desc = p; p += 4;
      break;
    case FC_SMFARRAY: {
      u32 total = ndr_rd16(p); p += 2;
      ai->elem_fmt = p;
      if (ndr_is_simple(p[0])) { ai->elem_simple = p[0]; ai->elem_size = ndr_simple_mem_size(p[0]); }
      else if (p[0] == FC_EMBEDDED_COMPLEX) ai->elem_fmt = ndr_embedded_fmt(p);
      else if (p[0] >= FC_RP && p[0] <= FC_FP) ai->elem_size = 8;
      else return false;
      if (!ai->elem_size) ai->elem_size = ndr_mem_size(c, ai->elem_fmt);
      if (!ai->elem_size || total % ai->elem_size) return false;
      ai->fixed_count = total / ai->elem_size;
      return true;
    }
    case FC_LGFARRAY: {
      u32 total = ndr_rd32(p); p += 4;
      ai->elem_fmt = p;
      if (ndr_is_simple(p[0])) { ai->elem_simple = p[0]; ai->elem_size = ndr_simple_mem_size(p[0]); }
      else if (p[0] == FC_EMBEDDED_COMPLEX) ai->elem_fmt = ndr_embedded_fmt(p);
      else if (p[0] >= FC_RP && p[0] <= FC_FP) ai->elem_size = 8;
      else return false;
      if (!ai->elem_size) ai->elem_size = ndr_mem_size(c, ai->elem_fmt);
      if (!ai->elem_size || total % ai->elem_size) return false;
      ai->fixed_count = total / ai->elem_size;
      return true;
    }
    case FC_SMVARRAY: {
      u32 total = ndr_rd16(p); p += 2;
      ai->varying = true;
      ai->var_desc = p; p += 4;
      ai->elem_fmt = p;
      if (ndr_is_simple(p[0])) { ai->elem_simple = p[0]; ai->elem_size = ndr_simple_mem_size(p[0]); }
      else if (p[0] == FC_EMBEDDED_COMPLEX) ai->elem_fmt = ndr_embedded_fmt(p);
      else if (p[0] >= FC_RP && p[0] <= FC_FP) ai->elem_size = 8;
      else return false;
      if (!ai->elem_size) ai->elem_size = ndr_mem_size(c, ai->elem_fmt);
      if (!ai->elem_size || total % ai->elem_size) return false;
      ai->fixed_count = total / ai->elem_size;
      return true;
    }
    case FC_LGVARRAY: {
      u32 total = ndr_rd32(p); p += 4;
      ai->varying = true;
      ai->var_desc = p; p += 4;
      ai->elem_fmt = p;
      if (ndr_is_simple(p[0])) { ai->elem_simple = p[0]; ai->elem_size = ndr_simple_mem_size(p[0]); }
      else if (p[0] == FC_EMBEDDED_COMPLEX) ai->elem_fmt = ndr_embedded_fmt(p);
      else if (p[0] >= FC_RP && p[0] <= FC_FP) ai->elem_size = 8;
      else return false;
      if (!ai->elem_size) ai->elem_size = ndr_mem_size(c, ai->elem_fmt);
      if (!ai->elem_size || total % ai->elem_size) return false;
      ai->fixed_count = total / ai->elem_size;
      return true;
    }
    case FC_BOGUS_ARRAY: {
      u32 num = ndr_rd16(p); p += 2;
      ai->conf_desc = p; p += 4;
      ai->var_desc = p; p += 4;
      bool conf_zero = ndr_rd32(ai->conf_desc) == 0;
      bool var_zero = ndr_rd32(ai->var_desc) == 0;
      ai->conformant = (num == 0) || !conf_zero;
      ai->varying = !var_zero;
      ai->fixed_count = num;
      ai->elem_fmt = p;
      if (ndr_is_simple(p[0])) { ai->elem_simple = p[0]; ai->elem_size = ndr_simple_mem_size(p[0]); }
      else if (p[0] == FC_EMBEDDED_COMPLEX) ai->elem_fmt = ndr_embedded_fmt(p);
      else if (p[0] >= FC_RP && p[0] <= FC_FP) ai->elem_size = 8;
      else if (ndr_is_string(p[0])) ai->elem_size = 8;  // array of string ptrs
      else ai->elem_size = ndr_mem_size(c, p);
      return ai->elem_size != 0;
    }
    default:
      return false;
  }
  // CARRAY/CVARRAY element description follows the descriptors.
  ai->elem_fmt = p;
  if (ndr_is_simple(p[0])) ai->elem_simple = p[0];
  else if (p[0] == FC_EMBEDDED_COMPLEX) ai->elem_fmt = ndr_embedded_fmt(p);
  if (!ai->elem_size) return false;
  return true;
}
static void ndr_flush_deferred(ndr_ctx& c, size_t mark) {
  while (c.deferred.size() > mark) {
    ndr_deferred d = c.deferred[mark];
    c.deferred.erase(c.deferred.begin() + (long)mark);
    if (c.marshal) ndr_marshal(c, d.mem, d.fmt, false);
    else if (d.dest_slot) {
      void* slot = nullptr;
      ndr_unmarshal(c, (u8*)&slot, d.fmt, false, true);
      *d.dest_slot = slot;
    } else ndr_unmarshal(c, d.mem, d.fmt, false, false);
  }
}
static void ndr_marshal_array(ndr_ctx& c, u8* mem, const u8* fmt,
                              bool hoisted_max) {
  ndr_array_info ai;
  if (!ndr_parse_array(c, fmt, &ai)) ndr_fail("marshal array format", fmt[0]);
  u32 max_count = ai.fixed_count;
  if (ai.conformant) {
    u32 k;
    if (ai.conf_desc && ndr_corr_constant(ai.conf_desc, &k)) max_count = k;
    else if (c.m->max_count > 0) max_count = (u32)c.m->max_count;
    else if (c.m->max_count == 0 && ai.fixed_count) max_count = ai.fixed_count;
    else ndr_fail("conformant array count not evaluated by stub "
                  "(correlation expression unsupported)", fmt[0]);
  }
  u32 offset = 0, actual = max_count;
  if (ai.varying) {
    offset = c.m->offset;
    actual = c.m->actual_count;
    if (actual == 0 && offset == 0 && max_count) {
      // Stub did not evaluate variance: transmit the whole array.
      actual = max_count;
    }
    if (offset + actual > max_count)
      ndr_fail("varying array range exceeds max_count", fmt[0]);
  }
  c.align(4);
  if (ai.conformant && !hoisted_max) c.write_u32(max_count);
  if (ai.varying) { c.write_u32(offset); c.write_u32(actual); }
  size_t mark = c.deferred.size();
  for (u32 i = 0; i < actual; ++i) {
    u8* elem_mem = mem + (u64)(offset + i) * ai.elem_size;
    if (ai.elem_simple) ndr_marshal_simple(c, elem_mem, ai.elem_simple);
    else ndr_marshal(c, elem_mem, ai.elem_fmt, true);
  }
  ndr_flush_deferred(c, mark);
  c.m->max_count = (i32)max_count;
  c.m->offset = offset;
  c.m->actual_count = actual;
}
static void ndr_unmarshal_array(ndr_ctx& c, u8* mem, const u8* fmt,
                                bool must_alloc, bool hoisted_max,
                                u32 hoisted_value) {
  ndr_array_info ai;
  if (!ndr_parse_array(c, fmt, &ai)) ndr_fail("unmarshal array format", fmt[0]);
  c.align(4);
  u32 max_count = ai.fixed_count;
  if (ai.conformant) max_count = hoisted_max ? hoisted_value : c.read_u32();
  u32 offset = 0, actual = max_count;
  if (ai.varying) { offset = c.read_u32(); actual = c.read_u32(); }
  if (max_count > 0x1000000u || offset + actual > max_count)
    ndr_fail("array counts implausible/exceed max_count", fmt[0]);
  if (!ai.conformant && actual > ai.fixed_count)
    ndr_fail("varying array exceeds fixed capacity", fmt[0]);
  if (must_alloc) {
    u32 alloc_count = max_count ? max_count : 1;
    u8* p = (u8*)c.alloc((u64)alloc_count * ai.elem_size);
    if (!p) ndr_fail("array allocation failed", fmt[0]);
    memcpy(mem, &p, sizeof(p));
    mem = p;
  }
  size_t mark = c.deferred.size();
  for (u32 i = 0; i < actual; ++i) {
    u8* elem_mem = mem + (u64)(offset + i) * ai.elem_size;
    if (ai.elem_simple) ndr_unmarshal_simple(c, elem_mem, ai.elem_simple);
    else ndr_unmarshal(c, elem_mem, ai.elem_fmt, true, false);
  }
  ndr_flush_deferred(c, mark);
  c.m->max_count = (i32)max_count;
  c.m->offset = offset;
  c.m->actual_count = actual;
}

// ---- pointer layout (PSTRUCT/CPSTRUCT/BOGUS_STRUCT) -----------------------
struct ndr_ptr_layout_entry { const u8* fmt; i32 mem_offset; };
static bool ndr_parse_ptr_layout(const u8* p,
                                 std::vector<ndr_ptr_layout_entry>* out) {
  if (p[0] != FC_PP) return false;
  ++p;
  while (p[0] != FC_END) {
    if (p[0] == FC_NO_REPEAT) {
      // FC_NO_REPEAT, pad, i16 memory offset, pointer description
      i32 off = ndr_rdi16(p + 2);
      const u8* pf = p + 4;
      if (pf[0] < FC_RP || pf[0] > FC_FP) return false;
      out->push_back({pf, off});
      p = pf + ((pf[1] & 0x08) ? 3 : 4);
    } else if (p[0] == FC_FIXED_REPEAT) {
      // FC_FIXED_REPEAT, pad, u16 iterations, u16 increment,
      // i16 offset, pointer description
      u32 iters = ndr_rd16(p + 2);
      u32 incr = ndr_rd16(p + 4);
      i32 off = ndr_rdi16(p + 6);
      const u8* pf = p + 8;
      if (pf[0] < FC_RP || pf[0] > FC_FP) return false;
      for (u32 i = 0; i < iters; ++i)
        out->push_back({pf, off + (i32)(i * incr)});
      p = pf + ((pf[1] & 0x08) ? 3 : 4);
    } else {
      return false;  // FC_VARIABLE_REPEAT etc: named-fail at call site
    }
  }
  return true;
}

// ---- structs ---------------------------------------------------------------
static u32 ndr_member_align(ndr_ctx& c, const u8* fmt);
static void ndr_marshal_struct(ndr_ctx& c, u8* mem, const u8* fmt) {
  u8 fc = fmt[0];
  u32 align = (u32)fmt[1] + 1;
  const u8* p = fmt + 4;  // fc, align, u16 size
  bool conformant = (fc == FC_CSTRUCT || fc == FC_CPSTRUCT ||
                     fc == FC_CVSTRUCT);
  bool varying = (fc == FC_CVSTRUCT);
  const u8* conf_desc = nullptr;
  const u8* layout_at = nullptr;
  if (fc == FC_BOGUS_STRUCT) {
    u16 layout_off = ndr_rd16(fmt + 4);
    p = fmt + 6;
    if (layout_off) layout_at = fmt + 4 + layout_off;
  } else if (conformant) {
    conf_desc = p;
    p += varying ? 8 : 4;
  }
  std::vector<ndr_ptr_layout_entry> layout;
  bool have_layout = false;
  if (fc == FC_PSTRUCT || fc == FC_CPSTRUCT) {
    // Layout follows the member list; find it by scanning to FC_END is
    // unreliable, so parse lazily below when a placeholder is met is
    // impossible -- instead the layout pointer is located after the
    // member walk in a first pass. First pass: walk formats only.
    const u8* q = p;
    while (q[0] != FC_END) {
      if (ndr_is_simple(q[0]) || q[0] == FC_POINTER ||
          (q[0] >= FC_STRUCTPAD1 && q[0] <= FC_STRUCTPAD7) ||
          (q[0] >= FC_ALIGNM_2 && q[0] <= FC_ALIGNM_8)) ++q;
      else if (q[0] == FC_EMBEDDED_COMPLEX) q += 4;
      else if (q[0] >= FC_RP && q[0] <= FC_FP) q += (q[1] & 0x08) ? 3 : 4;
      else ndr_fail("struct member format", q[0]);
    }
    layout_at = q + 1;
  }
  if (layout_at) {
    have_layout = ndr_parse_ptr_layout(layout_at, &layout);
    if (!have_layout && layout_at[0] == FC_PP)
      ndr_fail("pointer layout repeat form unsupported", fc);
  }
  c.align(align > 8 ? 8 : align);
  u32 hoisted_max = 0;
  if (conformant) {
    u32 k;
    if (conf_desc && ndr_corr_constant(conf_desc, &k)) hoisted_max = k;
    else if (c.m->max_count > 0) hoisted_max = (u32)c.m->max_count;
    else ndr_fail("conformant struct count not evaluated by stub", fc);
    c.write_u32(hoisted_max);
  }
  size_t mark = c.deferred.size();
  size_t layout_idx = 0;
  u32 mem_off = 0;
  while (p[0] != FC_END) {
    u8 mfc = p[0];
    if (mfc >= FC_STRUCTPAD1 && mfc <= FC_STRUCTPAD7) {
      mem_off += (u32)(mfc - FC_STRUCTPAD1 + 1);
      ++p;
      continue;
    }
    if (mfc >= FC_ALIGNM_2 && mfc <= FC_ALIGNM_8) {
      u32 a = (mfc == FC_ALIGNM_2) ? 2 : (mfc == FC_ALIGNM_4) ? 4 : 8;
      mem_off = (mem_off + a - 1) & ~(a - 1);
      c.align(a);
      ++p;
      continue;
    }
    const u8* member_fmt = p;
    u32 member_size = 0;
    u32 member_align = 1;
    if (ndr_is_simple(mfc)) {
      member_size = ndr_simple_mem_size(mfc);
      member_align = member_size;
      p += 1;
    } else if (mfc == FC_POINTER) {
      if (layout_idx >= layout.size())
        ndr_fail("FC_POINTER member without pointer layout", fc);
      member_fmt = layout[layout_idx++].fmt;
      member_size = 8;
      member_align = 8;
      p += 1;
    } else if (mfc == FC_EMBEDDED_COMPLEX) {
      member_fmt = ndr_embedded_fmt(p);
      member_size = ndr_mem_size(c, member_fmt);
      member_align = ndr_member_align(c, member_fmt);
      p += 4;
    } else if (mfc >= FC_RP && mfc <= FC_FP) {
      member_size = 8;
      member_align = 8;
      p += (p[1] & 0x08) ? 3 : 4;
    } else if (ndr_is_string(mfc)) {
      member_size = ndr_is_conformant_string(mfc)
                        ? ndr_string_elem(mfc)
                        : (u32)ndr_rd16(p + 2) * ndr_string_elem(mfc);
      member_align = ndr_string_elem(mfc);
      p += ndr_is_conformant_string(mfc)
               ? (p[1] == FC_STRING_SIZED ? 6 : 2)
               : 4;
    } else {
      ndr_fail("struct member format unsupported", mfc);
    }
    if (member_align > 1)
      mem_off = (mem_off + member_align - 1) & ~(member_align - 1);
    u8* member_mem = mem + mem_off;
    if (ndr_is_simple(member_fmt[0]) && member_fmt == p - 1) {
      ndr_marshal_simple(c, member_mem, member_fmt[0]);
    } else if ((member_fmt[0] >= FC_CARRAY && member_fmt[0] <= FC_BOGUS_ARRAY) &&
               conformant) {
      ndr_marshal_array(c, member_mem, member_fmt, true);
    } else if (ndr_is_conformant_string(member_fmt[0]) && conformant) {
      // Hoisted max_count already written; string writes offset/actual.
      // Reuse string marshal but suppress its max_count via a shim:
      // temporarily mark by writing manually here.
      u32 elem = ndr_string_elem(member_fmt[0]);
      u32 len = ndr_string_len(member_mem, elem);
      c.write_u32(0);
      c.write_u32(len);
      if (elem == 2) c.align(2);
      c.write(member_mem, len * elem);
    } else {
      ndr_marshal(c, member_mem, member_fmt, true);
    }
    mem_off += member_size;
  }
  ndr_flush_deferred(c, mark);
}
static void ndr_unmarshal_struct(ndr_ctx& c, u8* mem, const u8* fmt,
                                 bool must_alloc) {
  u8 fc = fmt[0];
  u32 align = (u32)fmt[1] + 1;
  u32 struct_size = ndr_rd16(fmt + 2);
  const u8* p = fmt + 4;
  bool conformant = (fc == FC_CSTRUCT || fc == FC_CPSTRUCT ||
                     fc == FC_CVSTRUCT);
  bool varying = (fc == FC_CVSTRUCT);
  const u8* layout_at = nullptr;
  if (fc == FC_BOGUS_STRUCT) {
    u16 layout_off = ndr_rd16(fmt + 4);
    p = fmt + 6;
    if (layout_off) layout_at = fmt + 4 + layout_off;
  } else if (conformant) {
    p += varying ? 8 : 4;
  }
  if (fc == FC_PSTRUCT || fc == FC_CPSTRUCT) {
    const u8* q = p;
    while (q[0] != FC_END) {
      if (ndr_is_simple(q[0]) || q[0] == FC_POINTER ||
          (q[0] >= FC_STRUCTPAD1 && q[0] <= FC_STRUCTPAD7) ||
          (q[0] >= FC_ALIGNM_2 && q[0] <= FC_ALIGNM_8)) ++q;
      else if (q[0] == FC_EMBEDDED_COMPLEX) q += 4;
      else if (q[0] >= FC_RP && q[0] <= FC_FP) q += (q[1] & 0x08) ? 3 : 4;
      else ndr_fail("struct member format", q[0]);
    }
    layout_at = q + 1;
  }
  std::vector<ndr_ptr_layout_entry> layout;
  if (layout_at && !ndr_parse_ptr_layout(layout_at, &layout) &&
      layout_at[0] == FC_PP)
    ndr_fail("pointer layout repeat form unsupported", fc);
  c.align(align > 8 ? 8 : align);
  u32 hoisted_max = 0;
  if (conformant) {
    hoisted_max = c.read_u32();
    if (hoisted_max > 0x1000000u)
      ndr_fail("conformant struct max_count implausible", fc);
  }
  if (must_alloc) {
    // Trailing conformant member extends past struct_size; allocate the
    // fixed part plus hoisted elements' slack is unknowable here, so
    // allocate struct_size + hoisted_max * 8 as a floor and let the
    // member walk stay within it for scalar-element trailing arrays.
    // (Top-level conformant structs are normally allocated by the stub
    // with the real size; must_alloc is the pointer-pointee path.)
    u64 alloc_size = (u64)struct_size + (u64)hoisted_max * 8;
    u8* np = (u8*)c.alloc(alloc_size ? alloc_size : 1);
    if (!np) ndr_fail("struct allocation failed", fc);
    memcpy(mem, &np, sizeof(np));
    mem = np;
  }
  size_t mark = c.deferred.size();
  size_t layout_idx = 0;
  u32 mem_off = 0;
  while (p[0] != FC_END) {
    u8 mfc = p[0];
    if (mfc >= FC_STRUCTPAD1 && mfc <= FC_STRUCTPAD7) {
      mem_off += (u32)(mfc - FC_STRUCTPAD1 + 1);
      ++p;
      continue;
    }
    if (mfc >= FC_ALIGNM_2 && mfc <= FC_ALIGNM_8) {
      u32 a = (mfc == FC_ALIGNM_2) ? 2 : (mfc == FC_ALIGNM_4) ? 4 : 8;
      mem_off = (mem_off + a - 1) & ~(a - 1);
      c.align(a);
      ++p;
      continue;
    }
    const u8* member_fmt = p;
    const u8* member_start = p;
    u32 member_size = 0;
    u32 member_align = 1;
    if (ndr_is_simple(mfc)) {
      member_size = ndr_simple_mem_size(mfc);
      member_align = member_size;
      p += 1;
    } else if (mfc == FC_POINTER) {
      if (layout_idx >= layout.size())
        ndr_fail("FC_POINTER member without pointer layout", fc);
      member_fmt = layout[layout_idx++].fmt;
      member_size = 8;
      member_align = 8;
      p += 1;
    } else if (mfc == FC_EMBEDDED_COMPLEX) {
      member_fmt = ndr_embedded_fmt(p);
      member_size = ndr_mem_size(c, member_fmt);
      member_align = ndr_member_align(c, member_fmt);
      p += 4;
    } else if (mfc >= FC_RP && mfc <= FC_FP) {
      member_size = 8;
      member_align = 8;
      p += (p[1] & 0x08) ? 3 : 4;
    } else if (ndr_is_string(mfc)) {
      member_size = ndr_is_conformant_string(mfc)
                        ? ndr_string_elem(mfc)
                        : (u32)ndr_rd16(p + 2) * ndr_string_elem(mfc);
      member_align = ndr_string_elem(mfc);
      p += ndr_is_conformant_string(mfc)
               ? (p[1] == FC_STRING_SIZED ? 6 : 2)
               : 4;
    } else {
      ndr_fail("struct member format unsupported", mfc);
    }
    if (member_align > 1)
      mem_off = (mem_off + member_align - 1) & ~(member_align - 1);
    u8* member_mem = mem + mem_off;
    if (ndr_is_simple(member_fmt[0]) && member_fmt == member_start) {
      ndr_unmarshal_simple(c, member_mem, member_fmt[0]);
    } else if ((member_fmt[0] >= FC_CARRAY && member_fmt[0] <= FC_BOGUS_ARRAY) &&
               conformant) {
      ndr_unmarshal_array(c, member_mem, member_fmt, false, true, hoisted_max);
    } else if (ndr_is_conformant_string(member_fmt[0]) && conformant) {
      u32 elem = ndr_string_elem(member_fmt[0]);
      u32 offset = c.read_u32();
      u32 actual = c.read_u32();
      if (offset != 0 || actual > hoisted_max)
        ndr_fail("conformant string in struct counts invalid", fc);
      if (elem == 2) c.align(2);
      if (actual) c.read(member_mem, actual * elem);
    } else {
      ndr_unmarshal(c, member_mem, member_fmt, true, false);
    }
    mem_off += member_size;
  }
  ndr_flush_deferred(c, mark);
}
static u32 ndr_member_align(ndr_ctx& c, const u8* fmt) {
  (void)c;
  u8 fc = fmt[0];
  if (ndr_is_simple(fc)) return ndr_simple_mem_size(fc);
  if (fc >= FC_RP && fc <= FC_FP) return 8;
  if (fc >= FC_STRUCT && fc <= FC_BOGUS_STRUCT) return (u32)fmt[1] + 1;
  if (fc >= FC_CARRAY && fc <= FC_BOGUS_ARRAY) return (u32)fmt[1] + 1;
  if (ndr_is_string(fc)) return ndr_string_elem(fc);
  if (fc == FC_ENCAPSULATED_UNION || fc == FC_NON_ENCAPSULATED_UNION)
    return 4;
  if (fc == FC_BIND_CONTEXT) return 8;
  return 1;
}

// ---- unions -----------------------------------------------------------------
// Arm selector: u16 (alignment<<12 | num_arms), then per arm
// i32 case_value + i16 arm_offset (0x80xx = simple type xx, 0 = empty),
// then i16 default arm (0xffff = none).
struct ndr_union_arm { const u8* fmt; u8 simple; bool empty; };
static bool ndr_find_arm(const u8* selector, i32 discriminant,
                         ndr_union_arm* out) {
  u32 num_arms = ndr_rd16(selector) & 0x0fff;
  const u8* p = selector + 2;
  for (u32 i = 0; i < num_arms; ++i) {
    i32 case_value = (i32)ndr_rd32(p);
    i16 arm_off = ndr_rdi16(p + 4);
    if (case_value == discriminant) {
      if (arm_off == 0) { out->empty = true; out->fmt = nullptr; out->simple = 0; }
      else if ((u16)arm_off >= 0x8000 && (u16)arm_off < 0x8100) {
        out->empty = false; out->fmt = nullptr;
        out->simple = (u8)((u16)arm_off & 0xff);
      } else {
        out->empty = false; out->simple = 0;
        out->fmt = (p + 4) + arm_off;
      }
      return true;
    }
    p += 6;
  }
  i16 def = ndr_rdi16(p);
  if (def == (i16)0xffff) return false;
  if (def == 0) { out->empty = true; out->fmt = nullptr; out->simple = 0; return true; }
  if ((u16)def >= 0x8000 && (u16)def < 0x8100) {
    out->empty = false; out->fmt = nullptr;
    out->simple = (u8)((u16)def & 0xff);
    return true;
  }
  out->empty = false; out->simple = 0;
  out->fmt = p + def;
  return true;
}
static i32 ndr_read_discriminant(u8* mem, u8 switch_fc) {
  switch (switch_fc) {
    case FC_BYTE: case FC_CHAR: case FC_SMALL: return (i32)(signed char)mem[0];
    case FC_USMALL: return mem[0];
    case FC_WCHAR: case FC_USHORT: return ndr_rd16(mem);
    case FC_SHORT: case FC_ENUM16: return ndr_rdi16(mem);
    default: return (i32)ndr_rd32(mem);
  }
}
static void ndr_marshal_union(ndr_ctx& c, u8* mem, const u8* fmt) {
  u8 fc = fmt[0];
  if (fc == FC_ENCAPSULATED_UNION) {
    u8 switch_byte = fmt[1];
    u8 switch_fc = switch_byte & 0x0f;
    // Low nibble indexes a small table in real format strings when the
    // switch type is not a plain FC; MIDL emits the FC low nibble for
    // the common integer discriminants (long=8, short=6, enum16=13...).
    u32 increment = (u32)(switch_byte >> 4);
    const u8* selector = fmt + 4;
    i32 disc = ndr_read_discriminant(mem, switch_fc);
    ndr_marshal_simple(c, mem, switch_fc);
    ndr_union_arm arm;
    if (!ndr_find_arm(selector, disc, &arm))
      ndr_fail("union discriminant has no arm and no default", fc);
    if (arm.empty) return;
    u8* arm_mem = mem + increment;
    if (arm.simple) ndr_marshal_simple(c, arm_mem, arm.simple);
    else ndr_marshal(c, arm_mem, arm.fmt, true);
    return;
  }
  // Non-encapsulated: FC, switch_fc, correlation descriptor (4),
  // i16 offset to {u16 mem_size, arm selector}.
  u8 switch_fc = fmt[1];
  const u8* corr = fmt + 2;
  const u8* size_at = fmt + 6 + ndr_rdi16(fmt + 6);
  const u8* selector = size_at + 2;
  i32 disc;
  u32 k;
  if (ndr_corr_constant(corr, &k)) {
    disc = (i32)k;
  } else if (c.m->stack_top) {
    i16 off = ndr_rdi16(corr + 2);
    disc = ndr_read_discriminant(c.m->stack_top + off, switch_fc);
  } else {
    ndr_fail("non-encapsulated union switch_is not evaluated "
             "(no StackTop)", fc);
  }
  ndr_union_arm arm;
  if (!ndr_find_arm(selector, disc, &arm))
    ndr_fail("union discriminant has no arm and no default", fc);
  if (arm.empty) return;
  if (arm.simple) ndr_marshal_simple(c, mem, arm.simple);
  else ndr_marshal(c, mem, arm.fmt, true);
}
static void ndr_unmarshal_union(ndr_ctx& c, u8* mem, const u8* fmt,
                                bool must_alloc) {
  u8 fc = fmt[0];
  if (fc == FC_ENCAPSULATED_UNION) {
    u8 switch_byte = fmt[1];
    u8 switch_fc = switch_byte & 0x0f;
    u32 increment = (u32)(switch_byte >> 4);
    u32 union_size = ndr_rd16(fmt + 2);
    const u8* selector = fmt + 4;
    if (must_alloc) {
      u8* np = (u8*)c.alloc(increment + union_size);
      if (!np) ndr_fail("union allocation failed", fc);
      memcpy(mem, &np, sizeof(np));
      mem = np;
    }
    ndr_unmarshal_simple(c, mem, switch_fc);
    i32 disc = ndr_read_discriminant(mem, switch_fc);
    ndr_union_arm arm;
    if (!ndr_find_arm(selector, disc, &arm))
      ndr_fail("union discriminant has no arm and no default", fc);
    if (arm.empty) return;
    u8* arm_mem = mem + increment;
    if (arm.simple) ndr_unmarshal_simple(c, arm_mem, arm.simple);
    else ndr_unmarshal(c, arm_mem, arm.fmt, true, false);
    return;
  }
  u8 switch_fc = fmt[1];
  const u8* corr = fmt + 2;
  const u8* size_at = fmt + 6 + ndr_rdi16(fmt + 6);
  u32 union_size = ndr_rd16(size_at);
  const u8* selector = size_at + 2;
  i32 disc;
  u32 k;
  if (ndr_corr_constant(corr, &k)) {
    disc = (i32)k;
  } else if (c.m->stack_top) {
    i16 off = ndr_rdi16(corr + 2);
    disc = ndr_read_discriminant(c.m->stack_top + off, switch_fc);
  } else {
    ndr_fail("non-encapsulated union switch_is not evaluated "
             "(no StackTop)", fc);
  }
  if (must_alloc) {
    u8* np = (u8*)c.alloc(union_size ? union_size : 1);
    if (!np) ndr_fail("union allocation failed", fc);
    memcpy(mem, &np, sizeof(np));
    mem = np;
  }
  ndr_union_arm arm;
  if (!ndr_find_arm(selector, disc, &arm))
    ndr_fail("union discriminant has no arm and no default", fc);
  if (arm.empty) return;
  if (arm.simple) ndr_unmarshal_simple(c, mem, arm.simple);
  else ndr_unmarshal(c, mem, arm.fmt, true, false);
}

// ---- context handles ----------------------------------------------------------
static void ndr_marshal_context(ndr_ctx& c, u8* mem, const u8* fmt) {
  (void)fmt;
  void* handle;
  memcpy(&handle, mem, sizeof(handle));
  c.align(4);
  if (!handle) {
    u8 zero[20] = {};
    c.write(zero, 20);
    return;
  }
  std::lock_guard<std::mutex> lock(g_ndr_ctx_mu);
  ndr_ctx_handle* rec = nullptr;
  for (auto* r : g_ndr_ctx_handles)
    if ((void*)r == handle) { rec = r; break; }
  if (!rec) {
    // Foreign handle value: adopt it as an opaque context identity.
    rec = new ndr_ctx_handle();
    rec->attributes = 0;
    for (int i = 0; i < 16; i += 4) {
      u32 r = sysx_uuid_next();
      memcpy(rec->uuid + i, &r, 4);
    }
    rec->uuid[7] = (u8)((rec->uuid[7] & 0x0f) | 0x40);
    rec->uuid[8] = (u8)((rec->uuid[8] & 0x3f) | 0x80);
    g_ndr_ctx_handles.push_back(rec);
    // Caller keeps its own value; wire identity is stable per record,
    // but a second marshal of the same foreign value mints a new one.
    // Store the record back so round-trips through us stay stable.
    memcpy(mem, &rec, sizeof(rec));
  }
  c.write(&rec->attributes, 4);
  c.write(rec->uuid, 16);
}
static void ndr_unmarshal_context(ndr_ctx& c, u8* mem, const u8* fmt) {
  (void)fmt;
  c.align(4);
  u32 attributes;
  u8 uuid[16];
  c.read(&attributes, 4);
  c.read(uuid, 16);
  bool nil = true;
  for (int i = 0; i < 16; ++i) if (uuid[i]) nil = false;
  if (nil) {
    void* null_handle = nullptr;
    memcpy(mem, &null_handle, sizeof(null_handle));
    return;
  }
  std::lock_guard<std::mutex> lock(g_ndr_ctx_mu);
  for (auto* r : g_ndr_ctx_handles) {
    if (memcmp(r->uuid, uuid, 16) == 0) {
      memcpy(mem, &r, sizeof(r));
      return;
    }
  }
  auto* rec = new ndr_ctx_handle();
  memcpy(rec->uuid, uuid, 16);
  rec->attributes = attributes;
  g_ndr_ctx_handles.push_back(rec);
  memcpy(mem, &rec, sizeof(rec));
}

// ---- pointers -----------------------------------------------------------------
static void ndr_marshal_pointee(ndr_ctx& c, u8* pointee, const u8* fmt,
                                u8 simple, bool embedded) {
  if (simple) { ndr_marshal_simple(c, pointee, simple); return; }
  ndr_marshal(c, pointee, fmt, embedded);
}
static void ndr_marshal_pointer(ndr_ctx& c, u8* mem, const u8* fmt,
                                bool embedded) {
  u8 fc = fmt[0];
  u8 flags = fmt[1];
  u8 simple = 0;
  const u8* pointee_fmt = ndr_pointee_fmt(fmt, &simple);
  if (flags & 0x10) {  // FC_POINTER_DEREF: mem is the pointee itself
    if (fc != FC_RP) ndr_fail("pointer-deref non-ref pointer", fc);
    ndr_marshal_pointee(c, mem, pointee_fmt, simple, embedded);
    return;
  }
  void* ptr;
  memcpy(&ptr, mem, sizeof(ptr));
  if (fc == FC_RP) {
    if (!ptr) {
      trt_core_log("[rpcrt4] NDR ref pointer is null -> raise "
                   "RPC_X_NULL_REF_POINTER (1780)");
      sysx_RpcRaiseException(1780);
      abort();
    }
    ndr_marshal_pointee(c, (u8*)ptr, pointee_fmt, simple, embedded);
    return;
  }
  if (!ptr) { c.write_u32(0); return; }
  if (fc == FC_FP) {
    ndr_full_ptr_table* table = c.full_table();
    for (auto& e : table->entries) {
      if (e.ptr == ptr) { c.write_u32(e.id); return; }  // alias: ID only
    }
    u32 id = c.next_ref_id();
    table->entries.push_back({ptr, id});
    c.write_u32(id);
  } else {  // FC_UP / FC_OP
    c.write_u32(c.next_ref_id());
  }
  if (embedded) {
    // Referent deferred past the containing aggregate. Simple pointees
    // need a format byte that outlives the queue: use a static table.
    static const u8 kSimpleFmt[256] = {
        0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,
        24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,
        45,46,47,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63,64,65,
        66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,81,82,83,84,85,86,
        87,88,89,90,91,92,93,94,95,96,97,98,99,100,101,102,103,104,105,
        106,107,108,109,110,111,112,113,114,115,116,117,118,119,120,121,
        122,123,124,125,126,127,128,129,130,131,132,133,134,135,136,137,
        138,139,140,141,142,143,144,145,146,147,148,149,150,151,152,153,
        154,155,156,157,158,159,160,161,162,163,164,165,166,167,168,169,
        170,171,172,173,174,175,176,177,178,179,180,181,182,183,184,185,
        186,187,188,189,190,191,192,193,194,195,196,197,198,199,200,201,
        202,203,204,205,206,207,208,209,210,211,212,213,214,215,216,217,
        218,219,220,221,222,223,224,225,226,227,228,229,230,231,232,233,
        234,235,236,237,238,239,240,241,242,243,244,245,246,247,248,249,
        250,251,252,253,254,255};
    c.deferred.push_back({(u8*)ptr, simple ? &kSimpleFmt[simple]
                                            : pointee_fmt});
    return;
  }
  ndr_marshal_pointee(c, (u8*)ptr, pointee_fmt, simple, false);
}
static void ndr_unmarshal_pointee(ndr_ctx& c, u8* pointee, const u8* fmt,
                                  u8 simple, bool embedded) {
  if (simple) { ndr_unmarshal_simple(c, pointee, simple); return; }
  ndr_unmarshal(c, pointee, fmt, embedded, false);
}
static void ndr_unmarshal_pointer(ndr_ctx& c, u8* mem, const u8* fmt,
                                  bool embedded, bool must_alloc) {
  u8 fc = fmt[0];
  u8 flags = fmt[1];
  u8 simple = 0;
  const u8* pointee_fmt = ndr_pointee_fmt(fmt, &simple);
  if (flags & 0x10) {
    if (fc != FC_RP) ndr_fail("pointer-deref non-ref pointer", fc);
    ndr_unmarshal_pointee(c, mem, pointee_fmt, simple, embedded);
    return;
  }
  if (fc == FC_RP) {
    void* ptr;
    memcpy(&ptr, mem, sizeof(ptr));
    if (!ptr) {
      u32 size = simple ? ndr_simple_mem_size(simple)
                        : ndr_mem_size(c, pointee_fmt);
      if (pointee_fmt && ndr_is_conformant_string(pointee_fmt[0])) {
        // Allocation size comes from the wire max_count; handled by
        // string unmarshal with must_alloc on a temp slot.
        void* slot = nullptr;
        ndr_unmarshal(c, (u8*)&slot, pointee_fmt, embedded, true);
        memcpy(mem, &slot, sizeof(slot));
        return;
      }
      ptr = c.alloc(size ? size : 1);
      if (!ptr) ndr_fail("ref pointee allocation failed", fc);
      memcpy(mem, &ptr, sizeof(ptr));
    }
    ndr_unmarshal_pointee(c, (u8*)ptr, pointee_fmt, simple, embedded);
    return;
  }
  u32 id = c.read_u32();
  if (id == 0) {
    void* null_ptr = nullptr;
    memcpy(mem, &null_ptr, sizeof(null_ptr));
    return;
  }
  if (fc == FC_FP) {
    ndr_full_ptr_table* table = c.full_table();
    for (auto& e : table->entries) {
      if (e.id == id) {  // alias of an earlier referent
        memcpy(mem, &e.ptr, sizeof(e.ptr));
        return;
      }
    }
  }
  void* existing = nullptr;
  memcpy(&existing, mem, sizeof(existing));
  void* ptr = existing;
  bool allocated_here = false;
  if (!ptr || must_alloc) {
    if (pointee_fmt && (ndr_is_conformant_string(pointee_fmt[0]) ||
                        (pointee_fmt[0] >= FC_CARRAY &&
                         pointee_fmt[0] <= FC_BOGUS_ARRAY) ||
                        (pointee_fmt[0] >= FC_STRUCT &&
                         pointee_fmt[0] <= FC_BOGUS_STRUCT))) {
      // Allocation size comes from the wire counts, so unmarshal with
      // must_alloc through a slot (deferred past the aggregate when
      // embedded, with the destination slot fixed up on flush).
      if (fc == FC_FP && embedded)
        ndr_fail("full pointer to conformant aggregate embedded", fc);
      if (embedded) {
        void* null_ptr = nullptr;
        memcpy(mem, &null_ptr, sizeof(null_ptr));
        c.deferred.push_back({nullptr, pointee_fmt, (void**)mem});
      } else {
        void* slot = nullptr;
        ndr_unmarshal(c, (u8*)&slot, pointee_fmt, false, true);
        memcpy(mem, &slot, sizeof(slot));
        if (fc == FC_FP) c.full_table()->entries.push_back({slot, id});
      }
      return;
    }
    u32 size = simple ? ndr_simple_mem_size(simple)
                      : ndr_mem_size(c, pointee_fmt);
    ptr = c.alloc(size ? size : 1);
    if (!ptr) ndr_fail("pointee allocation failed", fc);
    allocated_here = true;
    memcpy(mem, &ptr, sizeof(ptr));
  }
  (void)allocated_here;
  if (fc == FC_FP) c.full_table()->entries.push_back({ptr, id});
  if (embedded) {
    static const u8 kSimpleFmt2[256] = {
        0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,
        24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,
        45,46,47,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63,64,65,
        66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,81,82,83,84,85,86,
        87,88,89,90,91,92,93,94,95,96,97,98,99,100,101,102,103,104,105,
        106,107,108,109,110,111,112,113,114,115,116,117,118,119,120,121,
        122,123,124,125,126,127,128,129,130,131,132,133,134,135,136,137,
        138,139,140,141,142,143,144,145,146,147,148,149,150,151,152,153,
        154,155,156,157,158,159,160,161,162,163,164,165,166,167,168,169,
        170,171,172,173,174,175,176,177,178,179,180,181,182,183,184,185,
        186,187,188,189,190,191,192,193,194,195,196,197,198,199,200,201,
        202,203,204,205,206,207,208,209,210,211,212,213,214,215,216,217,
        218,219,220,221,222,223,224,225,226,227,228,229,230,231,232,233,
        234,235,236,237,238,239,240,241,242,243,244,245,246,247,248,249,
        250,251,252,253,254,255};
    c.deferred.push_back({(u8*)ptr, simple ? &kSimpleFmt2[simple]
                                            : pointee_fmt});
    return;
  }
  ndr_unmarshal_pointee(c, (u8*)ptr, pointee_fmt, simple, false);
}

// ---- memory size / free -------------------------------------------------------
static u32 ndr_mem_size(ndr_ctx& c, const u8* fmt) {
  u8 fc = fmt[0];
  if (ndr_is_simple(fc)) return ndr_simple_mem_size(fc);
  if (fc >= FC_RP && fc <= FC_FP) return 8;
  if (fc >= FC_STRUCT && fc <= FC_CVSTRUCT) return ndr_rd16(fmt + 2);
  if (fc == FC_BOGUS_STRUCT) return ndr_rd16(fmt + 2);
  if (fc == FC_ENCAPSULATED_UNION)
    return (u32)(fmt[1] >> 4) + ndr_rd16(fmt + 2);
  if (fc == FC_NON_ENCAPSULATED_UNION) {
    const u8* size_at = fmt + 6 + ndr_rdi16(fmt + 6);
    return ndr_rd16(size_at);
  }
  if (ndr_is_string(fc))
    return ndr_is_conformant_string(fc)
               ? ndr_string_elem(fc)
               : (u32)ndr_rd16(fmt + 2) * ndr_string_elem(fc);
  if (fc >= FC_CARRAY && fc <= FC_BOGUS_ARRAY) {
    ndr_array_info ai;
    if (!ndr_parse_array(c, fmt, &ai)) return 0;
    u32 count = ai.fixed_count;
    if (ai.conformant) {
      u32 k;
      if (ai.conf_desc && ndr_corr_constant(ai.conf_desc, &k)) count = k;
      else if (c.m && c.m->max_count > 0) count = (u32)c.m->max_count;
    }
    return count * ai.elem_size;
  }
  if (fc == FC_BIND_CONTEXT) return 8;
  if (fc == FC_EMBEDDED_COMPLEX) return ndr_mem_size(c, ndr_embedded_fmt(fmt));
  return 0;
}
static void ndr_free_value(ndr_ctx& c, u8* mem, const u8* fmt) {
  if (!mem || !fmt) return;
  if (++c.depth > 64) ndr_fail("free recursion depth", fmt[0]);
  u8 fc = fmt[0];
  if (fc >= FC_RP && fc <= FC_FP) {
    u8 simple = 0;
    const u8* pointee_fmt = ndr_pointee_fmt(fmt, &simple);
    void* ptr;
    memcpy(&ptr, mem, sizeof(ptr));
    if (ptr && !simple) ndr_free_value(c, (u8*)ptr, pointee_fmt);
    if (ptr && fc != FC_RP) c.free_mem(ptr);
    void* null_ptr = nullptr;
    memcpy(mem, &null_ptr, sizeof(null_ptr));
  } else if (fc >= FC_STRUCT && fc <= FC_BOGUS_STRUCT) {
    // Walk members freeing embedded pointers (same layout walk as
    // marshal, without wire traffic).
    const u8* p = fmt + 4;
    bool conformant = (fc == FC_CSTRUCT || fc == FC_CPSTRUCT ||
                       fc == FC_CVSTRUCT);
    const u8* layout_at = nullptr;
    if (fc == FC_BOGUS_STRUCT) {
      u16 layout_off = ndr_rd16(fmt + 4);
      p = fmt + 6;
      if (layout_off) layout_at = fmt + 4 + layout_off;
    } else if (conformant) {
      p += (fc == FC_CVSTRUCT) ? 8 : 4;
    }
    if (fc == FC_PSTRUCT || fc == FC_CPSTRUCT) {
      const u8* q = p;
      while (q[0] != FC_END) {
        if (ndr_is_simple(q[0]) || q[0] == FC_POINTER ||
            (q[0] >= FC_STRUCTPAD1 && q[0] <= FC_STRUCTPAD7) ||
            (q[0] >= FC_ALIGNM_2 && q[0] <= FC_ALIGNM_8)) ++q;
        else if (q[0] == FC_EMBEDDED_COMPLEX) q += 4;
        else if (q[0] >= FC_RP && q[0] <= FC_FP) q += (q[1] & 0x08) ? 3 : 4;
        else break;
      }
      layout_at = q + 1;
    }
    std::vector<ndr_ptr_layout_entry> layout;
    if (layout_at) ndr_parse_ptr_layout(layout_at, &layout);
    size_t layout_idx = 0;
    u32 mem_off = 0;
    while (p[0] != FC_END) {
      u8 mfc = p[0];
      if (mfc >= FC_STRUCTPAD1 && mfc <= FC_STRUCTPAD7) {
        mem_off += (u32)(mfc - FC_STRUCTPAD1 + 1); ++p; continue;
      }
      if (mfc >= FC_ALIGNM_2 && mfc <= FC_ALIGNM_8) {
        u32 a = (mfc == FC_ALIGNM_2) ? 2 : (mfc == FC_ALIGNM_4) ? 4 : 8;
        mem_off = (mem_off + a - 1) & ~(a - 1); ++p; continue;
      }
      const u8* member_fmt = p;
      u32 member_size = 0, member_align = 1;
      if (ndr_is_simple(mfc)) {
        member_size = ndr_simple_mem_size(mfc); member_align = member_size;
        p += 1;
      } else if (mfc == FC_POINTER) {
        if (layout_idx < layout.size()) member_fmt = layout[layout_idx++].fmt;
        member_size = 8; member_align = 8; p += 1;
      } else if (mfc == FC_EMBEDDED_COMPLEX) {
        member_fmt = ndr_embedded_fmt(p);
        member_size = ndr_mem_size(c, member_fmt);
        member_align = ndr_member_align(c, member_fmt);
        p += 4;
      } else if (mfc >= FC_RP && mfc <= FC_FP) {
        member_size = 8; member_align = 8;
        p += (p[1] & 0x08) ? 3 : 4;
      } else if (ndr_is_string(mfc)) {
        member_size = ndr_is_conformant_string(mfc)
                          ? ndr_string_elem(mfc)
                          : (u32)ndr_rd16(p + 2) * ndr_string_elem(mfc);
        member_align = ndr_string_elem(mfc);
        p += ndr_is_conformant_string(mfc)
                 ? (p[1] == FC_STRING_SIZED ? 6 : 2) : 4;
      } else break;
      if (member_align > 1)
        mem_off = (mem_off + member_align - 1) & ~(member_align - 1);
      if (!ndr_is_simple(member_fmt[0]))
        ndr_free_value(c, mem + mem_off, member_fmt);
      mem_off += member_size;
    }
  } else if (fc >= FC_CARRAY && fc <= FC_BOGUS_ARRAY) {
    ndr_array_info ai;
    if (ndr_parse_array(c, fmt, &ai) && !ai.elem_simple) {
      u32 count = ai.fixed_count;
      if (ai.conformant && c.m && c.m->max_count > 0)
        count = (u32)c.m->max_count;
      for (u32 i = 0; i < count; ++i)
        ndr_free_value(c, mem + (u64)i * ai.elem_size, ai.elem_fmt);
    }
  }
  // Strings/scalars/unions: no owned sub-allocations to release here
  // (union arm freeing needs the discriminant; parked, documented).
  --c.depth;
}

// ---- dispatch -------------------------------------------------------------------
static void ndr_marshal(ndr_ctx& c, u8* mem, const u8* fmt, bool embedded) {
  if (!fmt) ndr_fail("marshal null format", 0);
  if (++c.depth > 128) ndr_fail("marshal recursion depth", fmt[0]);
  u8 fc = fmt[0];
  if (ndr_is_simple(fc)) ndr_marshal_simple(c, mem, fc);
  else if (fc >= FC_RP && fc <= FC_FP) ndr_marshal_pointer(c, mem, fmt, embedded);
  else if (fc >= FC_STRUCT && fc <= FC_BOGUS_STRUCT) ndr_marshal_struct(c, mem, fmt);
  else if (fc >= FC_CARRAY && fc <= FC_BOGUS_ARRAY) ndr_marshal_array(c, mem, fmt, false);
  else if (ndr_is_string(fc)) ndr_marshal_string(c, mem, fmt);
  else if (fc == FC_ENCAPSULATED_UNION || fc == FC_NON_ENCAPSULATED_UNION)
    ndr_marshal_union(c, mem, fmt);
  else if (fc == FC_BIND_CONTEXT) ndr_marshal_context(c, mem, fmt);
  else if (fc == FC_EMBEDDED_COMPLEX)
    ndr_marshal(c, mem, ndr_embedded_fmt(fmt), embedded);
  else ndr_fail("marshal type", fc);
  --c.depth;
}
static void ndr_unmarshal(ndr_ctx& c, u8* mem, const u8* fmt, bool embedded,
                          bool must_alloc) {
  if (!fmt) ndr_fail("unmarshal null format", 0);
  if (++c.depth > 128) ndr_fail("unmarshal recursion depth", fmt[0]);
  u8 fc = fmt[0];
  if (ndr_is_simple(fc)) ndr_unmarshal_simple(c, mem, fc);
  else if (fc >= FC_RP && fc <= FC_FP)
    ndr_unmarshal_pointer(c, mem, fmt, embedded, must_alloc);
  else if (fc >= FC_STRUCT && fc <= FC_BOGUS_STRUCT)
    ndr_unmarshal_struct(c, mem, fmt, must_alloc);
  else if (fc >= FC_CARRAY && fc <= FC_BOGUS_ARRAY)
    ndr_unmarshal_array(c, mem, fmt, must_alloc, false, 0);
  else if (ndr_is_string(fc)) ndr_unmarshal_string(c, mem, fmt, must_alloc);
  else if (fc == FC_ENCAPSULATED_UNION || fc == FC_NON_ENCAPSULATED_UNION)
    ndr_unmarshal_union(c, mem, fmt, must_alloc);
  else if (fc == FC_BIND_CONTEXT) ndr_unmarshal_context(c, mem, fmt);
  else if (fc == FC_EMBEDDED_COMPLEX)
    ndr_unmarshal(c, mem, ndr_embedded_fmt(fmt), embedded, must_alloc);
  else ndr_fail("unmarshal type", fc);
  --c.depth;
}

// ---- exported entry points ------------------------------------------------------
static ndr_ctx ndr_make_ctx(void* stub_msg, bool marshal) {
  ndr_ctx c;
  c.m = (ndr_stub_message*)stub_msg;
  c.marshal = marshal;
  if (!c.m) ndr_fail("null MIDL_STUB_MESSAGE", 0);
  return c;
}
static void ndr_entry_marshal(void* stub_msg, void* mem, const u8* fmt) {
  ndr_ctx c = ndr_make_ctx(stub_msg, true);
  if (!c.m->buffer || !c.m->buffer_end)
    ndr_fail("marshal with no buffer (NdrGetBuffer not called)", fmt ? fmt[0] : 0);
  ndr_marshal(c, (u8*)mem, fmt, false);
  ndr_flush_deferred(c, 0);
}
static void ndr_entry_unmarshal(void* stub_msg, void** mem, const u8* fmt,
                                u8 must_alloc) {
  ndr_ctx c = ndr_make_ctx(stub_msg, false);
  if (!c.m->buffer || !c.m->buffer_end)
    ndr_fail("unmarshal with no buffer", fmt ? fmt[0] : 0);
  // Real signature: ppMemory points at the memory (or pointer slot).
  ndr_unmarshal(c, (u8*)mem, fmt, false, must_alloc != 0);
  ndr_flush_deferred(c, 0);
}
static u32 ndr_entry_buffer_size(void* stub_msg, void* mem, const u8* fmt) {
  ndr_ctx c = ndr_make_ctx(stub_msg, true);
  c.count_only = true;
  // Alignment is relative to the eventual buffer start; stubs size from
  // a 8-aligned base, and BufferLength accounting in NdrGetBuffer keeps
  // the same base, so counting from 0 matches the marshal pass.
  c.counted = c.m->buffer_start && c.m->buffer
                  ? (u64)(c.m->buffer - c.m->buffer_start) : 0;
  u64 start = c.counted;
  ndr_marshal(c, (u8*)mem, fmt, false);
  ndr_flush_deferred(c, 0);
  u64 used = c.counted - start;
  c.m->buffer_length += (u32)used;
  return (u32)used;
}
static void ndr_entry_free(void* stub_msg, void* mem, const u8* fmt) {
  ndr_ctx c = ndr_make_ctx(stub_msg, false);
  ndr_free_value(c, (u8*)mem, fmt);
}

#define NDR_FAMILY(name)                                                     \
  static void TRT_STDCALL sysx_Ndr##name##Marshall(void* s, void* mem,       \
                                                   const u8* fmt) {          \
    ndr_entry_marshal(s, mem, fmt);                                          \
  }                                                                          \
  static void TRT_STDCALL sysx_Ndr##name##Unmarshall(void* s, void** mem,    \
                                                     const u8* fmt,          \
                                                     u8 must_alloc) {        \
    ndr_entry_unmarshal(s, mem, fmt, must_alloc);                            \
  }                                                                          \
  static u32 TRT_STDCALL sysx_Ndr##name##BufferSize(void* s, void* mem,      \
                                                    const u8* fmt) {         \
    return ndr_entry_buffer_size(s, mem, fmt);                               \
  }                                                                          \
  static void TRT_STDCALL sysx_Ndr##name##Free(void* s, void* mem,           \
                                               const u8* fmt) {              \
    ndr_entry_free(s, mem, fmt);                                             \
  }
NDR_FAMILY(Pointer)
NDR_FAMILY(ConformantString)
NDR_FAMILY(ConformantArray)
NDR_FAMILY(VaryingArray)
NDR_FAMILY(FixedArray)
NDR_FAMILY(Structure)
NDR_FAMILY(EncapsulatedUnion)
NDR_FAMILY(NonEncapsulatedUnion)
#undef NDR_FAMILY
static void TRT_STDCALL sysx_NdrSimpleTypeMarshall(void* s, void* mem,
                                                   u8 fc) {
  ndr_ctx c = ndr_make_ctx(s, true);
  ndr_marshal_simple(c, (u8*)mem, fc);
}
static void TRT_STDCALL sysx_NdrSimpleTypeUnmarshall(void* s, void* mem,
                                                     u8 fc) {
  ndr_ctx c = ndr_make_ctx(s, false);
  ndr_unmarshal_simple(c, (u8*)mem, fc);
}
static void TRT_STDCALL sysx_NdrContextHandleMarshall(void* s, void* mem,
                                                      const u8* fmt) {
  ndr_ctx c = ndr_make_ctx(s, true);
  ndr_marshal_context(c, (u8*)mem, fmt);
}
static void TRT_STDCALL sysx_NdrContextHandleUnmarshall(void* s, void* mem,
                                                        const u8* fmt) {
  ndr_ctx c = ndr_make_ctx(s, false);
  ndr_unmarshal_context(c, (u8*)mem, fmt);
}
static u32 TRT_STDCALL sysx_NdrContextHandleSize(void* s, const u8* fmt) {
  (void)s; (void)fmt;
  return 20;  // attributes + UUID
}
static void* TRT_STDCALL sysx_NdrAllocate(void* stub_msg, u64 size) {
  ndr_ctx c = ndr_make_ctx(stub_msg, true);
  void* p = c.alloc(size);
  if (!p) ndr_fail("NdrAllocate out of memory", 0);
  return p;
}
static void TRT_STDCALL sysx_NdrFree(void* stub_msg, void* mem) {
  ndr_ctx c = ndr_make_ctx(stub_msg, false);
  c.free_mem(mem);
}
static void* TRT_GUEST_ABI sysx_NdrOleAllocate(u64 size) {
  return malloc(size ? (size_t)size : 1);
}
static void TRT_GUEST_ABI sysx_NdrOleFree(void* p) { free(p); }
// RpcSs/RpcSm small-memory package: same caller-visible semantics as the
// heap here (one process, no per-call arena to reclaim separately).
static void* TRT_STDCALL sysx_RpcSsAllocate(u64 size) {
  return malloc(size ? (size_t)size : 1);
}
static void TRT_STDCALL sysx_RpcSsFree(void* p) { free(p); }
static void* TRT_STDCALL sysx_RpcSmAllocate(u64 size, int* status) {
  void* p = malloc(size ? (size_t)size : 1);
  if (status) *status = p ? 0 : 14;  // ERROR_OUTOFMEMORY
  return p;
}
static int TRT_STDCALL sysx_RpcSmFree(void* p) { free(p); return 0; }
static int TRT_STDCALL sysx_RpcSmClientFree(void* p) { free(p); return 0; }
static void TRT_STDCALL sysx_RpcSsDestroyClientContext(void** ctx) {
  if (ctx) *ctx = nullptr;
}

// ---- stub-message lifecycle -----------------------------------------------------
static void ndr_init_stub_message(ndr_stub_message* m, ndr_rpc_message* rpc,
                                  const ndr_stub_desc* desc, bool is_client) {
  void* saved_table = m->full_ptr_xlat_tables;
  memset(m, 0, sizeof(*m));
  m->rpc_msg = rpc;
  m->stub_desc = desc;
  m->is_client = is_client ? 1 : 0;
  m->full_ptr_ref_id = kNdrFirstRefId;
  if (desc) {
    m->pfn_allocate = desc->pfn_allocate;
    m->pfn_free = desc->pfn_free;
  }
  if (!m->pfn_allocate) m->pfn_allocate = (void*)&sysx_MIDL_user_allocate;
  if (!m->pfn_free) m->pfn_free = (void*)&sysx_MIDL_user_free;
  // A fresh call gets a fresh full-pointer table.
  delete (ndr_full_ptr_table*)saved_table;
  m->full_ptr_xlat_tables = nullptr;
  if (rpc && rpc->buffer) {
    m->buffer = (u8*)rpc->buffer;
    m->buffer_start = (u8*)rpc->buffer;
    m->buffer_end = (u8*)rpc->buffer + rpc->buffer_length;
    m->buffer_length = rpc->buffer_length;
  }
}
static void TRT_STDCALL sysx_NdrClientInitializeNew(void* stub_msg,
                                                    void* rpc_msg,
                                                    void* stub_desc,
                                                    u32 proc_num) {
  auto* rpc = (ndr_rpc_message*)rpc_msg;
  if (rpc) rpc->proc_num = proc_num;
  ndr_init_stub_message((ndr_stub_message*)stub_msg, rpc,
                        (const ndr_stub_desc*)stub_desc, true);
}
static void TRT_STDCALL sysx_NdrClientInitialize(void* stub_msg,
                                                 void* rpc_msg,
                                                 void* stub_desc,
                                                 u32 proc_num) {
  sysx_NdrClientInitializeNew(stub_msg, rpc_msg, stub_desc, proc_num);
}
static void TRT_STDCALL sysx_NdrServerInitializeNew(void* stub_msg,
                                                    void* rpc_msg,
                                                    void* stub_desc) {
  ndr_init_stub_message((ndr_stub_message*)stub_msg,
                        (ndr_rpc_message*)rpc_msg,
                        (const ndr_stub_desc*)stub_desc, false);
}
static void TRT_STDCALL sysx_NdrServerInitialize(void* stub_msg,
                                                 void* rpc_msg,
                                                 void* stub_desc) {
  sysx_NdrServerInitializeNew(stub_msg, rpc_msg, stub_desc);
}
static void TRT_STDCALL sysx_NdrServerInitializeUnmarshall(void* stub_msg,
                                                           void* rpc_msg,
                                                           void* stub_desc) {
  sysx_NdrServerInitializeNew(stub_msg, rpc_msg, stub_desc);
}
static void TRT_STDCALL sysx_NdrServerInitializeMarshall(void* stub_msg,
                                                         void* rpc_msg,
                                                         void* stub_desc) {
  auto* m = (ndr_stub_message*)stub_msg;
  auto* rpc = (ndr_rpc_message*)rpc_msg;
  // Marshalling the reply: keep the descriptor, allocate a fresh buffer
  // sized by the BufferSize pass the stub already ran.
  u32 needed = m->buffer_length;
  const ndr_stub_desc* desc = (const ndr_stub_desc*)stub_desc;
  ndr_init_stub_message(m, rpc, desc, false);
  if (needed) {
    m->buffer_start = (u8*)malloc(needed);
    if (!m->buffer_start) ndr_fail("server reply buffer allocation", 0);
    m->buffer = m->buffer_start;
    m->buffer_end = m->buffer_start + needed;
    m->buffer_length = needed;
    if (rpc) {
      rpc->buffer = m->buffer_start;
      rpc->buffer_length = needed;
    }
  }
}
static u8* TRT_STDCALL sysx_NdrGetBuffer(void* stub_msg, u32 buffer_length,
                                         void* handle) {
  auto* m = (ndr_stub_message*)stub_msg;
  if (!m) ndr_fail("NdrGetBuffer null stub message", 0);
  if (buffer_length == 0) buffer_length = 8;
  u8* buf = (u8*)malloc(buffer_length);
  if (!buf) ndr_fail("NdrGetBuffer out of memory", 0);
  m->buffer = buf;
  m->buffer_start = buf;
  m->buffer_end = buf + buffer_length;
  m->buffer_length = buffer_length;
  m->saved_handle = handle;
  if (m->rpc_msg) {
    m->rpc_msg->buffer = buf;
    m->rpc_msg->buffer_length = buffer_length;
    m->rpc_msg->handle = handle;
    m->rpc_msg->data_representation = 0x10;  // little-endian, IEEE, ASCII
  }
  return buf;
}
static u8* TRT_STDCALL sysx_NdrNsGetBuffer(void* stub_msg,
                                           u32 buffer_length,
                                           void* handle) {
  return sysx_NdrGetBuffer(stub_msg, buffer_length, handle);
}
static void TRT_STDCALL sysx_NdrFreeBuffer(void* stub_msg) {
  auto* m = (ndr_stub_message*)stub_msg;
  if (!m) return;
  if (m->is_client && m->buffer_start) free(m->buffer_start);
  m->buffer = m->buffer_start = m->buffer_end = nullptr;
  m->buffer_length = 0;
  if (m->rpc_msg) {
    m->rpc_msg->buffer = nullptr;
    m->rpc_msg->buffer_length = 0;
  }
  delete (ndr_full_ptr_table*)m->full_ptr_xlat_tables;
  m->full_ptr_xlat_tables = nullptr;
}
static void TRT_STDCALL sysx_NdrSendReceive(void* stub_msg, u8* buffer_end) {
  (void)stub_msg; (void)buffer_end;
  // The marshalling above is real, but there is no RPC server, endpoint
  // mapper, or second process to receive the call in Dev Mode. Raise
  // exactly like a failed call on Windows; never fake a reply buffer.
  static std::atomic<bool> logged{false};
  sysx_rpc_log_once(logged,
      "[rpcrt4] NdrSendReceive -> raise RPC_S_SERVER_UNAVAILABLE "
      "(1722): no RPC server / endpoint mapper in Dev Mode");
  sysx_RpcRaiseException(1722);
  abort();
}
static void TRT_STDCALL sysx_NdrNsSendReceive(void* stub_msg, u8* buffer_end,
                                              int* status) {
  (void)stub_msg; (void)buffer_end;
  if (status) *status = 1722;
  static std::atomic<bool> logged{false};
  sysx_rpc_log_once(logged,
      "[rpcrt4] NdrNsSendReceive -> RPC_S_SERVER_UNAVAILABLE (1722): "
      "no RPC server / endpoint mapper in Dev Mode");
}
static void TRT_STDCALL sysx_NdrConvert(void* stub_msg, const u8* fmt) {
  auto* m = (ndr_stub_message*)stub_msg;
  (void)fmt;
  u32 rep = (m && m->rpc_msg) ? m->rpc_msg->data_representation : 0x10;
  if ((rep & 0xf0) == 0x10) return;  // native little-endian: no conversion
  ndr_fail("NdrConvert non-native data representation unsupported", 0);
}
static void TRT_STDCALL sysx_NdrClearOutParameters(void* stub_msg,
                                                   const u8* fmt,
                                                   void* mem) {
  (void)stub_msg; (void)fmt; (void)mem;
  static std::atomic<bool> logged{false};
  sysx_rpc_log_once(logged,
      "[rpcrt4] NdrClearOutParameters parked: proc-format walk not "
      "implemented, out parameters left untouched (not faked)");
}

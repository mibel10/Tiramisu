// tiramisu/src/trt/bridge_msxml.cpp
// MSXML bridge: msxml3.dll / msxml6.dll / msxml.dll.
//
// Why: older strategy/sim/RTS titles parse config and save data through
// CLSID_DOMDocument. The matrix audit (2026-12-22, R4) found MSXML absent and
// no XML parser anywhere in src/, so CoCreateInstance either failed or (worse,
// pre-R1) synthesized a universal COM object that fake-succeeded every call.
//
// What is REAL: a small well-formedness-checking XML parser (elements,
// attributes, text, CDATA, comments, PIs, DOCTYPE skipped, predefined +
// numeric entities, UTF-8/UTF-16/ISO-8859-1/Windows-1252 input) and the
// IXMLDOMDocument / IXMLDOMDocument2 / IXMLDOMNode / IXMLDOMElement /
// IXMLDOMNodeList / IXMLDOMNamedNodeMap / IXMLDOMAttribute /
// IXMLDOMText/Comment/CDATASection/ProcessingInstruction /
// IXMLDOMParseError vtable surface games use: load/loadXML/save,
// documentElement, createElement/createTextNode/..., appendChild/
// insertBefore/removeChild/replaceChild/cloneNode, get_text/put_text,
// get_xml, getElementsByTagName, and selectNodes/selectSingleNode over an
// XPath subset (absolute/relative paths, // descendant, *, node(), @attr,
// text(), [n], [@a], [@a='v'], [child], [child='text'], | union).
//
// XSLT 1.0 core (bridge_msxml_xslt.inc): transformNode /
// transformNodeToObject + IXSLTemplate/IXSLProcessor with a real
// template/XPath engine; unsupported constructs fail the transform
// named, never partial output. See the .inc header for the exact subset.
//
// What is NOT (named failure, never fake success):
// XSD/DTD validation (validate, putref_schemas), IDispatch late binding
// (Invoke/GetIDsOfNames/GetTypeInfo), IXMLDOMImplementation, document
// fragments, entity references, nodeFromID, event sinks
// (onreadystatechange/...), get__newEnum enumerators, load() from IStream or
// http(s) URL, custom DOCTYPE entities, namespace resolution (xmlns attrs
// are plain attributes; get_namespaceURI returns NULL), XPath beyond the
// subset above (functions, other axes, operators) -> E_FAIL named.
// XMLHTTP/SAX/XMLReader CLSIDs are not registered at all: REGDB_E_CLASSNOTREG.
//
// Documented deviations from MSXML:
//  - SelectionLanguage defaults to "XPath" (MSXML defaults to XSLPattern,
//    which we do not implement; asking for it fails named).
//  - IXMLDOMNodeList is a snapshot, not a live view (NamedNodeMap is live).
//  - parseError errorCode values are Tiramisu-local negative codes; the
//    reason string + line/column carry the real information.
//  - load() is always synchronous; get_async reports the stored flag.
//  - XSLT source whitespace: the DOM strips whitespace-only text unless
//    preserveWhiteSpace=true was set before load, so exact XSLT source
//    whitespace needs preserveWhiteSpace on the source document (the
//    stylesheet side always applies XSLT whitespace stripping itself).
//  - A failed load clears the previous tree (that part matches MSXML).
#include "bridge_msxml.h"
#include "bridge_ole.h"
#include "thunk.h"
#include "trt.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
// Guest kernel32 file IO (bridge_kernel32.cpp), for load()/save().
void* TRT_STDCALL trt_CreateFileW(const u16* name, u32 access, u32 share,
                                  void* sec, u32 creation, u32 flags,
                                  void* tmpl);
int TRT_STDCALL trt_ReadFile(void* h, void* buf, u32 bytes, u32* read,
                             void* overlapped);
int TRT_STDCALL trt_WriteFile(void* h, const void* buf, u32 bytes,
                              u32* written, void* overlapped);
int TRT_STDCALL trt_CloseHandle(void* h);
u32 TRT_STDCALL trt_GetFileSize(void* h, u32* high);
}

namespace {

// ---- HRESULTs / constants ----
constexpr int S_OK_ = 0;
constexpr int S_FALSE_ = 1;
constexpr int E_NOTIMPL_ = (int)0x80004001;
constexpr int E_NOINTERFACE_ = (int)0x80004002;
constexpr int E_FAIL_ = (int)0x80004005;
constexpr int E_INVALIDARG_ = (int)0x80070057;
constexpr int E_OUTOFMEMORY_ = (int)0x8007000E;
constexpr int REGDB_E_CLASSNOTREG_ = (int)0x80040154;
constexpr int CLASS_E_NOAGGREGATION_ = (int)0x80040110;

constexpr u16 VT_EMPTY_ = 0;
constexpr u16 VT_NULL_ = 1;
constexpr u16 VT_I4_ = 3;
constexpr u16 VT_BSTR_ = 8;
constexpr u16 VT_BOOL_ = 11;
constexpr u16 VT_UNKNOWN_ = 13;
constexpr i16 VARIANT_TRUE_ = -1;
constexpr i16 VARIANT_FALSE_ = 0;

// DOMNodeType
constexpr int NODE_ELEMENT = 1;
constexpr int NODE_ATTRIBUTE = 2;
constexpr int NODE_TEXT = 3;
constexpr int NODE_CDATA = 4;
constexpr int NODE_PI = 7;
constexpr int NODE_COMMENT = 8;
constexpr int NODE_DOCUMENT = 9;
constexpr int NODE_DOCTYPE = 10;

void log_line(const std::string& s) { trt_core_log(s.c_str()); }

int notimpl(const char* what) {
  log_line(std::string("msxml: ") + what + " -> E_NOTIMPL");
  return E_NOTIMPL_;
}

// ---- GUIDs (memory byte order: u32 LE, u16 LE, u16 LE, 8 bytes as written) ----
#define GUID_BYTES(a, b, c, d, e, f, g, h, i, j, k)                          \
  {                                                                           \
    (u8)((a) & 0xFF), (u8)(((a) >> 8) & 0xFF), (u8)(((a) >> 16) & 0xFF),      \
        (u8)(((a) >> 24) & 0xFF), (u8)((b) & 0xFF), (u8)(((b) >> 8) & 0xFF), \
        (u8)((c) & 0xFF), (u8)(((c) >> 8) & 0xFF), (u8)(d), (u8)(e),         \
        (u8)(f), (u8)(g), (u8)(h), (u8)(i), (u8)(j), (u8)(k)                  \
  }
constexpr u8 k_iid_iunknown[16] =
    GUID_BYTES(0x00000000, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00,
               0x00, 0x46);
constexpr u8 k_iid_idispatch[16] =
    GUID_BYTES(0x00020400, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00,
               0x00, 0x46);
constexpr u8 k_iid_node[16] =
    GUID_BYTES(0x2933BF80, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_document[16] =
    GUID_BYTES(0x2933BF81, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_element[16] =
    GUID_BYTES(0x2933BF82, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_nodelist[16] =
    GUID_BYTES(0x2933BF83, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_namednodemap[16] =
    GUID_BYTES(0x2933BF84, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_attribute[16] =
    GUID_BYTES(0x2933BF85, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_pi[16] =
    GUID_BYTES(0x2933BF8B, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_text[16] =
    GUID_BYTES(0x2933BF8C, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_comment[16] =
    GUID_BYTES(0x2933BF8D, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_cdata[16] =
    GUID_BYTES(0x2933BF8E, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_parseerror[16] =
    GUID_BYTES(0x2933BF90, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_document2[16] =
    GUID_BYTES(0x2933BF91, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_xslprocessor[16] =
    GUID_BYTES(0x2933BF92, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_xsltemplate[16] =
    GUID_BYTES(0x2933BF93, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_iid_classfactory[16] =
    GUID_BYTES(0x00000001, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00,
               0x00, 0x46);

// CLSIDs verified against Microsoft's MSXML GUID/ProgID tables
// (3.0/4.0/6.0). The pre-XSLT lane had DOMDocument30/40 wrong
// (F5078F31 / 88D96A04 are not MSXML classes) and FreeThreaded60 /
// XSLTemplate* missing; those bogus GUIDs are no longer registered.
constexpr u8 k_clsid_domdocument[16] =  // version-independent (3.0)
    GUID_BYTES(0xF6D90F11, 0x9C73, 0x11D3, 0xB3, 0x2E, 0x00, 0xC0, 0x4F, 0x99,
               0x0B, 0xB4);
constexpr u8 k_clsid_domdocument30[16] =
    GUID_BYTES(0xF5078F32, 0xC551, 0x11D3, 0x89, 0xB9, 0x00, 0x00, 0xF8, 0x1F,
               0xE2, 0x21);
constexpr u8 k_clsid_domdocument40[16] =
    GUID_BYTES(0x88D969C0, 0xF192, 0x11D4, 0xA6, 0x5F, 0x00, 0x40, 0x96, 0x32,
               0x51, 0xE5);
constexpr u8 k_clsid_domdocument60[16] =
    GUID_BYTES(0x88D96A05, 0xF192, 0x11D4, 0xA6, 0x5F, 0x00, 0x40, 0x96, 0x32,
               0x51, 0xE5);
constexpr u8 k_clsid_freethreaded[16] =  // version-independent (3.0)
    GUID_BYTES(0xF6D90F12, 0x9C73, 0x11D3, 0xB3, 0x2E, 0x00, 0xC0, 0x4F, 0x99,
               0x0B, 0xB4);
constexpr u8 k_clsid_freethreaded30[16] =
    GUID_BYTES(0xF5078F33, 0xC551, 0x11D3, 0x89, 0xB9, 0x00, 0x00, 0xF8, 0x1F,
               0xE2, 0x21);
constexpr u8 k_clsid_freethreaded40[16] =
    GUID_BYTES(0x88D969C1, 0xF192, 0x11D4, 0xA6, 0x5F, 0x00, 0x40, 0x96, 0x32,
               0x51, 0xE5);
constexpr u8 k_clsid_freethreaded60[16] =
    GUID_BYTES(0x88D96A06, 0xF192, 0x11D4, 0xA6, 0x5F, 0x00, 0x40, 0x96, 0x32,
               0x51, 0xE5);
constexpr u8 k_clsid_xsltemplate[16] =  // version-independent (3.0)
    GUID_BYTES(0x2933BF94, 0x7B36, 0x11D2, 0xB2, 0x0E, 0x00, 0xC0, 0x4F, 0x98,
               0x3E, 0x60);
constexpr u8 k_clsid_xsltemplate30[16] =
    GUID_BYTES(0xF5078F36, 0xC551, 0x11D3, 0x89, 0xB9, 0x00, 0x00, 0xF8, 0x1F,
               0xE2, 0x21);
constexpr u8 k_clsid_xsltemplate40[16] =
    GUID_BYTES(0x88D969C3, 0xF192, 0x11D4, 0xA6, 0x5F, 0x00, 0x40, 0x96, 0x32,
               0x51, 0xE5);
constexpr u8 k_clsid_xsltemplate60[16] =
    GUID_BYTES(0x88D96A08, 0xF192, 0x11D4, 0xA6, 0x5F, 0x00, 0x40, 0x96, 0x32,
               0x51, 0xE5);

bool guid_eq(const void* a, const u8* b) {
  return a && memcmp(a, b, 16) == 0;
}

// ---- UTF-8 <-> UTF-16 ----
void utf8_append_cp(std::string& out, u32 cp) {
  if (cp < 0x80) {
    out += (char)cp;
  } else if (cp < 0x800) {
    out += (char)(0xC0 | (cp >> 6));
    out += (char)(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += (char)(0xE0 | (cp >> 12));
    out += (char)(0x80 | ((cp >> 6) & 0x3F));
    out += (char)(0x80 | (cp & 0x3F));
  } else {
    out += (char)(0xF0 | (cp >> 18));
    out += (char)(0x80 | ((cp >> 12) & 0x3F));
    out += (char)(0x80 | ((cp >> 6) & 0x3F));
    out += (char)(0x80 | (cp & 0x3F));
  }
}

// Decode one UTF-8 codepoint; returns bytes consumed (0 on invalid).
size_t utf8_decode(const std::string& s, size_t pos, u32* cp) {
  const u8* p = (const u8*)s.data() + pos;
  size_t rem = s.size() - pos;
  if (!rem) return 0;
  if (p[0] < 0x80) { *cp = p[0]; return 1; }
  int n = (p[0] & 0xE0) == 0xC0 ? 2 : (p[0] & 0xF0) == 0xE0 ? 3
          : (p[0] & 0xF8) == 0xF0 ? 4 : 0;
  if (!n || rem < (size_t)n) return 0;
  u32 v = p[0] & (0x7F >> n);
  for (int i = 1; i < n; ++i) {
    if ((p[i] & 0xC0) != 0x80) return 0;
    v = (v << 6) | (p[i] & 0x3F);
  }
  *cp = v;
  return (size_t)n;
}

std::vector<u16> utf8_to_utf16(const std::string& s) {
  std::vector<u16> out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    u32 cp = 0xFFFD;
    size_t n = utf8_decode(s, i, &cp);
    if (!n) { ++i; cp = 0xFFFD; }
    else i += n;
    if (cp < 0x10000) {
      out.push_back((u16)cp);
    } else {
      cp -= 0x10000;
      out.push_back((u16)(0xD800 + (cp >> 10)));
      out.push_back((u16)(0xDC00 + (cp & 0x3FF)));
    }
  }
  return out;
}

std::string utf16_to_utf8(const u16* s, size_t chars) {
  std::string out;
  for (size_t i = 0; i < chars; ++i) {
    u32 cp = s[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < chars && s[i + 1] >= 0xDC00 &&
        s[i + 1] <= 0xDFFF) {
      cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i + 1] - 0xDC00);
      ++i;
    }
    utf8_append_cp(out, cp);
  }
  return out;
}

// ---- BSTR (same layout as bridge_ole.cpp: [u32 byte len][chars][0]) ----
u16* bstr_from_utf8(const std::string& s) {
  std::vector<u16> w = utf8_to_utf16(s);
  u8* raw = (u8*)malloc((w.size() + 1) * 2 + 4);
  if (!raw) return nullptr;
  *(u32*)raw = (u32)(w.size() * 2);
  u16* str = (u16*)(raw + 4);
  if (!w.empty()) memcpy(str, w.data(), w.size() * 2);
  str[w.size()] = 0;
  return str;
}

std::string utf8_from_bstr(const u16* b) {
  if (!b) return std::string();
  u32 bytes = *(const u32*)((const u8*)b - 4);
  // Sanity: a real BSTR prefix is even and bounded. If it looks bogus the
  // caller handed us a plain wide string; fall back to NUL scan (bounded).
  if (bytes & 1 || bytes > 256u * 1024 * 1024) {
    size_t n = 0;
    while (n < 16u * 1024 * 1024 && b[n]) ++n;
    return utf16_to_utf8(b, n);
  }
  return utf16_to_utf8(b, bytes / 2);
}


// ---- VARIANT (x64: vt + 3 reserved u16, value at offset 8, 24 bytes) ----
struct Variant {
  u16 vt;
  u16 r1, r2, r3;
  union {
    i16 boolVal;
    i32 lVal;
    u16* bstrVal;
    void* ptr;
    u64 raw;
  };
  u64 pad;
};

void var_set_null(Variant* v) {
  memset(v, 0, sizeof(*v));
  v->vt = VT_NULL_;
}
void var_set_bstr(Variant* v, const std::string& s) {
  memset(v, 0, sizeof(*v));
  v->vt = VT_BSTR_;
  v->bstrVal = bstr_from_utf8(s);
}

// String value of a VARIANT for put_* paths. False = unsupported type.
bool var_to_utf8(const Variant* v, std::string* out) {
  if (!v) return false;
  switch (v->vt) {
    case VT_BSTR_: *out = utf8_from_bstr(v->bstrVal); return true;
    case VT_I4_: *out = std::to_string(v->lVal); return true;
    case VT_BOOL_: *out = v->boolVal ? "true" : "false"; return true;
    case VT_EMPTY_:
    case VT_NULL_: out->clear(); return true;
    default: return false;
  }
}

bool ieq(const std::string& a, const char* b) {
  size_t n = strlen(b);
  if (a.size() != n) return false;
  for (size_t i = 0; i < n; ++i) {
    char x = a[i], y = b[i];
    if (x >= 'A' && x <= 'Z') x += 32;
    if (y >= 'A' && y <= 'Z') y += 32;
    if (x != y) return false;
  }
  return true;
}

std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' ||
                   s[b - 1] == '\n')) --b;
  return s.substr(a, b - a);
}

// ---- tree ----
struct DocState;
struct XmlNode {
  int type = NODE_ELEMENT;
  std::string name;   // element/attribute/pi/doctype name
  std::string value;  // text/cdata/comment/pi data
  std::vector<std::pair<std::string, std::string>> attrs;  // element only
  std::vector<std::shared_ptr<XmlNode>> children;
  std::weak_ptr<XmlNode> parent;
  std::shared_ptr<DocState> doc;
  bool raw_text = false;  // XSLT disable-output-escaping text
};

struct ParseErrorInfo {
  long code = 0;  // 0 = no error; else Tiramisu-local negative code
  std::string reason;
  std::string src_text;
  long line = 0;
  long col = 0;
  long filepos = 0;
};

struct DocState {
  std::shared_ptr<XmlNode> document;  // NODE_DOCUMENT node (stable identity)
  std::string decl;                   // "<?xml ...?>" if parsed, else empty
  std::string url;                    // last load() filename
  bool preserve_ws = false;
  bool async = true;             // stored only; load is synchronous
  bool validate_on_parse = true;
  bool resolve_externals = true;
  bool prohibit_dtd = false;
  std::string sel_language = "XPath";  // deviation: MSXML default XSLPattern
  std::string sel_namespaces;
  ParseErrorInfo err;
  bool logged_no_validate = false;
  bool logged_no_async = false;
  bool logged_no_externals = false;
  bool logged_no_ns = false;
};

std::shared_ptr<XmlNode> make_node(int type, const std::string& name,
                                   const std::string& value,
                                   const std::shared_ptr<DocState>& doc) {
  auto n = std::make_shared<XmlNode>();
  n->type = type;
  n->name = name;
  n->value = value;
  n->doc = doc;
  return n;
}

void set_doc_recursive(const std::shared_ptr<XmlNode>& n,
                       const std::shared_ptr<DocState>& doc) {
  n->doc = doc;
  for (auto& c : n->children) set_doc_recursive(c, doc);
}

void detach(const std::shared_ptr<XmlNode>& n) {
  if (auto p = n->parent.lock()) {
    auto& v = p->children;
    for (size_t i = 0; i < v.size(); ++i)
      if (v[i] == n) { v.erase(v.begin() + (long)i); break; }
  }
  n->parent.reset();
}

bool is_ancestor(const std::shared_ptr<XmlNode>& maybe_anc,
                 const std::shared_ptr<XmlNode>& n) {
  for (auto p = n->parent.lock(); p; p = p->parent.lock())
    if (p == maybe_anc) return true;
  return false;
}

std::shared_ptr<XmlNode> clone_tree(const std::shared_ptr<XmlNode>& n, bool deep) {
  auto c = make_node(n->type, n->name, n->value, n->doc);
  c->attrs = n->attrs;
  c->raw_text = n->raw_text;
  if (deep) {
    for (auto& ch : n->children) {
      auto cc = clone_tree(ch, true);
      cc->parent = c;
      c->children.push_back(cc);
    }
  }
  return c;
}

const std::string* find_attr(const XmlNode& el, const std::string& name) {
  for (auto& a : el.attrs)
    if (a.first == name) return &a.second;
  return nullptr;
}
void set_attr(XmlNode& el, const std::string& name, const std::string& value) {
  for (auto& a : el.attrs)
    if (a.first == name) { a.second = value; return; }
  el.attrs.emplace_back(name, value);
}
bool remove_attr(XmlNode& el, const std::string& name) {
  for (size_t i = 0; i < el.attrs.size(); ++i)
    if (el.attrs[i].first == name) {
      el.attrs.erase(el.attrs.begin() + (long)i);
      return true;
    }
  return false;
}

// ---- parser ----
struct Parser {
  std::string s;  // UTF-8 input
  size_t pos = 0;
  bool preserve_ws = false;
  bool prohibit_dtd = false;
  ParseErrorInfo err;
  std::string decl;

  bool fail(long code, const std::string& reason, size_t at) {
    err.code = code;
    err.reason = reason;
    err.filepos = (long)at;
    long line = 1;
    size_t line_start = 0;
    for (size_t i = 0; i < at && i < s.size(); ++i)
      if (s[i] == '\n') { ++line; line_start = i + 1; }
    err.line = line;
    // column in characters, not bytes
    long col = 1;
    for (size_t i = line_start; i < at && i < s.size();) {
      u32 cp;
      size_t n = utf8_decode(s, i, &cp);
      i += n ? n : 1;
      ++col;
    }
    err.col = col;
    size_t line_end = s.find('\n', line_start);
    if (line_end == std::string::npos) line_end = s.size();
    err.src_text = s.substr(line_start, line_end - line_start);
    if (!err.src_text.empty() && err.src_text.back() == '\r')
      err.src_text.pop_back();
    if (err.src_text.size() > 256) err.src_text.resize(256);
    return false;
  }
  bool fail(long code, const std::string& reason) { return fail(code, reason, pos); }

  bool eof() const { return pos >= s.size(); }
  bool starts(const char* p) const {
    size_t n = strlen(p);
    return pos + n <= s.size() && s.compare(pos, n, p) == 0;
  }
  void skip_ws() {
    while (!eof() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' ||
                      s[pos] == '\n'))
      ++pos;
  }
  static bool name_start(u8 c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
           c == ':' || c >= 0x80;
  }
  static bool name_char(u8 c) {
    return name_start(c) || (c >= '0' && c <= '9') || c == '-' || c == '.';
  }
  bool parse_name(std::string* out) {
    if (eof() || !name_start((u8)s[pos])) return false;
    size_t start = pos++;
    while (!eof() && name_char((u8)s[pos])) ++pos;
    *out = s.substr(start, pos - start);
    return true;
  }

  // Decode entities in s[begin,end). attr=true applies attribute-value
  // normalization (literal tab/newline/CR -> space).
  bool decode_entities(size_t begin, size_t end, bool attr, std::string* out) {
    out->clear();
    size_t i = begin;
    while (i < end) {
      char c = s[i];
      if (c == '&') {
        size_t semi = s.find(';', i);
        if (semi == std::string::npos || semi >= end || semi - i > 12)
          return fail(-1003, "unterminated entity reference", i);
        std::string ent = s.substr(i + 1, semi - i - 1);
        if (ent == "lt") *out += '<';
        else if (ent == "gt") *out += '>';
        else if (ent == "amp") *out += '&';
        else if (ent == "quot") *out += '"';
        else if (ent == "apos") *out += '\'';
        else if (!ent.empty() && ent[0] == '#') {
          char* endp = nullptr;
          long cp;
          if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X'))
            cp = strtol(ent.c_str() + 2, &endp, 16);
          else
            cp = strtol(ent.c_str() + 1, &endp, 10);
          if (!endp || *endp || cp <= 0 || cp > 0x10FFFF ||
              (cp >= 0xD800 && cp <= 0xDFFF))
            return fail(-1003, "invalid character reference '&" + ent + ";'", i);
          utf8_append_cp(*out, (u32)cp);
        } else {
          return fail(-1003,
                      "undefined entity '&" + ent +
                          ";' (custom DOCTYPE entities are not expanded)",
                      i);
        }
        i = semi + 1;
      } else if (c == '\r') {
        // CR / CRLF normalize to LF (text) or space (attribute)
        *out += attr ? ' ' : '\n';
        ++i;
        if (i < end && s[i] == '\n') ++i;
      } else if (attr && (c == '\t' || c == '\n')) {
        *out += ' ';
        ++i;
      } else {
        *out += c;
        ++i;
      }
    }
    return true;
  }

  bool parse_comment(std::shared_ptr<XmlNode>* out,
                     const std::shared_ptr<DocState>& doc) {
    size_t start = pos;
    pos += 4;  // <!--
    size_t end = s.find("-->", pos);
    if (end == std::string::npos) return fail(-1002, "unclosed comment", start);
    std::string body = s.substr(pos, end - pos);
    if (body.find("--") != std::string::npos)
      return fail(-1010, "'--' inside comment", start);
    pos = end + 3;
    *out = make_node(NODE_COMMENT, "", body, doc);
    return true;
  }

  bool parse_pi(std::shared_ptr<XmlNode>* out,
                const std::shared_ptr<DocState>& doc, bool* is_decl) {
    size_t start = pos;
    pos += 2;  // <?
    std::string target;
    if (!parse_name(&target)) return fail(-1010, "invalid processing instruction", start);
    size_t data_begin = pos;
    if (!eof() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' ||
                   s[pos] == '\n')) {
      skip_ws();
      data_begin = pos;
    }
    size_t end = s.find("?>", pos);
    if (end == std::string::npos)
      return fail(-1002, "unclosed processing instruction", start);
    std::string data = s.substr(data_begin, end - data_begin);
    pos = end + 2;
    *is_decl = ieq(target, "xml");
    if (*is_decl) {
      decl = s.substr(start, pos - start);
      *out = nullptr;
      return true;
    }
    *out = make_node(NODE_PI, target, data, doc);
    return true;
  }

  bool parse_doctype(std::shared_ptr<XmlNode>* out,
                     const std::shared_ptr<DocState>& doc) {
    size_t start = pos;
    if (prohibit_dtd)
      return fail(-1011, "DOCTYPE prohibited by ProhibitDTD property", start);
    pos += 9;  // <!DOCTYPE
    skip_ws();
    std::string name;
    if (!parse_name(&name)) return fail(-1010, "invalid DOCTYPE", start);
    // Skip to matching '>' honoring [ internal subset ] and quotes.
    int bracket = 0;
    char quote = 0;
    while (!eof()) {
      char c = s[pos++];
      if (quote) {
        if (c == quote) quote = 0;
      } else if (c == '"' || c == '\'') quote = c;
      else if (c == '[') ++bracket;
      else if (c == ']') { if (bracket) --bracket; }
      else if (c == '>' && !bracket) {
        *out = make_node(NODE_DOCTYPE, name, "", doc);
        return true;
      }
    }
    return fail(-1002, "unclosed DOCTYPE", start);
  }

  bool parse_cdata(std::shared_ptr<XmlNode>* out,
                   const std::shared_ptr<DocState>& doc) {
    size_t start = pos;
    pos += 9;  // <![CDATA[
    size_t end = s.find("]]>", pos);
    if (end == std::string::npos)
      return fail(-1002, "unclosed CDATA section", start);
    std::string body;
    // CR normalization still applies inside CDATA.
    for (size_t i = pos; i < end; ++i) {
      if (s[i] == '\r') {
        body += '\n';
        if (i + 1 < end && s[i + 1] == '\n') ++i;
      } else body += s[i];
    }
    pos = end + 3;
    *out = make_node(NODE_CDATA, "", body, doc);
    return true;
  }

  bool parse_element(std::shared_ptr<XmlNode>* out,
                     const std::shared_ptr<DocState>& doc, int depth) {
    size_t start = pos;
    if (depth > 512) return fail(-1012, "element nesting deeper than 512", start);
    ++pos;  // <
    std::string name;
    if (!parse_name(&name)) return fail(-1010, "invalid element name", start);
    auto el = make_node(NODE_ELEMENT, name, "", doc);
    // attributes / tag close
    for (;;) {
      size_t before_ws = pos;
      skip_ws();
      if (eof()) return fail(-1002, "unclosed start tag <" + name + ">", start);
      if (starts("/>")) { pos += 2; *out = el; return true; }
      if (s[pos] == '>') { ++pos; break; }
      if (pos == before_ws)
        return fail(-1010, "expected whitespace before attribute in <" + name + ">");
      std::string aname;
      if (!parse_name(&aname))
        return fail(-1010, "invalid attribute name in <" + name + ">");
      skip_ws();
      if (eof() || s[pos] != '=')
        return fail(-1010, "expected '=' after attribute '" + aname + "'");
      ++pos;
      skip_ws();
      if (eof() || (s[pos] != '"' && s[pos] != '\''))
        return fail(-1010, "attribute '" + aname + "' value must be quoted");
      char q = s[pos++];
      size_t vstart = pos;
      size_t vend = s.find(q, pos);
      if (vend == std::string::npos)
        return fail(-1002, "unclosed attribute value for '" + aname + "'", vstart);
      if (s.find('<', vstart) < vend)
        return fail(-1010, "'<' in attribute value for '" + aname + "'",
                    s.find('<', vstart));
      std::string value;
      if (!decode_entities(vstart, vend, true, &value)) return false;
      pos = vend + 1;
      if (find_attr(*el, aname))
        return fail(-1004, "duplicate attribute '" + aname + "' on <" + name + ">",
                    vstart);
      el->attrs.emplace_back(aname, value);
    }
    // content
    for (;;) {
      if (eof()) return fail(-1002, "unclosed element <" + name + ">", start);
      if (starts("</")) {
        size_t tag_start = pos;
        pos += 2;
        std::string ename;
        if (!parse_name(&ename)) return fail(-1010, "invalid end tag", tag_start);
        skip_ws();
        if (eof() || s[pos] != '>')
          return fail(-1010, "expected '>' in end tag </" + ename + ">");
        ++pos;
        if (ename != name)
          return fail(-1001, "mismatched end tag: expected </" + name +
                                 ">, found </" + ename + ">",
                      tag_start);
        *out = el;
        return true;
      }
      std::shared_ptr<XmlNode> child;
      if (!parse_content_node(&child, doc, depth + 1)) return false;
      if (child) {
        child->parent = el;
        el->children.push_back(child);
      }
    }
  }

  // One node inside element content (not an end tag).
  bool parse_content_node(std::shared_ptr<XmlNode>* out,
                          const std::shared_ptr<DocState>& doc, int depth) {
    if (starts("<!--")) return parse_comment(out, doc);
    if (starts("<![CDATA[")) return parse_cdata(out, doc);
    if (starts("<?")) {
      bool is_decl = false;
      if (!parse_pi(out, doc, &is_decl)) return false;
      if (is_decl)
        return fail(-1010, "XML declaration only allowed at document start");
      return true;
    }
    if (starts("<!"))
      return fail(-1010, "unexpected markup declaration inside element content");
    if (s[pos] == '<') return parse_element(out, doc, depth);
    // text run up to next '<'
    size_t start = pos;
    size_t lt = s.find('<', pos);
    if (lt == std::string::npos) lt = s.size();
    if (s.compare(start, lt - start, "") != 0 &&
        s.find("]]>", start) < lt)
      return fail(-1010, "']]>' in character data", s.find("]]>", start));
    std::string text;
    if (!decode_entities(start, lt, false, &text)) return false;
    pos = lt;
    if (text.empty()) { *out = nullptr; return true; }
    *out = make_node(NODE_TEXT, "", text, doc);
    return true;
  }

  // Parse a whole document into doc_node children. Returns false + err set.
  bool parse_document(const std::shared_ptr<XmlNode>& doc_node,
                      const std::shared_ptr<DocState>& doc) {
    bool have_root = false;
    bool first = true;
    while (!eof()) {
      if (starts("<!--") || starts("<?") || starts("<!DOCTYPE") ||
          (s[pos] == '<' && pos + 1 < s.size() && name_start((u8)s[pos + 1]))) {
        std::shared_ptr<XmlNode> node;
        if (starts("<!--")) {
          if (!parse_comment(&node, doc)) return false;
        } else if (starts("<?")) {
          bool is_decl = false;
          size_t at = pos;
          if (!parse_pi(&node, doc, &is_decl)) return false;
          if (is_decl && !first)
            return fail(-1010, "XML declaration only allowed at document start", at);
          if (is_decl) { first = false; continue; }
        } else if (starts("<!DOCTYPE")) {
          if (have_root) return fail(-1005, "DOCTYPE after document element");
          if (!parse_doctype(&node, doc)) return false;
        } else {
          if (have_root)
            return fail(-1006, "multiple root elements");
          if (!parse_element(&node, doc, 0)) return false;
          have_root = true;
        }
        if (node) {
          node->parent = doc_node;
          doc_node->children.push_back(node);
        }
        first = false;
        continue;
      }
      // character data at top level: whitespace only
      size_t start = pos;
      while (!eof() && s[pos] != '<') ++pos;
      std::string text;
      if (!decode_entities(start, pos, false, &text)) return false;
      if (!trim(text).empty())
        return fail(-1005, "character data outside root element", start);
      first = false;
    }
    if (!have_root) return fail(-1007, "no root element (empty document)", 0);
    if (!preserve_ws) strip_ws(doc_node);
    return true;
  }

  void strip_ws(const std::shared_ptr<XmlNode>& n) {
    bool has_element = false;
    for (auto& c : n->children)
      if (c->type == NODE_ELEMENT) has_element = true;
    if (has_element) {
      std::vector<std::shared_ptr<XmlNode>> kept;
      for (auto& c : n->children) {
        if (c->type == NODE_TEXT && trim(c->value).empty()) continue;
        kept.push_back(c);
      }
      n->children = kept;
    }
    for (auto& c : n->children) strip_ws(c);
  }
};

// ---- input decoding: bytes -> UTF-8 ----
const u16 k_cp1252_high[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178};

std::string declared_encoding(const std::string& ascii_head) {
  size_t p = ascii_head.find("encoding");
  if (p == std::string::npos || p > 256) return std::string();
  p = ascii_head.find('=', p);
  if (p == std::string::npos) return std::string();
  ++p;
  while (p < ascii_head.size() && (ascii_head[p] == ' ' || ascii_head[p] == '\t')) ++p;
  if (p >= ascii_head.size() || (ascii_head[p] != '"' && ascii_head[p] != '\''))
    return std::string();
  char q = ascii_head[p++];
  size_t e = ascii_head.find(q, p);
  if (e == std::string::npos) return std::string();
  return ascii_head.substr(p, e - p);
}

// Returns false with err reason set (unsupported encoding).
bool decode_input(const std::string& bytes, std::string* utf8,
                  std::string* err_reason) {
  const u8* b = (const u8*)bytes.data();
  size_t n = bytes.size();
  auto utf16_decode = [&](bool be, size_t off) {
    std::vector<u16> w;
    for (size_t i = off; i + 1 < n; i += 2)
      w.push_back(be ? (u16)((b[i] << 8) | b[i + 1])
                     : (u16)(b[i] | (b[i + 1] << 8)));
    *utf8 = utf16_to_utf8(w.data(), w.size());
    return true;
  };
  if (n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) {
    *utf8 = bytes.substr(3);
    return true;
  }
  if (n >= 2 && b[0] == 0xFF && b[1] == 0xFE) return utf16_decode(false, 2);
  if (n >= 2 && b[0] == 0xFE && b[1] == 0xFF) return utf16_decode(true, 2);
  if (n >= 4 && b[0] == 0x3C && b[1] == 0 && b[2] == 0x3F && b[3] == 0)
    return utf16_decode(false, 0);
  if (n >= 4 && b[0] == 0 && b[1] == 0x3C && b[2] == 0 && b[3] == 0x3F)
    return utf16_decode(true, 0);
  std::string enc = declared_encoding(bytes.substr(0, 512));
  if (enc.empty() || ieq(enc, "utf-8") || ieq(enc, "utf8") ||
      ieq(enc, "us-ascii") || ieq(enc, "ascii")) {
    *utf8 = bytes;
    return true;
  }
  if (ieq(enc, "iso-8859-1") || ieq(enc, "latin1") || ieq(enc, "windows-1252") ||
      ieq(enc, "cp1252")) {
    bool cp = ieq(enc, "windows-1252") || ieq(enc, "cp1252");
    utf8->clear();
    for (size_t i = 0; i < n; ++i) {
      u32 cpv = b[i];
      if (cp && cpv >= 0x80 && cpv < 0xA0) cpv = k_cp1252_high[cpv - 0x80];
      utf8_append_cp(*utf8, cpv);
    }
    return true;
  }
  *err_reason = "unsupported encoding '" + enc +
                "' (supported: utf-8, utf-16, iso-8859-1, windows-1252)";
  return false;
}

// ---- serialization / text ----
void escape_text(const std::string& s, std::string* out) {
  for (char c : s) {
    switch (c) {
      case '&': *out += "&amp;"; break;
      case '<': *out += "&lt;"; break;
      case '>': *out += "&gt;"; break;
      case '\r': *out += "&#13;"; break;
      default: *out += c;
    }
  }
}
void escape_attr(const std::string& s, std::string* out) {
  for (char c : s) {
    switch (c) {
      case '&': *out += "&amp;"; break;
      case '<': *out += "&lt;"; break;
      case '"': *out += "&quot;"; break;
      case '\t': *out += "&#9;"; break;
      case '\n': *out += "&#10;"; break;
      case '\r': *out += "&#13;"; break;
      default: *out += c;
    }
  }
}

void serialize_node(const XmlNode& n, std::string* out) {
  switch (n.type) {
    case NODE_DOCUMENT:
      if (n.doc && !n.doc->decl.empty()) *out += n.doc->decl;
      for (auto& c : n.children) serialize_node(*c, out);
      break;
    case NODE_ELEMENT: {
      *out += '<';
      *out += n.name;
      for (auto& a : n.attrs) {
        *out += ' ';
        *out += a.first;
        *out += "=\"";
        escape_attr(a.second, out);
        *out += '"';
      }
      if (n.children.empty()) {
        *out += "/>";
      } else {
        *out += '>';
        for (auto& c : n.children) serialize_node(*c, out);
        *out += "</";
        *out += n.name;
        *out += '>';
      }
      break;
    }
    case NODE_TEXT:
      if (n.raw_text) *out += n.value;
      else escape_text(n.value, out);
      break;
    case NODE_CDATA:
      *out += "<![CDATA[";
      *out += n.value;
      *out += "]]>";
      break;
    case NODE_COMMENT:
      *out += "<!--";
      *out += n.value;
      *out += "-->";
      break;
    case NODE_PI:
      *out += "<?";
      *out += n.name;
      if (!n.value.empty()) { *out += ' '; *out += n.value; }
      *out += "?>";
      break;
    case NODE_DOCTYPE:
      *out += "<!DOCTYPE ";
      *out += n.name;
      *out += '>';
      break;
    default: break;
  }
}

void collect_text(const XmlNode& n, std::string* out) {
  if (n.type == NODE_TEXT || n.type == NODE_CDATA) {
    *out += n.value;
    return;
  }
  for (auto& c : n.children) collect_text(*c, out);
}

// ---- node references (tree node or attribute view) ----
struct NodeRef {
  std::shared_ptr<XmlNode> node;       // null when is_attr
  std::shared_ptr<XmlNode> attr_owner; // element owning the attribute
  std::string attr_name;
  std::string attr_snapshot;  // value when detached / last known
  bool is_attr = false;
};

NodeRef ref_of(const std::shared_ptr<XmlNode>& n) {
  NodeRef r;
  r.node = n;
  return r;
}
NodeRef ref_attr(const std::shared_ptr<XmlNode>& owner, const std::string& name) {
  NodeRef r;
  r.is_attr = true;
  r.attr_owner = owner;
  r.attr_name = name;
  if (owner) {
    if (const std::string* v = find_attr(*owner, name)) r.attr_snapshot = *v;
  }
  return r;
}
std::string attr_value(const NodeRef& r) {
  if (r.attr_owner) {
    if (const std::string* v = find_attr(*r.attr_owner, r.attr_name)) return *v;
  }
  return r.attr_snapshot;
}
int ref_type(const NodeRef& r) {
  return r.is_attr ? NODE_ATTRIBUTE : (r.node ? r.node->type : 0);
}
std::shared_ptr<DocState> ref_doc(const NodeRef& r) {
  if (r.is_attr) return r.attr_owner ? r.attr_owner->doc : nullptr;
  return r.node ? r.node->doc : nullptr;
}

// ---- XPath subset ----
struct Predicate {
  enum Kind { POS, ATTR_EXISTS, ATTR_EQ, CHILD_EXISTS, CHILD_TEXT_EQ } kind;
  long pos = 0;
  std::string name;
  std::string value;
};
struct Step {
  bool descendant = false;  // // before this step
  bool self_step = false;   // .
  bool parent_step = false; // ..
  bool is_attr = false;     // @name / @*
  bool is_text = false;     // text()
  bool is_node = false;     // node()
  std::string test;         // element name or "*"
  std::vector<Predicate> preds;
};

bool xpath_name_ok(const std::string& s) {
  if (s.empty() || !Parser::name_start((u8)s[0])) return false;
  if (s.find("::") != std::string::npos) return false;  // axis syntax
  for (char c : s)
    if (!Parser::name_char((u8)c)) return false;
  return true;
}

// Parse one predicate body (inside []). False = outside subset.
bool parse_predicate(const std::string& body_in, Predicate* out) {
  std::string body = trim(body_in);
  if (body.empty()) return false;
  bool digits = true;
  for (char c : body)
    if (c < '0' || c > '9') digits = false;
  if (digits) {
    out->kind = Predicate::POS;
    out->pos = strtol(body.c_str(), nullptr, 10);
    return out->pos >= 1;
  }
  // [@name] / [@name='v'] / [child] / [child='v']
  bool attr = body[0] == '@';
  std::string rest = attr ? body.substr(1) : body;
  size_t eq = std::string::npos;
  char q = 0;
  for (size_t i = 0; i < rest.size(); ++i) {
    char c = rest[i];
    if (q) { if (c == q) q = 0; }
    else if (c == '\'' || c == '"') q = c;
    else if (c == '=') { eq = i; break; }
    else if (c == '!' || c == '<' || c == '>' || c == '(' || c == ')')
      return false;
  }
  std::string name = trim(eq == std::string::npos ? rest : rest.substr(0, eq));
  if (!xpath_name_ok(name)) return false;
  out->name = name;
  if (eq == std::string::npos) {
    out->kind = attr ? Predicate::ATTR_EXISTS : Predicate::CHILD_EXISTS;
    return true;
  }
  std::string v = trim(rest.substr(eq + 1));
  if (v.size() < 2 || (v[0] != '\'' && v[0] != '"') || v.back() != v[0])
    return false;
  out->value = v.substr(1, v.size() - 2);
  out->kind = attr ? Predicate::ATTR_EQ : Predicate::CHILD_TEXT_EQ;
  return true;
}

// Parse a full path. absolute=true when it started with / or //.
bool parse_path(const std::string& expr, std::vector<Step>* steps,
                bool* absolute) {
  size_t i = 0, n = expr.size();
  *absolute = false;
  bool next_descendant = false;
  auto skip_ws = [&]() {
    while (i < n && (expr[i] == ' ' || expr[i] == '\t')) ++i;
  };
  skip_ws();
  if (i < n && expr[i] == '/') {
    *absolute = true;
    if (i + 1 < n && expr[i + 1] == '/') { next_descendant = true; i += 2; }
    else ++i;
    if (i >= n) {  // "/" alone = document node
      Step st;
      st.self_step = true;
      steps->push_back(st);
      return true;
    }
  }
  while (i < n) {
    skip_ws();
    if (i >= n) return false;
    Step st;
    st.descendant = next_descendant;
    next_descendant = false;
    // step test: up to '/' or '['
    size_t start = i;
    while (i < n && expr[i] != '/' && expr[i] != '[') ++i;
    std::string test = trim(expr.substr(start, i - start));
    if (test == ".") st.self_step = true;
    else if (test == "..") st.parent_step = true;
    else if (test == "text()") st.is_text = true;
    else if (test == "node()") st.is_node = true;
    else if (!test.empty() && test[0] == '@') {
      st.is_attr = true;
      st.test = test.substr(1);
      if (st.test != "*" && !xpath_name_ok(st.test)) return false;
    } else if (test == "*") st.test = "*";
    else if (test.rfind("child::", 0) == 0) {
      st.test = test.substr(7);
      if (st.test != "*" && !xpath_name_ok(st.test)) return false;
    } else if (xpath_name_ok(test)) st.test = test;
    else return false;
    // predicates
    while (i < n && expr[i] == '[') {
      size_t close = std::string::npos;
      char q = 0;
      for (size_t j = i + 1; j < n; ++j) {
        char c = expr[j];
        if (q) { if (c == q) q = 0; }
        else if (c == '\'' || c == '"') q = c;
        else if (c == ']') { close = j; break; }
        else if (c == '[') return false;
      }
      if (close == std::string::npos) return false;
      Predicate p;
      if (!parse_predicate(expr.substr(i + 1, close - i - 1), &p)) return false;
      st.preds.push_back(p);
      i = close + 1;
    }
    steps->push_back(st);
    skip_ws();
    if (i >= n) break;
    if (expr[i] != '/') return false;
    if (i + 1 < n && expr[i + 1] == '/') { next_descendant = true; i += 2; }
    else ++i;
    if (i >= n) return false;  // trailing slash
  }
  return !steps->empty();
}

bool step_matches_node(const Step& st, const XmlNode& node) {
  if (st.is_text) return node.type == NODE_TEXT || node.type == NODE_CDATA;
  if (st.is_node) return true;
  if (node.type != NODE_ELEMENT) return false;
  return st.test == "*" || st.test == node.name;
}

void collect_descendants(const std::shared_ptr<XmlNode>& n, const Step& st,
                         std::vector<std::pair<std::shared_ptr<XmlNode>, NodeRef>>* out) {
  for (auto& c : n->children) {
    if (step_matches_node(st, *c)) out->emplace_back(n, ref_of(c));
    collect_descendants(c, st, out);
  }
}

bool predicate_passes(const Predicate& p, const NodeRef& r) {
  switch (p.kind) {
    case Predicate::POS: return true;  // applied positionally per group
    case Predicate::ATTR_EXISTS:
    case Predicate::ATTR_EQ: {
      if (r.is_attr || !r.node || r.node->type != NODE_ELEMENT) return false;
      const std::string* v = find_attr(*r.node, p.name);
      if (!v) return false;
      return p.kind == Predicate::ATTR_EXISTS || *v == p.value;
    }
    case Predicate::CHILD_EXISTS:
    case Predicate::CHILD_TEXT_EQ: {
      if (r.is_attr || !r.node) return false;
      for (auto& c : r.node->children) {
        if (c->type == NODE_ELEMENT && c->name == p.name) {
          if (p.kind == Predicate::CHILD_EXISTS) return true;
          std::string t;
          collect_text(*c, &t);
          if (t == p.value) return true;
        }
      }
      return false;
    }
  }
  return false;
}

// Evaluate one path from context. False = expression outside subset.
bool xpath_eval_path(const NodeRef& context, const std::string& expr,
                     std::vector<NodeRef>* out) {
  std::vector<Step> steps;
  bool absolute = false;
  if (!parse_path(expr, &steps, &absolute)) return false;
  std::vector<NodeRef> current;
  if (absolute) {
    auto doc = ref_doc(context);
    if (!doc || !doc->document) return false;
    current.push_back(ref_of(doc->document));
  } else {
    current.push_back(context);
  }
  for (const Step& st : steps) {
    // candidates grouped by parent (for positional predicates)
    std::vector<std::pair<std::shared_ptr<XmlNode>, NodeRef>> cand;
    for (const NodeRef& ctx : current) {
      if (st.self_step) {
        cand.emplace_back(nullptr, ctx);
        continue;
      }
      if (st.parent_step) {
        if (!ctx.is_attr && ctx.node) {
          if (auto p = ctx.node->parent.lock())
            cand.emplace_back(nullptr, ref_of(p));
        }
        continue;
      }
      if (ctx.is_attr || !ctx.node) continue;
      if (st.is_attr) {
        if (ctx.node->type != NODE_ELEMENT) continue;
        for (auto& a : ctx.node->attrs)
          if (st.test == "*" || st.test == a.first)
            cand.emplace_back(ctx.node, ref_attr(ctx.node, a.first));
        continue;
      }
      if (st.descendant) {
        // descendant-or-self then child step == all matching descendants;
        // context itself also matches when it fits the test (//x from root
        // element context in MSXML includes matching descendants only, but
        // absolute // starts at document so root is found either way).
        collect_descendants(ctx.node, st, &cand);
      } else {
        for (auto& c : ctx.node->children)
          if (step_matches_node(st, *c)) cand.emplace_back(ctx.node, ref_of(c));
      }
    }
    // predicates: non-positional filter first, then positional per parent
    // group (XPath applies predicates left-to-right; approximating with
    // filter-then-position matches the common [ @a='v' ][1] shapes and is
    // documented in the header subset list).
    std::vector<std::pair<std::shared_ptr<XmlNode>, NodeRef>> filtered;
    for (auto& pr : cand) {
      bool ok = true;
      for (auto& p : st.preds)
        if (p.kind != Predicate::POS && !predicate_passes(p, pr.second)) ok = false;
      if (ok) filtered.push_back(pr);
    }
    for (auto& p : st.preds) {
      if (p.kind != Predicate::POS) continue;
      std::vector<std::pair<std::shared_ptr<XmlNode>, NodeRef>> picked;
      std::vector<std::shared_ptr<XmlNode>> seen_parents;
      for (auto& pr : filtered) {
        bool seen = false;
        for (auto& sp : seen_parents)
          if (sp == pr.first) seen = true;
        if (!seen) seen_parents.push_back(pr.first);
      }
      for (auto& parent : seen_parents) {
        long idx = 0;
        for (auto& pr : filtered) {
          if (pr.first != parent) continue;
          if (++idx == p.pos) picked.push_back(pr);
        }
      }
      filtered = picked;
    }
    current.clear();
    for (auto& pr : filtered) current.push_back(pr.second);
  }
  *out = current;
  return true;
}

// Full select: union of paths split on '|' outside quotes/brackets.
bool xpath_select(const NodeRef& context, const std::string& expr_in,
                  std::vector<NodeRef>* out) {
  std::string expr = trim(expr_in);
  if (expr.empty()) return false;
  std::vector<std::string> parts;
  size_t start = 0;
  char q = 0;
  int bracket = 0;
  for (size_t i = 0; i < expr.size(); ++i) {
    char c = expr[i];
    if (q) { if (c == q) q = 0; }
    else if (c == '\'' || c == '"') q = c;
    else if (c == '[') ++bracket;
    else if (c == ']') { if (bracket) --bracket; }
    else if (c == '|' && !bracket) {
      parts.push_back(expr.substr(start, i - start));
      start = i + 1;
    }
  }
  parts.push_back(expr.substr(start));
  out->clear();
  for (auto& part : parts) {
    std::vector<NodeRef> got;
    if (!xpath_eval_path(context, trim(part), &got)) return false;
    for (auto& r : got) {
      bool dup = false;
      for (auto& e : *out) {
        if (e.is_attr == r.is_attr && e.node == r.node &&
            e.attr_owner == r.attr_owner && e.attr_name == r.attr_name)
          dup = true;
      }
      if (!dup) out->push_back(r);
    }
  }
  return true;
}

#include "bridge_msxml_xslt.inc"

// ---- COM wrapper objects ----
// One wrapper kind per vtable. Node-kind vtables are prefix extensions of
// IXMLDOMNode, so QueryInterface for any supported IID returns the same
// object (slot order is identical for the shared prefix).
enum class Kind {
  Node, Element, Document, Attribute, Text, Comment, CData, Pi,
  NodeList, NamedNodeMap, ParseError, ClassFactory, XslTemplate,
  XslProcessor
};
struct ComObj;
u32 TRT_GUEST_ABI com_release(ComObj* self);

struct ComObj {
  const void* const* vtbl;
  std::atomic<long> ref{1};
  Kind kind;
  NodeRef r;                    // node/attribute/list-owner reference
  std::vector<NodeRef> items;   // NodeList snapshot
  size_t iter = 0;              // NodeList/NamedNodeMap iterator
  std::shared_ptr<DocState> doc;  // ParseError / Document
  // XSLTemplate / XSLProcessor state
  std::shared_ptr<XStylesheet> xsl_sheet;
  NodeRef xsl_stylesheet_ref;
  bool xsl_has_stylesheet = false;
  NodeRef xsl_input;
  bool xsl_has_input = false;
  ComObj* xsl_owner = nullptr;       // processor -> template (AddRef'd)
  ComObj* xsl_output_obj = nullptr;  // processor output DOM/stream
  bool xsl_output_is_stream = false;
  std::string xsl_output_text;
  bool xsl_has_output_text = false;
  std::map<std::string, XsltValue> xsl_params;
  std::string xsl_start_mode;
  long xsl_ready_state = 0;
  int factory_class = 0;  // ClassFactory: 0 = DOMDocument, 1 = XSLTemplate
  ~ComObj() {
    if (xsl_owner) com_release(xsl_owner);
    if (xsl_output_obj) {
      if (xsl_output_is_stream) {
        typedef u32(TRT_GUEST_ABI* FnRelease)(void*);
        void** vtbl = *(void***)xsl_output_obj;
        ((FnRelease)vtbl[2])(xsl_output_obj);
      } else {
        com_release(xsl_output_obj);
      }
    }
  }
};

extern const void* const k_node_vtbl[];
extern const void* const k_element_vtbl[];
extern const void* const k_document_vtbl[];
extern const void* const k_attribute_vtbl[];
extern const void* const k_text_vtbl[];
extern const void* const k_chardata_vtbl[];
extern const void* const k_pi_vtbl[];
extern const void* const k_nodelist_vtbl[];
extern const void* const k_namednodemap_vtbl[];
extern const void* const k_parseerror_vtbl[];
extern const void* const k_classfactory_vtbl[];
extern const void* const k_xsltemplate_vtbl[];
extern const void* const k_xslprocessor_vtbl[];

ComObj* new_obj(Kind kind, const void* const* vtbl) {
  ComObj* o = new ComObj();
  o->vtbl = vtbl;
  o->kind = kind;
  return o;
}

ComObj* wrap_ref(const NodeRef& r) {
  if (r.is_attr) {
    ComObj* o = new_obj(Kind::Attribute, k_attribute_vtbl);
    o->r = r;
    return o;
  }
  if (!r.node) return nullptr;
  Kind kind;
  const void* const* vtbl;
  switch (r.node->type) {
    case NODE_ELEMENT: kind = Kind::Element; vtbl = k_element_vtbl; break;
    case NODE_DOCUMENT: kind = Kind::Document; vtbl = k_document_vtbl; break;
    case NODE_TEXT: kind = Kind::Text; vtbl = k_text_vtbl; break;
    case NODE_COMMENT: kind = Kind::Comment; vtbl = k_chardata_vtbl; break;
    case NODE_CDATA: kind = Kind::CData; vtbl = k_chardata_vtbl; break;
    case NODE_PI: kind = Kind::Pi; vtbl = k_pi_vtbl; break;
    default: kind = Kind::Node; vtbl = k_node_vtbl; break;
  }
  ComObj* o = new_obj(kind, vtbl);
  o->r = r;
  o->doc = r.node->doc;
  return o;
}

int out_node(const NodeRef& r, void** out) {
  if (!out) return E_INVALIDARG_;
  ComObj* o = wrap_ref(r);
  if (!o) { *out = nullptr; return E_OUTOFMEMORY_; }
  *out = o;
  return S_OK_;
}
int out_node_or_null(const std::shared_ptr<XmlNode>& n, void** out) {
  if (!out) return E_INVALIDARG_;
  if (!n) { *out = nullptr; return S_OK_; }
  return out_node(ref_of(n), out);
}
int out_list(std::vector<NodeRef> items, void** out) {
  if (!out) return E_INVALIDARG_;
  ComObj* o = new_obj(Kind::NodeList, k_nodelist_vtbl);
  o->items = std::move(items);
  *out = o;
  return S_OK_;
}
int out_bstr(const std::string& s, u16** out) {
  if (!out) return E_INVALIDARG_;
  *out = bstr_from_utf8(s);
  return *out ? S_OK_ : E_OUTOFMEMORY_;
}

bool iid_supported(Kind kind, const void* iid) {
  if (guid_eq(iid, k_iid_iunknown) || guid_eq(iid, k_iid_idispatch))
    return true;
  switch (kind) {
    case Kind::Node:
      return guid_eq(iid, k_iid_node);
    case Kind::Element:
      return guid_eq(iid, k_iid_node) || guid_eq(iid, k_iid_element);
    case Kind::Document:
      return guid_eq(iid, k_iid_node) || guid_eq(iid, k_iid_document) ||
             guid_eq(iid, k_iid_document2);
    case Kind::Attribute:
      return guid_eq(iid, k_iid_node) || guid_eq(iid, k_iid_attribute);
    case Kind::Text:
      return guid_eq(iid, k_iid_node) || guid_eq(iid, k_iid_text);
    case Kind::Comment:
      return guid_eq(iid, k_iid_node) || guid_eq(iid, k_iid_comment);
    case Kind::CData:
      return guid_eq(iid, k_iid_node) || guid_eq(iid, k_iid_cdata);
    case Kind::Pi:
      return guid_eq(iid, k_iid_node) || guid_eq(iid, k_iid_pi);
    case Kind::NodeList:
      return guid_eq(iid, k_iid_nodelist);
    case Kind::NamedNodeMap:
      return guid_eq(iid, k_iid_namednodemap);
    case Kind::ParseError:
      return guid_eq(iid, k_iid_parseerror);
    case Kind::ClassFactory:
      return guid_eq(iid, k_iid_classfactory);
    case Kind::XslTemplate:
      return guid_eq(iid, k_iid_xsltemplate);
    case Kind::XslProcessor:
      return guid_eq(iid, k_iid_xslprocessor);
  }
  return false;
}

// ---- IUnknown / IDispatch ----
int TRT_GUEST_ABI com_qi(ComObj* self, const void* iid, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!iid) return E_INVALIDARG_;
  if (!iid_supported(self->kind, iid)) return E_NOINTERFACE_;
  self->ref.fetch_add(1);
  *out = self;
  return S_OK_;
}
u32 TRT_GUEST_ABI com_addref(ComObj* self) {
  return (u32)self->ref.fetch_add(1) + 1;
}
u32 TRT_GUEST_ABI com_release(ComObj* self) {
  long n = self->ref.fetch_sub(1) - 1;
  if (n == 0) delete self;
  return (u32)(n < 0 ? 0 : n);
}
int TRT_GUEST_ABI com_get_type_info_count(ComObj*, u32* count) {
  if (!count) return E_INVALIDARG_;
  *count = 0;  // truthful: no type library
  return S_OK_;
}
int TRT_GUEST_ABI com_get_type_info(ComObj*, u32, u32, void** out) {
  if (out) *out = nullptr;
  return notimpl("IDispatch::GetTypeInfo (no type library)");
}
int TRT_GUEST_ABI com_get_ids_of_names(ComObj*, const void*, const u16**, u32,
                                       u32, i32*) {
  return notimpl("IDispatch::GetIDsOfNames (no late binding)");
}
int TRT_GUEST_ABI com_invoke(ComObj*, i32, const void*, u32, u16, void*,
                             void*, void*, u32*) {
  return notimpl("IDispatch::Invoke (no late binding)");
}

// ---- IXMLDOMNode ----
std::string node_name(const NodeRef& r) {
  if (r.is_attr) return r.attr_name;
  if (!r.node) return std::string();
  switch (r.node->type) {
    case NODE_ELEMENT:
    case NODE_PI:
    case NODE_DOCTYPE: return r.node->name;
    case NODE_TEXT: return "#text";
    case NODE_CDATA: return "#cdata-section";
    case NODE_COMMENT: return "#comment";
    case NODE_DOCUMENT: return "#document";
    default: return r.node->name;
  }
}
const char* node_type_string(int type) {
  switch (type) {
    case NODE_ELEMENT: return "element";
    case NODE_ATTRIBUTE: return "attribute";
    case NODE_TEXT: return "text";
    case NODE_CDATA: return "cdatasection";
    case NODE_PI: return "processinginstruction";
    case NODE_COMMENT: return "comment";
    case NODE_DOCUMENT: return "document";
    case NODE_DOCTYPE: return "documenttype";
    default: return "";
  }
}

int TRT_GUEST_ABI node_get_node_name(ComObj* self, u16** out) {
  return out_bstr(node_name(self->r), out);
}
int TRT_GUEST_ABI node_get_node_value(ComObj* self, Variant* out) {
  if (!out) return E_INVALIDARG_;
  int t = ref_type(self->r);
  if (t == NODE_ATTRIBUTE) { var_set_bstr(out, attr_value(self->r)); return S_OK_; }
  if (t == NODE_TEXT || t == NODE_CDATA || t == NODE_COMMENT || t == NODE_PI) {
    var_set_bstr(out, self->r.node->value);
    return S_OK_;
  }
  var_set_null(out);
  return S_OK_;
}
int TRT_GUEST_ABI node_put_node_value(ComObj* self, Variant value) {
  std::string s;
  if (!var_to_utf8(&value, &s) || value.vt != VT_BSTR_) {
    log_line("msxml: put_nodeValue with non-BSTR VARIANT -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  int t = ref_type(self->r);
  if (t == NODE_ATTRIBUTE) {
    self->r.attr_snapshot = s;
    if (self->r.attr_owner) set_attr(*self->r.attr_owner, self->r.attr_name, s);
    return S_OK_;
  }
  if (t == NODE_TEXT || t == NODE_CDATA || t == NODE_COMMENT || t == NODE_PI) {
    self->r.node->value = s;
    return S_OK_;
  }
  log_line("msxml: put_nodeValue on element/document -> E_FAIL (MSXML behavior)");
  return E_FAIL_;
}
int TRT_GUEST_ABI node_get_node_type(ComObj* self, i32* out) {
  if (!out) return E_INVALIDARG_;
  *out = ref_type(self->r);
  return S_OK_;
}
int TRT_GUEST_ABI node_get_parent_node(ComObj* self, void** out) {
  if (self->r.is_attr || !self->r.node) {  // MSXML: attribute parent is NULL
    if (!out) return E_INVALIDARG_;
    *out = nullptr;
    return S_OK_;
  }
  return out_node_or_null(self->r.node->parent.lock(), out);
}
int TRT_GUEST_ABI node_get_child_nodes(ComObj* self, void** out) {
  std::vector<NodeRef> items;
  if (!self->r.is_attr && self->r.node)
    for (auto& c : self->r.node->children) items.push_back(ref_of(c));
  return out_list(std::move(items), out);
}
int TRT_GUEST_ABI node_get_first_child(ComObj* self, void** out) {
  if (!self->r.is_attr && self->r.node && !self->r.node->children.empty())
    return out_node(ref_of(self->r.node->children.front()), out);
  return out_node_or_null(nullptr, out);
}
int TRT_GUEST_ABI node_get_last_child(ComObj* self, void** out) {
  if (!self->r.is_attr && self->r.node && !self->r.node->children.empty())
    return out_node(ref_of(self->r.node->children.back()), out);
  return out_node_or_null(nullptr, out);
}
std::shared_ptr<XmlNode> sibling(const NodeRef& r, int dir) {
  if (r.is_attr || !r.node) return nullptr;
  auto p = r.node->parent.lock();
  if (!p) return nullptr;
  for (size_t i = 0; i < p->children.size(); ++i)
    if (p->children[i] == r.node) {
      long j = (long)i + dir;
      if (j < 0 || j >= (long)p->children.size()) return nullptr;
      return p->children[(size_t)j];
    }
  return nullptr;
}
int TRT_GUEST_ABI node_get_previous_sibling(ComObj* self, void** out) {
  return out_node_or_null(sibling(self->r, -1), out);
}
int TRT_GUEST_ABI node_get_next_sibling(ComObj* self, void** out) {
  return out_node_or_null(sibling(self->r, +1), out);
}
int TRT_GUEST_ABI node_get_attributes(ComObj* self, void** out) {
  if (!out) return E_INVALIDARG_;
  if (self->r.is_attr || !self->r.node ||
      self->r.node->type != NODE_ELEMENT) {
    *out = nullptr;  // MSXML behavior for non-elements
    return S_OK_;
  }
  ComObj* o = new_obj(Kind::NamedNodeMap, k_namednodemap_vtbl);
  o->r = self->r;
  *out = o;
  return S_OK_;
}

// Shared insert/append/replace validation + adoption.
int adopt_child(ComObj* self, ComObj* child_obj,
                std::shared_ptr<XmlNode>* child_out) {
  if (!child_obj) return E_INVALIDARG_;
  if (child_obj->r.is_attr || !child_obj->r.node) {
    log_line("msxml: cannot insert attribute/non-node as child -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  if (self->r.is_attr || !self->r.node ||
      (self->r.node->type != NODE_ELEMENT &&
       self->r.node->type != NODE_DOCUMENT)) {
    log_line("msxml: insert/append on non-element/document node -> E_FAIL");
    return E_FAIL_;
  }
  auto child = child_obj->r.node;
  if (child == self->r.node || is_ancestor(child, self->r.node)) {
    log_line("msxml: insert would create a cycle -> E_FAIL");
    return E_FAIL_;
  }
  if (child->type == NODE_DOCUMENT) {
    log_line("msxml: cannot insert a document node -> E_FAIL");
    return E_FAIL_;
  }
  detach(child);
  child->parent = self->r.node;
  if (self->r.node->doc) set_doc_recursive(child, self->r.node->doc);
  *child_out = child;
  return S_OK_;
}
int TRT_GUEST_ABI node_insert_before(ComObj* self, ComObj* new_child,
                                     Variant ref_child, void** out) {
  std::shared_ptr<XmlNode> child;
  int hr = adopt_child(self, new_child, &child);
  if (hr != S_OK_) return hr;
  auto& v = self->r.node->children;
  size_t at = v.size();
  if (ref_child.vt == VT_UNKNOWN_ || ref_child.vt == 9 /*VT_DISPATCH*/) {
    ComObj* ref_obj = (ComObj*)ref_child.ptr;
    if (ref_obj && !ref_obj->r.is_attr && ref_obj->r.node) {
      for (size_t i = 0; i < v.size(); ++i)
        if (v[i] == ref_obj->r.node) at = i;
    }
  } else if (ref_child.vt != VT_NULL_ && ref_child.vt != VT_EMPTY_) {
    log_line("msxml: insertBefore refChild VARIANT type unsupported -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  v.insert(v.begin() + (long)at, child);
  if (out) return out_node(ref_of(child), out);
  return S_OK_;
}
int TRT_GUEST_ABI node_replace_child(ComObj* self, ComObj* new_child,
                                     ComObj* old_child, void** out) {
  if (!old_child || old_child->r.is_attr || !old_child->r.node)
    return E_INVALIDARG_;
  auto& v = self->r.node->children;
  size_t at = v.size();
  for (size_t i = 0; i < v.size(); ++i)
    if (v[i] == old_child->r.node) at = i;
  if (at == v.size()) {
    log_line("msxml: replaceChild oldChild is not a child -> E_FAIL");
    return E_FAIL_;
  }
  auto old = v[at];
  std::shared_ptr<XmlNode> child;
  int hr = adopt_child(self, new_child, &child);
  if (hr != S_OK_) return hr;
  // adopt may have shifted indices if new_child was a sibling; recompute.
  at = v.size();
  for (size_t i = 0; i < v.size(); ++i)
    if (v[i] == old) at = i;
  if (at == v.size()) return E_FAIL_;
  v[at] = child;
  old->parent.reset();
  if (out) return out_node(ref_of(old), out);
  return S_OK_;
}
int TRT_GUEST_ABI node_remove_child(ComObj* self, ComObj* child_obj,
                                    void** out) {
  if (!child_obj || child_obj->r.is_attr || !child_obj->r.node)
    return E_INVALIDARG_;
  if (self->r.is_attr || !self->r.node) return E_FAIL_;
  auto& v = self->r.node->children;
  for (size_t i = 0; i < v.size(); ++i) {
    if (v[i] == child_obj->r.node) {
      auto old = v[i];
      v.erase(v.begin() + (long)i);
      old->parent.reset();
      if (out) return out_node(ref_of(old), out);
      return S_OK_;
    }
  }
  log_line("msxml: removeChild node is not a child -> E_FAIL");
  return E_FAIL_;
}
int TRT_GUEST_ABI node_append_child(ComObj* self, ComObj* new_child,
                                    void** out) {
  std::shared_ptr<XmlNode> child;
  int hr = adopt_child(self, new_child, &child);
  if (hr != S_OK_) return hr;
  self->r.node->children.push_back(child);
  if (out) return out_node(ref_of(child), out);
  return S_OK_;
}
int TRT_GUEST_ABI node_has_child_nodes(ComObj* self, i16* out) {
  if (!out) return E_INVALIDARG_;
  *out = (!self->r.is_attr && self->r.node &&
          !self->r.node->children.empty())
             ? VARIANT_TRUE_
             : VARIANT_FALSE_;
  return S_OK_;
}
int TRT_GUEST_ABI node_get_owner_document(ComObj* self, void** out) {
  auto doc = ref_doc(self->r);
  if (!doc || !doc->document || ref_type(self->r) == NODE_DOCUMENT)
    return out_node_or_null(nullptr, out);
  return out_node(ref_of(doc->document), out);
}
int TRT_GUEST_ABI node_clone_node(ComObj* self, i16 deep, void** out) {
  if (self->r.is_attr) {
    NodeRef r = self->r;
    r.attr_owner = nullptr;  // detached copy keeps snapshot value
    return out_node(r, out);
  }
  if (!self->r.node) return E_FAIL_;
  auto c = clone_tree(self->r.node, deep != VARIANT_FALSE_);
  return out_node(ref_of(c), out);
}
int TRT_GUEST_ABI node_get_node_type_string(ComObj* self, u16** out) {
  return out_bstr(node_type_string(ref_type(self->r)), out);
}
std::string node_text(const NodeRef& r) {
  if (r.is_attr) return attr_value(r);
  if (!r.node) return std::string();
  if (r.node->type == NODE_TEXT || r.node->type == NODE_CDATA ||
      r.node->type == NODE_COMMENT || r.node->type == NODE_PI)
    return r.node->value;
  std::string s;
  collect_text(*r.node, &s);
  return s;
}
int TRT_GUEST_ABI node_get_text(ComObj* self, u16** out) {
  return out_bstr(node_text(self->r), out);
}
int TRT_GUEST_ABI node_put_text(ComObj* self, u16* text) {
  std::string s = utf8_from_bstr(text);
  int t = ref_type(self->r);
  if (t == NODE_ATTRIBUTE) {
    self->r.attr_snapshot = s;
    if (self->r.attr_owner) set_attr(*self->r.attr_owner, self->r.attr_name, s);
    return S_OK_;
  }
  if (!self->r.node) return E_FAIL_;
  if (t == NODE_TEXT || t == NODE_CDATA || t == NODE_COMMENT || t == NODE_PI) {
    self->r.node->value = s;
    return S_OK_;
  }
  if (t == NODE_ELEMENT || t == NODE_DOCUMENT) {
    for (auto& c : self->r.node->children) c->parent.reset();
    self->r.node->children.clear();
    if (!s.empty()) {
      auto tn = make_node(NODE_TEXT, "", s, self->r.node->doc);
      tn->parent = self->r.node;
      self->r.node->children.push_back(tn);
    }
    return S_OK_;
  }
  log_line("msxml: put_text on this node type -> E_FAIL");
  return E_FAIL_;
}
int TRT_GUEST_ABI node_get_specified(ComObj*, i16* out) {
  if (!out) return E_INVALIDARG_;
  *out = VARIANT_TRUE_;  // parsed/set nodes are specified; see header notes
  return S_OK_;
}
int TRT_GUEST_ABI node_get_definition(ComObj*, void** out) {
  return out_node_or_null(nullptr, out);  // no DTD definitions: truthful
}
int TRT_GUEST_ABI node_get_node_typed_value(ComObj* self, Variant* out) {
  if (!out) return E_INVALIDARG_;
  var_set_bstr(out, node_text(self->r));
  return S_OK_;
}
int TRT_GUEST_ABI node_put_node_typed_value(ComObj* self, Variant value) {
  if (value.vt != VT_BSTR_)
    return notimpl("put_nodeTypedValue non-BSTR (no schema types)");
  return node_put_text(self, value.bstrVal);
}
int TRT_GUEST_ABI node_get_data_type(ComObj*, Variant* out) {
  if (!out) return E_INVALIDARG_;
  var_set_null(out);  // no schema types: truthful
  return S_OK_;
}
int TRT_GUEST_ABI node_put_data_type(ComObj*, u16*) {
  return notimpl("put_dataType (no schema types)");
}
int TRT_GUEST_ABI node_get_xml(ComObj* self, u16** out) {
  std::string s;
  if (self->r.is_attr) {
    s = self->r.attr_name + "=\"";
    escape_attr(attr_value(self->r), &s);
    s += '"';
  } else if (self->r.node) {
    serialize_node(*self->r.node, &s);
  }
  return out_bstr(s, out);
}
// ---- XSLT COM entry points (transformNode / transformNodeToObject /
// IXSLTemplate / IXSLProcessor) ----
// A guest pointer is only trusted as one of our DOM objects when its
// vtable is one of ours; anything else is a named E_INVALIDARG, never a
// blind cast. IStream output is the one foreign object we call, through
// its real ISequentialStream vtable after QueryInterface.
bool msxml_is_ours(const void* obj) {
  if (!obj) return false;
  const void* const* vtbl = *(const void* const* const*)obj;
  return vtbl == k_node_vtbl || vtbl == k_element_vtbl ||
         vtbl == k_document_vtbl || vtbl == k_attribute_vtbl ||
         vtbl == k_text_vtbl || vtbl == k_chardata_vtbl ||
         vtbl == k_pi_vtbl || vtbl == k_nodelist_vtbl ||
         vtbl == k_namednodemap_vtbl || vtbl == k_parseerror_vtbl ||
         vtbl == k_xsltemplate_vtbl || vtbl == k_xslprocessor_vtbl;
}
bool msxml_is_dom_node(ComObj* o) {
  if (!o || !msxml_is_ours(o)) return false;
  switch (o->kind) {
    case Kind::Node:
    case Kind::Element:
    case Kind::Document:
    case Kind::Attribute:
    case Kind::Text:
    case Kind::Comment:
    case Kind::CData:
    case Kind::Pi:
      return true;
    default:
      return false;
  }
}
void xslt_record_error(ComObj* source, ComObj* stylesheet,
                       const std::string& msg) {
  log_line("msxml xslt: transform failed: " + msg);
  for (ComObj* o : {stylesheet, source}) {
    if (!o) continue;
    auto doc = o->doc ? o->doc : ref_doc(o->r);
    if (doc) {
      doc->err = ParseErrorInfo();
      doc->err.code = -2001;
      doc->err.reason = "XSLT transform failed: " + msg;
    }
  }
}
// Compile (or reuse) + run. On failure err is set and false returned.
bool xslt_do_transform(ComObj* source, ComObj* stylesheet,
                       const std::shared_ptr<XStylesheet>& precompiled,
                       const std::map<std::string, XsltValue>& params,
                       const std::string& start_mode,
                       XTransformResult* result, std::string* err) {
  std::shared_ptr<XStylesheet> sheet = precompiled;
  if (!sheet) {
    if (!msxml_is_dom_node(stylesheet)) {
      *err = "stylesheet is not an MSXML DOM node from this bridge";
      return false;
    }
    sheet = xslt_compile(stylesheet->r, err);
    if (!sheet) return false;
  }
  if (!source || !msxml_is_dom_node(source)) {
    *err = "transform source is not an MSXML DOM node from this bridge";
    return false;
  }
  return xslt_run(sheet, source->r, params, start_mode, result, err);
}
int TRT_GUEST_ABI node_transform_node(ComObj* self, ComObj* stylesheet,
                                      u16** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!stylesheet) {
    log_line("msxml: transformNode with NULL stylesheet -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  XTransformResult result;
  std::string err;
  if (!xslt_do_transform(self, stylesheet, nullptr, {}, "", &result,
                         &err)) {
    xslt_record_error(self, stylesheet, err);
    return E_FAIL_;
  }
  return out_bstr(result.text, out);
}
// Fill an existing DOMDocument object with the transform result tree.
int xslt_fill_document(ComObj* dest, XTransformResult& result) {
  auto doc = dest->doc ? dest->doc : ref_doc(dest->r);
  if (!doc || !doc->document) return E_FAIL_;
  for (auto& c : doc->document->children) c->parent.reset();
  doc->document->children.clear();
  for (auto& c : result.doc_node->children) {
    c->parent = doc->document;
    set_doc_recursive(c, doc);
    doc->document->children.push_back(c);
  }
  result.doc_node->children.clear();
  std::string method = xslt_output_method(result.output, doc->document);
  if (method == "xml" && !result.output.omit_decl) {
    doc->decl = "<?xml version=\"" +
                (result.output.version.empty() ? std::string("1.0")
                                               : result.output.version) +
                "\" encoding=\"" +
                (result.output.encoding.empty() ? std::string("UTF-16")
                                                : result.output.encoding) +
                "\"?>";
  } else {
    doc->decl.clear();
  }
  doc->err = ParseErrorInfo();
  return S_OK_;
}
// Write result bytes to a foreign ISequentialStream (QI first).
int xslt_write_stream(void* stream_obj, const std::string& bytes,
                      std::string* err) {
  static const u8 k_iid_seqstream[16] = {
      0x30, 0x3A, 0x73, 0x0C, 0x1C, 0x2A, 0xCE, 0x11,
      0xAD, 0xE5, 0x00, 0xAA, 0x00, 0x44, 0x77, 0x3D};
  typedef int(TRT_GUEST_ABI* FnQI)(void*, const void*, void**);
  typedef u32(TRT_GUEST_ABI* FnRelease)(void*);
  typedef int(TRT_GUEST_ABI* FnWrite)(void*, const void*, u32, u32*);
  void** vtbl = *(void***)stream_obj;
  void* seq = nullptr;
  int hr = ((FnQI)vtbl[0])(stream_obj, k_iid_seqstream, &seq);
  if (hr != 0 || !seq) {
    *err = "output object does not implement ISequentialStream";
    return E_NOINTERFACE_;
  }
  void** svtbl = *(void***)seq;
  u32 written = 0;
  hr = ((FnWrite)svtbl[4])(seq, bytes.data(), (u32)bytes.size(), &written);
  ((FnRelease)svtbl[2])(seq);
  if (hr != 0 || written != bytes.size()) {
    *err = "ISequentialStream::Write failed for transform output";
    return E_FAIL_;
  }
  return S_OK_;
}
int xslt_deliver_result(ComObj* source, ComObj* stylesheet,
                        XTransformResult& result, Variant dest) {
  if (dest.vt != VT_UNKNOWN_ && dest.vt != 9 /*VT_DISPATCH*/) {
    log_line("msxml: transformNodeToObject destination VARIANT type " +
             std::to_string(dest.vt) +
             " unsupported (DOMDocument or IStream) -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  if (!dest.ptr) return E_INVALIDARG_;
  if (msxml_is_ours(dest.ptr)) {
    ComObj* dest_obj = (ComObj*)dest.ptr;
    if (dest_obj->kind != Kind::Document) {
      log_line("msxml: transformNodeToObject destination is not a "
               "DOMDocument -> E_INVALIDARG");
      return E_INVALIDARG_;
    }
    return xslt_fill_document(dest_obj, result);
  }
  std::string err;
  std::string bytes = xslt_encode_output(
      xslt_serialize_result(result.doc_node, result.output, false),
      result.output.encoding);
  int hr = xslt_write_stream(dest.ptr, bytes, &err);
  if (hr != S_OK_) xslt_record_error(source, stylesheet, err);
  return hr;
}
int TRT_GUEST_ABI node_transform_node_to_object(ComObj* self,
                                                ComObj* stylesheet,
                                                Variant dest) {
  if (!stylesheet) {
    log_line("msxml: transformNodeToObject with NULL stylesheet -> "
             "E_INVALIDARG");
    return E_INVALIDARG_;
  }
  XTransformResult result;
  std::string err;
  if (!xslt_do_transform(self, stylesheet, nullptr, {}, "", &result,
                         &err)) {
    xslt_record_error(self, stylesheet, err);
    return E_FAIL_;
  }
  return xslt_deliver_result(self, stylesheet, result, dest);
}

// ---- IXSLTemplate ----
int TRT_GUEST_ABI xsltmpl_putref_stylesheet(ComObj* self, ComObj* node) {
  if (!node) {
    self->xsl_sheet.reset();
    self->xsl_has_stylesheet = false;
    return S_OK_;
  }
  if (!msxml_is_dom_node(node)) {
    log_line("msxml: IXSLTemplate stylesheet is not an MSXML DOM node "
             "-> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  std::string err;
  auto sheet = xslt_compile(node->r, &err);
  if (!sheet) {
    xslt_record_error(nullptr, node, err);
    return E_FAIL_;
  }
  self->xsl_sheet = sheet;
  self->xsl_stylesheet_ref = node->r;
  self->xsl_has_stylesheet = true;
  return S_OK_;
}
int TRT_GUEST_ABI xsltmpl_get_stylesheet(ComObj* self, void** out) {
  if (!out) return E_INVALIDARG_;
  if (!self->xsl_has_stylesheet) {
    *out = nullptr;
    return S_OK_;
  }
  return out_node(self->xsl_stylesheet_ref, out);
}
int TRT_GUEST_ABI xsltmpl_create_processor(ComObj* self, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!self->xsl_has_stylesheet) {
    log_line("msxml: IXSLTemplate::createProcessor with no stylesheet "
             "-> E_FAIL");
    return E_FAIL_;
  }
  ComObj* o = new_obj(Kind::XslProcessor, k_xslprocessor_vtbl);
  o->xsl_sheet = self->xsl_sheet;
  o->xsl_stylesheet_ref = self->xsl_stylesheet_ref;
  o->xsl_has_stylesheet = true;
  self->ref.fetch_add(1);
  o->xsl_owner = self;
  *out = o;
  return S_OK_;
}

// ---- IXSLProcessor ----
// Slot order (IDispatch prefix 0..6): put_input, get_input,
// get_ownerTemplate, setStartMode, get_startMode, get_startModeURI,
// put_output, get_output, transform, reset, get_readyState,
// addParameter, addObject, get_stylesheet.
bool xslt_variant_to_value(Variant v, XsltValue* out, std::string* err) {
  switch (v.vt) {
    case VT_BSTR_:
      *out = XsltValue::make_string(utf8_from_bstr(v.bstrVal));
      return true;
    case VT_I4_:
      *out = XsltValue::make_number(v.lVal);
      return true;
    case 5: {  // VT_R8
      double d;
      memcpy(&d, &v.raw, sizeof(d));
      *out = XsltValue::make_number(d);
      return true;
    }
    case 4: {  // VT_R4
      float f;
      u32 bits = (u32)v.raw;
      memcpy(&f, &bits, sizeof(f));
      *out = XsltValue::make_number(f);
      return true;
    }
    case VT_BOOL_:
      *out = XsltValue::make_bool(v.boolVal != VARIANT_FALSE_);
      return true;
    case VT_UNKNOWN_:
    case 9: {  // VT_DISPATCH
      if (!v.ptr || !msxml_is_ours(v.ptr)) {
        *err = "parameter object is not an MSXML DOM node from this bridge";
        return false;
      }
      ComObj* o = (ComObj*)v.ptr;
      if (o->kind == Kind::NodeList) {
        *out = XsltValue::make_nodes(o->items);
        return true;
      }
      if (msxml_is_dom_node(o)) {
        *out = XsltValue::make_nodes({o->r});
        return true;
      }
      *err = "parameter object is not a DOM node/node-list";
      return false;
    }
    default:
      *err = "unsupported parameter VARIANT type " + std::to_string(v.vt);
      return false;
  }
}
int TRT_GUEST_ABI xslproc_put_input(ComObj* self, Variant input) {
  if (input.vt != VT_UNKNOWN_ && input.vt != 9) {
    log_line("msxml: IXSLProcessor input VARIANT type unsupported -> "
             "E_INVALIDARG");
    return E_INVALIDARG_;
  }
  if (!input.ptr || !msxml_is_dom_node((ComObj*)input.ptr)) {
    log_line("msxml: IXSLProcessor input is not an MSXML DOM node -> "
             "E_INVALIDARG");
    return E_INVALIDARG_;
  }
  self->xsl_input = ((ComObj*)input.ptr)->r;
  self->xsl_has_input = true;
  return S_OK_;
}
int TRT_GUEST_ABI xslproc_get_input(ComObj* self, Variant* out) {
  if (!out) return E_INVALIDARG_;
  memset(out, 0, sizeof(*out));
  if (!self->xsl_has_input) {
    out->vt = VT_EMPTY_;
    return S_OK_;
  }
  void* node = nullptr;
  int hr = out_node(self->xsl_input, &node);
  if (hr != S_OK_) return hr;
  out->vt = VT_UNKNOWN_;
  out->ptr = node;
  return S_OK_;
}
int TRT_GUEST_ABI xslproc_get_owner_template(ComObj* self, void** out) {
  if (!out) return E_INVALIDARG_;
  if (!self->xsl_owner) {
    *out = nullptr;
    return S_OK_;
  }
  self->xsl_owner->ref.fetch_add(1);
  *out = self->xsl_owner;
  return S_OK_;
}
int TRT_GUEST_ABI xslproc_set_start_mode(ComObj* self, u16* mode, u16* uri) {
  if (uri && !utf8_from_bstr(uri).empty()) {
    log_line("msxml: IXSLProcessor setStartMode with namespace URI -> "
             "E_FAIL (namespaces are not resolved)");
    return E_FAIL_;
  }
  self->xsl_start_mode = utf8_from_bstr(mode);
  return S_OK_;
}
int TRT_GUEST_ABI xslproc_get_start_mode(ComObj* self, u16** out) {
  return out_bstr(self->xsl_start_mode, out);
}
int TRT_GUEST_ABI xslproc_get_start_mode_uri(ComObj*, u16** out) {
  return out_bstr("", out);
}
void xslproc_release_output(ComObj* self) {
  if (!self->xsl_output_obj) return;
  if (self->xsl_output_is_stream) {
    typedef u32(TRT_GUEST_ABI* FnRelease)(void*);
    void** vtbl = *(void***)self->xsl_output_obj;
    ((FnRelease)vtbl[2])(self->xsl_output_obj);
  } else {
    com_release(self->xsl_output_obj);
  }
  self->xsl_output_obj = nullptr;
  self->xsl_output_is_stream = false;
}
int TRT_GUEST_ABI xslproc_put_output(ComObj* self, Variant output) {
  if (output.vt == VT_EMPTY_ || output.vt == VT_NULL_) {
    if (self->xsl_output_obj) {
      xslproc_release_output(self);
    }
    self->xsl_output_is_stream = false;
    return S_OK_;
  }
  if (output.vt != VT_UNKNOWN_ && output.vt != 9) {
    log_line("msxml: IXSLProcessor output VARIANT type unsupported "
             "(DOMDocument or IStream) -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  if (!output.ptr) return E_INVALIDARG_;
  if (msxml_is_ours(output.ptr) &&
      ((ComObj*)output.ptr)->kind != Kind::Document) {
    log_line("msxml: IXSLProcessor output is not a DOMDocument -> "
             "E_INVALIDARG");
    return E_INVALIDARG_;
  }
  if (self->xsl_output_obj) xslproc_release_output(self);
  self->xsl_output_obj = (ComObj*)output.ptr;
  self->xsl_output_is_stream = !msxml_is_ours(output.ptr);
  if (self->xsl_output_is_stream) {
    typedef u32(TRT_GUEST_ABI* FnAddRef)(void*);
    void** vtbl = *(void***)output.ptr;
    ((FnAddRef)vtbl[1])(output.ptr);
  } else {
    self->xsl_output_obj->ref.fetch_add(1);
  }
  return S_OK_;
}
int TRT_GUEST_ABI xslproc_get_output(ComObj* self, Variant* out) {
  if (!out) return E_INVALIDARG_;
  memset(out, 0, sizeof(*out));
  if (self->xsl_output_obj) {
    if (self->xsl_output_is_stream) {
      typedef u32(TRT_GUEST_ABI* FnAddRef)(void*);
      void** vtbl = *(void***)self->xsl_output_obj;
      ((FnAddRef)vtbl[1])(self->xsl_output_obj);
    } else {
      self->xsl_output_obj->ref.fetch_add(1);
    }
    out->vt = VT_UNKNOWN_;
    out->ptr = self->xsl_output_obj;
    return S_OK_;
  }
  if (self->xsl_has_output_text) {
    var_set_bstr(out, self->xsl_output_text);
    return S_OK_;
  }
  out->vt = VT_EMPTY_;
  return S_OK_;
}
int TRT_GUEST_ABI xslproc_transform(ComObj* self, i16* done) {
  if (done) *done = VARIANT_FALSE_;
  if (!self->xsl_has_stylesheet) {
    log_line("msxml: IXSLProcessor transform with no stylesheet -> E_FAIL");
    return E_FAIL_;
  }
  if (!self->xsl_has_input) {
    log_line("msxml: IXSLProcessor transform with no input -> E_FAIL");
    return E_FAIL_;
  }
  // Wrap the input reference in a temporary ComObj for the shared path.
  ComObj* source = wrap_ref(self->xsl_input);
  XTransformResult result;
  std::string err;
  bool ok = xslt_do_transform(source, nullptr, self->xsl_sheet,
                              self->xsl_params, self->xsl_start_mode,
                              &result, &err);
  if (!ok) {
    xslt_record_error(source, nullptr, err);
    com_release(source);
    self->xsl_ready_state = 4;
    return E_FAIL_;
  }
  int hr = S_OK_;
  if (self->xsl_output_obj) {
    Variant dest;
    memset(&dest, 0, sizeof(dest));
    dest.vt = VT_UNKNOWN_;
    dest.ptr = self->xsl_output_obj;
    hr = xslt_deliver_result(source, nullptr, result, dest);
  } else {
    self->xsl_output_text = result.text;
    self->xsl_has_output_text = true;
  }
  com_release(source);
  self->xsl_ready_state = 4;
  if (hr == S_OK_ && done) *done = VARIANT_TRUE_;
  return hr;
}
int TRT_GUEST_ABI xslproc_reset(ComObj* self) {
  // Per MSXML docs: back to pre-transform state; input/parameters kept.
  self->xsl_output_text.clear();
  self->xsl_has_output_text = false;
  self->xsl_ready_state = 0;
  return S_OK_;
}
int TRT_GUEST_ABI xslproc_get_ready_state(ComObj* self, i32* out) {
  if (!out) return E_INVALIDARG_;
  *out = (i32)self->xsl_ready_state;
  return S_OK_;
}
int TRT_GUEST_ABI xslproc_add_parameter(ComObj* self, u16* name,
                                        Variant value, u16* uri) {
  if (!name) return E_INVALIDARG_;
  if (uri && !utf8_from_bstr(uri).empty()) {
    log_line("msxml: IXSLProcessor addParameter with namespace URI -> "
             "E_FAIL (namespaces are not resolved)");
    return E_FAIL_;
  }
  std::string pname = utf8_from_bstr(name);
  if (value.vt == VT_EMPTY_ || value.vt == VT_NULL_) {
    self->xsl_params.erase(pname);  // documented removal signal
    return S_OK_;
  }
  XsltValue v;
  std::string err;
  if (!xslt_variant_to_value(value, &v, &err)) {
    log_line("msxml: IXSLProcessor addParameter '" + pname + "': " + err +
             " -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  self->xsl_params[pname] = v;
  return S_OK_;
}
int TRT_GUEST_ABI xslproc_add_object(ComObj*, void*, u16*) {
  return notimpl("IXSLProcessor::addObject (extension/script objects "
                 "are not implemented)");
}
int TRT_GUEST_ABI xslproc_get_stylesheet(ComObj* self, void** out) {
  if (!out) return E_INVALIDARG_;
  if (!self->xsl_has_stylesheet) {
    *out = nullptr;
    return S_OK_;
  }
  return out_node(self->xsl_stylesheet_ref, out);
}

int select_common(ComObj* self, u16* query, std::vector<NodeRef>* results) {
  if (!query) return E_INVALIDARG_;
  std::string q = utf8_from_bstr(query);
  if (trim(q).empty()) return E_INVALIDARG_;
  if (!xpath_select(self->r, q, results)) {
    log_line("msxml: unsupported XPath '" + q +
             "' -> E_FAIL (subset: paths, //, *, node(), @attr, text(), "
             "[n], [@a], [@a='v'], [child], [child='t'], |)");
    return E_FAIL_;
  }
  return S_OK_;
}
int TRT_GUEST_ABI node_select_nodes(ComObj* self, u16* query, void** out) {
  std::vector<NodeRef> results;
  int hr = select_common(self, query, &results);
  if (hr != S_OK_) return hr;
  return out_list(std::move(results), out);
}
int TRT_GUEST_ABI node_select_single_node(ComObj* self, u16* query,
                                          void** out) {
  if (!out) return E_INVALIDARG_;
  std::vector<NodeRef> results;
  int hr = select_common(self, query, &results);
  if (hr != S_OK_) return hr;
  if (results.empty()) { *out = nullptr; return S_OK_; }
  return out_node(results.front(), out);
}
int TRT_GUEST_ABI node_get_parsed(ComObj*, i16* out) {
  if (!out) return E_INVALIDARG_;
  *out = VARIANT_TRUE_;
  return S_OK_;
}
int TRT_GUEST_ABI node_get_namespace_uri(ComObj*, u16** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;  // namespaces are not resolved; truthful NULL
  return S_OK_;
}
int TRT_GUEST_ABI node_get_prefix(ComObj* self, u16** out) {
  if (!out) return E_INVALIDARG_;
  std::string name = node_name(self->r);
  size_t colon = name.find(':');
  if (colon == std::string::npos || ref_type(self->r) == NODE_TEXT ||
      ref_type(self->r) == NODE_DOCUMENT) {
    *out = nullptr;
    return S_OK_;
  }
  return out_bstr(name.substr(0, colon), out);
}
int TRT_GUEST_ABI node_get_base_name(ComObj* self, u16** out) {
  std::string name = node_name(self->r);
  size_t colon = name.find(':');
  if (colon != std::string::npos &&
      (ref_type(self->r) == NODE_ELEMENT || ref_type(self->r) == NODE_ATTRIBUTE))
    name = name.substr(colon + 1);
  return out_bstr(name, out);
}
// node_transform_node_to_object is defined with the XSLT COM block above.

// ---- IXMLDOMElement ----
int TRT_GUEST_ABI elem_get_tag_name(ComObj* self, u16** out) {
  return out_bstr(self->r.node ? self->r.node->name : std::string(), out);
}
int TRT_GUEST_ABI elem_get_attribute(ComObj* self, u16* name, Variant* out) {
  if (!out || !name) return E_INVALIDARG_;
  std::string n = utf8_from_bstr(name);
  const std::string* v =
      self->r.node ? find_attr(*self->r.node, n) : nullptr;
  if (!v) { var_set_null(out); return S_OK_; }  // MSXML: VT_NULL when absent
  var_set_bstr(out, *v);
  return S_OK_;
}
int TRT_GUEST_ABI elem_set_attribute(ComObj* self, u16* name, Variant value) {
  if (!name || !self->r.node) return E_INVALIDARG_;
  std::string v;
  if (!var_to_utf8(&value, &v)) {
    log_line("msxml: setAttribute VARIANT type unsupported -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  set_attr(*self->r.node, utf8_from_bstr(name), v);
  return S_OK_;
}
int TRT_GUEST_ABI elem_remove_attribute(ComObj* self, u16* name) {
  if (!name || !self->r.node) return E_INVALIDARG_;
  remove_attr(*self->r.node, utf8_from_bstr(name));
  return S_OK_;  // MSXML: removing an absent attribute succeeds
}
int TRT_GUEST_ABI elem_get_attribute_node(ComObj* self, u16* name, void** out) {
  if (!out || !name) return E_INVALIDARG_;
  std::string n = utf8_from_bstr(name);
  if (!self->r.node || !find_attr(*self->r.node, n)) {
    *out = nullptr;
    return S_OK_;
  }
  return out_node(ref_attr(self->r.node, n), out);
}
int TRT_GUEST_ABI elem_set_attribute_node(ComObj* self, ComObj* attr,
                                          void** out) {
  if (!attr || !attr->r.is_attr || !self->r.node) return E_INVALIDARG_;
  std::string n = attr->r.attr_name;
  std::string old;
  bool had = false;
  if (const std::string* v = find_attr(*self->r.node, n)) {
    had = true;
    old = *v;
  }
  set_attr(*self->r.node, n, attr_value(attr->r));
  if (out) {
    if (!had) { *out = nullptr; return S_OK_; }
    NodeRef r = ref_attr(self->r.node, n);
    r.attr_owner = nullptr;
    r.attr_snapshot = old;
    return out_node(r, out);
  }
  return S_OK_;
}
int TRT_GUEST_ABI elem_remove_attribute_node(ComObj* self, ComObj* attr,
                                             void** out) {
  if (!attr || !attr->r.is_attr || !self->r.node) return E_INVALIDARG_;
  std::string n = attr->r.attr_name;
  const std::string* v = find_attr(*self->r.node, n);
  if (!v) {
    log_line("msxml: removeAttributeNode attribute not present -> E_FAIL");
    return E_FAIL_;
  }
  NodeRef r = ref_attr(self->r.node, n);
  r.attr_owner = nullptr;
  r.attr_snapshot = *v;
  remove_attr(*self->r.node, n);
  if (out) return out_node(r, out);
  return S_OK_;
}
void collect_by_tag(const std::shared_ptr<XmlNode>& n, const std::string& tag,
                    std::vector<NodeRef>* out) {
  for (auto& c : n->children) {
    if (c->type == NODE_ELEMENT && (tag == "*" || c->name == tag))
      out->push_back(ref_of(c));
    collect_by_tag(c, tag, out);
  }
}
int get_elements_by_tag_name(ComObj* self, u16* tag, void** out) {
  if (!tag) return E_INVALIDARG_;
  std::vector<NodeRef> items;
  if (!self->r.is_attr && self->r.node)
    collect_by_tag(self->r.node, utf8_from_bstr(tag), &items);
  return out_list(std::move(items), out);
}
int TRT_GUEST_ABI elem_get_elements_by_tag_name(ComObj* self, u16* tag,
                                                void** out) {
  return get_elements_by_tag_name(self, tag, out);
}
void normalize_tree(const std::shared_ptr<XmlNode>& n) {
  std::vector<std::shared_ptr<XmlNode>> kept;
  for (auto& c : n->children) {
    if (c->type == NODE_TEXT) {
      if (c->value.empty()) { c->parent.reset(); continue; }
      if (!kept.empty() && kept.back()->type == NODE_TEXT) {
        kept.back()->value += c->value;
        c->parent.reset();
        continue;
      }
    }
    kept.push_back(c);
  }
  n->children = kept;
  for (auto& c : n->children) normalize_tree(c);
}
int TRT_GUEST_ABI elem_normalize(ComObj* self) {
  if (self->r.node) normalize_tree(self->r.node);
  return S_OK_;
}

// ---- IXMLDOMAttribute ----
int TRT_GUEST_ABI attr_get_name(ComObj* self, u16** out) {
  return out_bstr(self->r.attr_name, out);
}
int TRT_GUEST_ABI attr_get_value(ComObj* self, Variant* out) {
  if (!out) return E_INVALIDARG_;
  var_set_bstr(out, attr_value(self->r));
  return S_OK_;
}
int TRT_GUEST_ABI attr_put_value(ComObj* self, Variant value) {
  return node_put_node_value(self, value);
}

// ---- IXMLDOMCharacterData (text/comment/cdata) ----
int TRT_GUEST_ABI cd_get_data(ComObj* self, u16** out) {
  return out_bstr(self->r.node ? self->r.node->value : std::string(), out);
}
int TRT_GUEST_ABI cd_put_data(ComObj* self, u16* data) {
  if (self->r.node) self->r.node->value = utf8_from_bstr(data);
  return S_OK_;
}
int TRT_GUEST_ABI cd_get_length(ComObj* self, i32* out) {
  if (!out) return E_INVALIDARG_;
  std::string v = self->r.node ? self->r.node->value : std::string();
  *out = (i32)utf8_to_utf16(v).size();
  return S_OK_;
}
// CharacterData offsets are in UTF-16 code units in MSXML; convert via
// UTF-16 round-trip for correctness on non-ASCII.
std::string cd_slice(const std::string& v, long offset, long count) {
  std::vector<u16> w = utf8_to_utf16(v);
  if (offset < 0 || offset > (long)w.size()) return std::string();
  long avail = (long)w.size() - offset;
  if (count < 0 || count > avail) count = avail;
  return utf16_to_utf8(w.data() + offset, (size_t)count);
}
int TRT_GUEST_ABI cd_substring_data(ComObj* self, i32 offset, i32 count,
                                    u16** out) {
  std::string v = self->r.node ? self->r.node->value : std::string();
  if (offset < 0 || offset > (i32)utf8_to_utf16(v).size()) {
    log_line("msxml: substringData offset out of range -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  return out_bstr(cd_slice(v, offset, count), out);
}
int TRT_GUEST_ABI cd_append_data(ComObj* self, u16* data) {
  if (self->r.node) self->r.node->value += utf8_from_bstr(data);
  return S_OK_;
}
int TRT_GUEST_ABI cd_insert_data(ComObj*, i32, u16*) {
  return notimpl("CharacterData::insertData");
}
int TRT_GUEST_ABI cd_delete_data(ComObj*, i32, i32) {
  return notimpl("CharacterData::deleteData");
}
int TRT_GUEST_ABI cd_replace_data(ComObj*, i32, i32, u16*) {
  return notimpl("CharacterData::replaceData");
}
int TRT_GUEST_ABI text_split_text(ComObj*, i32, void** out) {
  if (out) *out = nullptr;
  return notimpl("IXMLDOMText::splitText");
}

// ---- IXMLDOMProcessingInstruction ----
int TRT_GUEST_ABI pi_get_target(ComObj* self, u16** out) {
  return out_bstr(self->r.node ? self->r.node->name : std::string(), out);
}
int TRT_GUEST_ABI pi_get_data(ComObj* self, u16** out) {
  return cd_get_data(self, out);
}
int TRT_GUEST_ABI pi_put_data(ComObj* self, u16* data) {
  return cd_put_data(self, data);
}

// ---- IXMLDOMNodeList ----
int TRT_GUEST_ABI list_get_item(ComObj* self, i32 index, void** out) {
  if (!out) return E_INVALIDARG_;
  if (index < 0 || index >= (i32)self->items.size()) {
    *out = nullptr;
    return S_OK_;
  }
  return out_node(self->items[(size_t)index], out);
}
int TRT_GUEST_ABI list_get_length(ComObj* self, i32* out) {
  if (!out) return E_INVALIDARG_;
  *out = (i32)self->items.size();
  return S_OK_;
}
int TRT_GUEST_ABI list_next_node(ComObj* self, void** out) {
  if (!out) return E_INVALIDARG_;
  if (self->iter >= self->items.size()) { *out = nullptr; return S_OK_; }
  return out_node(self->items[self->iter++], out);
}
int TRT_GUEST_ABI list_reset(ComObj* self) {
  self->iter = 0;
  return S_OK_;
}
int TRT_GUEST_ABI list_get_new_enum(ComObj*, void** out) {
  if (out) *out = nullptr;
  return notimpl("IXMLDOMNodeList::get__newEnum (no enumerator)");
}

// ---- IXMLDOMNamedNodeMap (live view over element attributes) ----
int TRT_GUEST_ABI map_get_named_item(ComObj* self, u16* name, void** out) {
  if (!out || !name) return E_INVALIDARG_;
  std::string n = utf8_from_bstr(name);
  if (!self->r.node || !find_attr(*self->r.node, n)) {
    *out = nullptr;
    return S_OK_;
  }
  return out_node(ref_attr(self->r.node, n), out);
}
int TRT_GUEST_ABI map_set_named_item(ComObj* self, ComObj* item, void** out) {
  if (!item || !item->r.is_attr || !self->r.node) return E_INVALIDARG_;
  std::string n = item->r.attr_name;
  const std::string* old = find_attr(*self->r.node, n);
  NodeRef old_ref;
  bool had = old != nullptr;
  if (had) {
    old_ref = ref_attr(self->r.node, n);
    old_ref.attr_owner = nullptr;
    old_ref.attr_snapshot = *old;
  }
  set_attr(*self->r.node, n, attr_value(item->r));
  if (out) {
    if (!had) { *out = nullptr; return S_OK_; }
    return out_node(old_ref, out);
  }
  return S_OK_;
}
int TRT_GUEST_ABI map_remove_named_item(ComObj* self, u16* name, void** out) {
  if (!name || !self->r.node) return E_INVALIDARG_;
  std::string n = utf8_from_bstr(name);
  const std::string* v = find_attr(*self->r.node, n);
  if (!v) {
    log_line("msxml: removeNamedItem '" + n + "' not present -> E_FAIL");
    return E_FAIL_;
  }
  NodeRef r = ref_attr(self->r.node, n);
  r.attr_owner = nullptr;
  r.attr_snapshot = *v;
  remove_attr(*self->r.node, n);
  if (out) return out_node(r, out);
  return S_OK_;
}
int TRT_GUEST_ABI map_get_item(ComObj* self, i32 index, void** out) {
  if (!out) return E_INVALIDARG_;
  if (!self->r.node || index < 0 ||
      index >= (i32)self->r.node->attrs.size()) {
    *out = nullptr;
    return S_OK_;
  }
  return out_node(
      ref_attr(self->r.node, self->r.node->attrs[(size_t)index].first), out);
}
int TRT_GUEST_ABI map_get_length(ComObj* self, i32* out) {
  if (!out) return E_INVALIDARG_;
  *out = self->r.node ? (i32)self->r.node->attrs.size() : 0;
  return S_OK_;
}
int TRT_GUEST_ABI map_get_qualified_item(ComObj* self, u16* base, u16* ns,
                                         void** out) {
  if (!ns || utf8_from_bstr(ns).empty())
    return map_get_named_item(self, base, out);
  if (out) *out = nullptr;
  return notimpl("getQualifiedItem with namespace (namespaces not resolved)");
}
int TRT_GUEST_ABI map_remove_qualified_item(ComObj* self, u16* base, u16* ns,
                                            void** out) {
  if (!ns || utf8_from_bstr(ns).empty())
    return map_remove_named_item(self, base, out);
  if (out) *out = nullptr;
  return notimpl("removeQualifiedItem with namespace (namespaces not resolved)");
}
int TRT_GUEST_ABI map_next_node(ComObj* self, void** out) {
  if (!out) return E_INVALIDARG_;
  if (!self->r.node || self->iter >= self->r.node->attrs.size()) {
    *out = nullptr;
    return S_OK_;
  }
  return out_node(
      ref_attr(self->r.node, self->r.node->attrs[self->iter++].first), out);
}
int TRT_GUEST_ABI map_reset(ComObj* self) {
  self->iter = 0;
  return S_OK_;
}
int TRT_GUEST_ABI map_get_new_enum(ComObj*, void** out) {
  if (out) *out = nullptr;
  return notimpl("IXMLDOMNamedNodeMap::get__newEnum (no enumerator)");
}

// ---- IXMLDOMParseError ----
int TRT_GUEST_ABI perr_get_error_code(ComObj* self, i32* out) {
  if (!out) return E_INVALIDARG_;
  *out = self->doc ? (i32)self->doc->err.code : 0;
  return S_OK_;
}
int TRT_GUEST_ABI perr_get_url(ComObj* self, u16** out) {
  return out_bstr(self->doc ? self->doc->url : std::string(), out);
}
int TRT_GUEST_ABI perr_get_reason(ComObj* self, u16** out) {
  return out_bstr(self->doc ? self->doc->err.reason : std::string(), out);
}
int TRT_GUEST_ABI perr_get_src_text(ComObj* self, u16** out) {
  return out_bstr(self->doc ? self->doc->err.src_text : std::string(), out);
}
int TRT_GUEST_ABI perr_get_line(ComObj* self, i32* out) {
  if (!out) return E_INVALIDARG_;
  *out = self->doc ? (i32)self->doc->err.line : 0;
  return S_OK_;
}
int TRT_GUEST_ABI perr_get_linepos(ComObj* self, i32* out) {
  if (!out) return E_INVALIDARG_;
  *out = self->doc ? (i32)self->doc->err.col : 0;
  return S_OK_;
}
int TRT_GUEST_ABI perr_get_filepos(ComObj* self, i32* out) {
  if (!out) return E_INVALIDARG_;
  *out = self->doc ? (i32)self->doc->err.filepos : 0;
  return S_OK_;
}

// ---- IXMLDOMDocument ----
std::shared_ptr<DocState> self_doc(ComObj* self) {
  if (self->doc) return self->doc;
  return ref_doc(self->r);
}

int TRT_GUEST_ABI doc_get_doctype(ComObj* self, void** out) {
  if (self->r.node)
    for (auto& c : self->r.node->children)
      if (c->type == NODE_DOCTYPE) return out_node(ref_of(c), out);
  return out_node_or_null(nullptr, out);
}
int TRT_GUEST_ABI doc_get_implementation(ComObj*, void** out) {
  if (out) *out = nullptr;
  return notimpl("get_implementation (IXMLDOMImplementation not provided)");
}
std::shared_ptr<XmlNode> document_element(const std::shared_ptr<XmlNode>& doc) {
  if (!doc) return nullptr;
  for (auto& c : doc->children)
    if (c->type == NODE_ELEMENT) return c;
  return nullptr;
}
int TRT_GUEST_ABI doc_get_document_element(ComObj* self, void** out) {
  return out_node_or_null(document_element(self->r.node), out);
}
int TRT_GUEST_ABI doc_putref_document_element(ComObj* self, ComObj* elem) {
  if (!elem || elem->r.is_attr || !elem->r.node ||
      elem->r.node->type != NODE_ELEMENT || !self->r.node)
    return E_INVALIDARG_;
  auto old = document_element(self->r.node);
  auto child = elem->r.node;
  detach(child);
  child->parent = self->r.node;
  if (self->r.node->doc) set_doc_recursive(child, self->r.node->doc);
  if (old) {
    auto& v = self->r.node->children;
    for (size_t i = 0; i < v.size(); ++i)
      if (v[i] == old) { v[i] = child; old->parent.reset(); return S_OK_; }
  }
  self->r.node->children.push_back(child);
  return S_OK_;
}
int create_typed(ComObj* self, int type, const std::string& name,
                 const std::string& value, void** out) {
  auto doc = self_doc(self);
  auto n = make_node(type, name, value, doc);
  return out_node(ref_of(n), out);
}
int TRT_GUEST_ABI doc_create_element(ComObj* self, u16* tag, void** out) {
  if (!tag) return E_INVALIDARG_;
  std::string name = utf8_from_bstr(tag);
  if (!xpath_name_ok(name)) {
    log_line("msxml: createElement invalid name '" + name + "' -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  return create_typed(self, NODE_ELEMENT, name, "", out);
}
int TRT_GUEST_ABI doc_create_document_fragment(ComObj*, void** out) {
  if (out) *out = nullptr;
  return notimpl("createDocumentFragment");
}
int TRT_GUEST_ABI doc_create_text_node(ComObj* self, u16* data, void** out) {
  return create_typed(self, NODE_TEXT, "", utf8_from_bstr(data), out);
}
int TRT_GUEST_ABI doc_create_comment(ComObj* self, u16* data, void** out) {
  return create_typed(self, NODE_COMMENT, "", utf8_from_bstr(data), out);
}
int TRT_GUEST_ABI doc_create_cdata(ComObj* self, u16* data, void** out) {
  return create_typed(self, NODE_CDATA, "", utf8_from_bstr(data), out);
}
int TRT_GUEST_ABI doc_create_pi(ComObj* self, u16* target, u16* data,
                                void** out) {
  if (!target) return E_INVALIDARG_;
  return create_typed(self, NODE_PI, utf8_from_bstr(target),
                      utf8_from_bstr(data), out);
}
int TRT_GUEST_ABI doc_create_attribute(ComObj* self, u16* name, void** out) {
  if (!name) return E_INVALIDARG_;
  std::string n = utf8_from_bstr(name);
  if (!xpath_name_ok(n)) return E_INVALIDARG_;
  (void)self;
  NodeRef r;
  r.is_attr = true;
  r.attr_name = n;
  return out_node(r, out);
}
int TRT_GUEST_ABI doc_create_entity_reference(ComObj*, u16*, void** out) {
  if (out) *out = nullptr;
  return notimpl("createEntityReference (no DTD entities)");
}
int TRT_GUEST_ABI doc_get_elements_by_tag_name(ComObj* self, u16* tag,
                                               void** out) {
  return get_elements_by_tag_name(self, tag, out);
}
int TRT_GUEST_ABI doc_create_node(ComObj* self, Variant type, u16* name,
                                  u16* ns_uri, void** out) {
  if (!out) return E_INVALIDARG_;
  int node_type = 0;
  if (type.vt == VT_I4_) node_type = type.lVal;
  else if (type.vt == VT_BSTR_) {
    std::string t = utf8_from_bstr(type.bstrVal);
    if (t == "element") node_type = NODE_ELEMENT;
    else if (t == "attribute") node_type = NODE_ATTRIBUTE;
    else if (t == "text") node_type = NODE_TEXT;
    else if (t == "cdatasection") node_type = NODE_CDATA;
    else if (t == "comment") node_type = NODE_COMMENT;
    else if (t == "processinginstruction") node_type = NODE_PI;
  }
  std::string n = utf8_from_bstr(name);
  if (ns_uri && !utf8_from_bstr(ns_uri).empty()) {
    auto doc = self_doc(self);
    if (doc && !doc->logged_no_ns) {
      doc->logged_no_ns = true;
      log_line("msxml: createNode with namespaceURI: node created, "
               "namespaces are not resolved");
    }
  }
  switch (node_type) {
    case NODE_ELEMENT: return create_typed(self, NODE_ELEMENT, n, "", out);
    case NODE_ATTRIBUTE: {
      NodeRef r;
      r.is_attr = true;
      r.attr_name = n;
      return out_node(r, out);
    }
    case NODE_TEXT: return create_typed(self, NODE_TEXT, "", "", out);
    case NODE_CDATA: return create_typed(self, NODE_CDATA, "", "", out);
    case NODE_COMMENT: return create_typed(self, NODE_COMMENT, "", "", out);
    case NODE_PI: return create_typed(self, NODE_PI, n, "", out);
    default:
      log_line("msxml: createNode unsupported node type -> E_INVALIDARG");
      return E_INVALIDARG_;
  }
}
int TRT_GUEST_ABI doc_node_from_id(ComObj*, u16*, void** out) {
  if (out) *out = nullptr;
  return notimpl("nodeFromID (no DTD ID typing)");
}

// Parse UTF-8 text into the document, replacing its tree. MSXML semantics:
// parse failure is reported via *ok + parseError, not the HRESULT.
int doc_parse_utf8(ComObj* self, const std::string& utf8, i16* ok) {
  auto doc = self_doc(self);
  if (!doc || !doc->document) return E_FAIL_;
  // Clear previous tree first (MSXML behavior on load attempt).
  for (auto& c : doc->document->children) c->parent.reset();
  doc->document->children.clear();
  doc->decl.clear();
  doc->err = ParseErrorInfo();
  Parser p;
  p.s = utf8;
  p.preserve_ws = doc->preserve_ws;
  p.prohibit_dtd = doc->prohibit_dtd;
  if (!p.parse_document(doc->document, doc)) {
    doc->err = p.err;
    // Leave no partial tree behind a failed parse.
    for (auto& c : doc->document->children) c->parent.reset();
    doc->document->children.clear();
    log_line("msxml: parse failed line " + std::to_string(doc->err.line) +
             " col " + std::to_string(doc->err.col) + ": " + doc->err.reason);
    if (ok) *ok = VARIANT_FALSE_;
    return S_OK_;
  }
  doc->decl = p.decl;
  if (ok) *ok = VARIANT_TRUE_;
  return S_OK_;
}

bool read_guest_file(const std::string& utf8_path, std::string* bytes,
                     std::string* err) {
  std::vector<u16> w = utf8_to_utf16(utf8_path);
  w.push_back(0);
  void* h = trt_CreateFileW(w.data(), 0x80000000u /*GENERIC_READ*/, 1,
                            nullptr, 3 /*OPEN_EXISTING*/, 0, nullptr);
  if (!h || h == (void*)-1) {
    *err = "cannot open file '" + utf8_path + "'";
    return false;
  }
  u32 high = 0;
  u32 size = trt_GetFileSize(h, &high);
  if (high || size > 64u * 1024 * 1024) {
    trt_CloseHandle(h);
    *err = "file '" + utf8_path + "' too large for msxml load (64MB cap)";
    return false;
  }
  bytes->resize(size);
  u32 total = 0;
  while (total < size) {
    u32 got = 0;
    if (!trt_ReadFile(h, &(*bytes)[total], size - total, &got, nullptr) ||
        got == 0)
      break;
    total += got;
  }
  trt_CloseHandle(h);
  bytes->resize(total);
  return true;
}

int TRT_GUEST_ABI doc_load(ComObj* self, Variant source, i16* ok) {
  auto doc = self_doc(self);
  if (!doc) return E_FAIL_;
  if (source.vt == VT_UNKNOWN_ || source.vt == 9 /*VT_DISPATCH*/) {
    if (ok) *ok = VARIANT_FALSE_;
    return notimpl("load(IStream) (only filename load is implemented)");
  }
  if (source.vt != VT_BSTR_) {
    log_line("msxml: load VARIANT type is not VT_BSTR -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  std::string path = utf8_from_bstr(source.bstrVal);
  doc->url = path;
  if (path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0 ||
      path.rfind("ftp://", 0) == 0) {
    if (ok) *ok = VARIANT_FALSE_;
    return notimpl("load(URL) (no network fetch in msxml bridge)");
  }
  std::string bytes, err;
  if (!read_guest_file(path, &bytes, &err)) {
    for (auto& c : doc->document->children) c->parent.reset();
    doc->document->children.clear();
    doc->err = ParseErrorInfo();
    doc->err.code = -1009;
    doc->err.reason = err;
    log_line("msxml: load failed: " + err);
    if (ok) *ok = VARIANT_FALSE_;
    return S_OK_;
  }
  std::string utf8, enc_err;
  if (!decode_input(bytes, &utf8, &enc_err)) {
    for (auto& c : doc->document->children) c->parent.reset();
    doc->document->children.clear();
    doc->err = ParseErrorInfo();
    doc->err.code = -1008;
    doc->err.reason = enc_err;
    log_line("msxml: load failed: " + enc_err);
    if (ok) *ok = VARIANT_FALSE_;
    return S_OK_;
  }
  return doc_parse_utf8(self, utf8, ok);
}
int TRT_GUEST_ABI doc_get_ready_state(ComObj*, i32* out) {
  if (!out) return E_INVALIDARG_;
  *out = 4;  // complete: load is synchronous
  return S_OK_;
}
int TRT_GUEST_ABI doc_get_parse_error(ComObj* self, void** out) {
  if (!out) return E_INVALIDARG_;
  ComObj* o = new_obj(Kind::ParseError, k_parseerror_vtbl);
  o->doc = self_doc(self);
  *out = o;
  return S_OK_;
}
int TRT_GUEST_ABI doc_get_url(ComObj* self, u16** out) {
  auto doc = self_doc(self);
  if (!out) return E_INVALIDARG_;
  if (!doc || doc->url.empty()) { *out = nullptr; return S_OK_; }
  return out_bstr(doc->url, out);
}
int TRT_GUEST_ABI doc_get_async(ComObj* self, i16* out) {
  if (!out) return E_INVALIDARG_;
  auto doc = self_doc(self);
  *out = (doc && doc->async) ? VARIANT_TRUE_ : VARIANT_FALSE_;
  return S_OK_;
}
int TRT_GUEST_ABI doc_put_async(ComObj* self, i16 value) {
  auto doc = self_doc(self);
  if (doc) {
    doc->async = value != VARIANT_FALSE_;
    if (doc->async && !doc->logged_no_async) {
      doc->logged_no_async = true;
      log_line("msxml: async=true stored; load is always synchronous "
               "(readyState is 4 on return, no onreadystatechange)");
    }
  }
  return S_OK_;  // stored; load remains synchronous (documented)
}
int TRT_GUEST_ABI doc_abort(ComObj*) {
  return S_OK_;  // nothing async in flight: truthful no-op
}
int TRT_GUEST_ABI doc_load_xml(ComObj* self, u16* xml, i16* ok) {
  if (!xml || !xml[0]) {
    auto doc = self_doc(self);
    if (doc) {
      for (auto& c : doc->document->children) c->parent.reset();
      doc->document->children.clear();
      doc->err = ParseErrorInfo();
      doc->err.code = -1007;
      doc->err.reason = "empty document (loadXML given empty string)";
    }
    if (ok) *ok = VARIANT_FALSE_;
    return S_OK_;
  }
  return doc_parse_utf8(self, utf8_from_bstr(xml), ok);
}
int TRT_GUEST_ABI doc_save(ComObj* self, Variant dest) {
  if (dest.vt == VT_UNKNOWN_ || dest.vt == 9 /*VT_DISPATCH*/)
    return notimpl("save(IStream) (only filename save is implemented)");
  if (dest.vt != VT_BSTR_) {
    log_line("msxml: save VARIANT type is not VT_BSTR -> E_INVALIDARG");
    return E_INVALIDARG_;
  }
  std::string path = utf8_from_bstr(dest.bstrVal);
  std::string xml;
  if (self->r.node) serialize_node(*self->r.node, &xml);
  std::vector<u16> w = utf8_to_utf16(path);
  w.push_back(0);
  void* h = trt_CreateFileW(w.data(), 0x40000000u /*GENERIC_WRITE*/, 0,
                            nullptr, 2 /*CREATE_ALWAYS*/, 0, nullptr);
  if (!h || h == (void*)-1) {
    log_line("msxml: save cannot create file '" + path + "' -> E_FAIL");
    return E_FAIL_;
  }
  u32 written = 0;
  int ok_write = trt_WriteFile(h, xml.data(), (u32)xml.size(), &written,
                               nullptr);
  trt_CloseHandle(h);
  if (!ok_write || written != xml.size()) {
    log_line("msxml: save write to '" + path + "' failed -> E_FAIL");
    return E_FAIL_;
  }
  return S_OK_;
}
int TRT_GUEST_ABI doc_get_validate_on_parse(ComObj* self, i16* out) {
  if (!out) return E_INVALIDARG_;
  auto doc = self_doc(self);
  *out = (doc && doc->validate_on_parse) ? VARIANT_TRUE_ : VARIANT_FALSE_;
  return S_OK_;
}
int TRT_GUEST_ABI doc_put_validate_on_parse(ComObj* self, i16 value) {
  auto doc = self_doc(self);
  if (doc) {
    doc->validate_on_parse = value != VARIANT_FALSE_;
    if (doc->validate_on_parse && !doc->logged_no_validate) {
      doc->logged_no_validate = true;
      log_line("msxml: validateOnParse=true stored; DTD validation is not "
               "performed (well-formedness only)");
    }
  }
  return S_OK_;
}
int TRT_GUEST_ABI doc_get_resolve_externals(ComObj* self, i16* out) {
  if (!out) return E_INVALIDARG_;
  auto doc = self_doc(self);
  *out = (doc && doc->resolve_externals) ? VARIANT_TRUE_ : VARIANT_FALSE_;
  return S_OK_;
}
int TRT_GUEST_ABI doc_put_resolve_externals(ComObj* self, i16 value) {
  auto doc = self_doc(self);
  if (doc) {
    doc->resolve_externals = value != VARIANT_FALSE_;
    if (doc->resolve_externals && !doc->logged_no_externals) {
      doc->logged_no_externals = true;
      log_line("msxml: resolveExternals=true stored; external DTDs/entities "
               "are never fetched");
    }
  }
  return S_OK_;
}
int TRT_GUEST_ABI doc_get_preserve_white_space(ComObj* self, i16* out) {
  if (!out) return E_INVALIDARG_;
  auto doc = self_doc(self);
  *out = (doc && doc->preserve_ws) ? VARIANT_TRUE_ : VARIANT_FALSE_;
  return S_OK_;
}
int TRT_GUEST_ABI doc_put_preserve_white_space(ComObj* self, i16 value) {
  auto doc = self_doc(self);
  if (doc) doc->preserve_ws = value != VARIANT_FALSE_;
  return S_OK_;
}
int TRT_GUEST_ABI doc_put_onreadystatechange(ComObj*, Variant) {
  return notimpl("put_onreadystatechange (no event sink)");
}
int TRT_GUEST_ABI doc_put_ondataavailable(ComObj*, Variant) {
  return notimpl("put_ondataavailable (no event sink)");
}
int TRT_GUEST_ABI doc_put_ontransformnode(ComObj*, Variant) {
  return notimpl("put_ontransformnode (no event sink; transformNode "
                 "itself is implemented)");
}

// ---- IXMLDOMDocument2 ----
int TRT_GUEST_ABI doc2_get_namespaces(ComObj*, void** out) {
  if (out) *out = nullptr;
  return notimpl("get_namespaces (namespaces not resolved)");
}
int TRT_GUEST_ABI doc2_get_schemas(ComObj*, Variant* out) {
  if (!out) return E_INVALIDARG_;
  var_set_null(out);  // no schemas attached: truthful
  return S_OK_;
}
int TRT_GUEST_ABI doc2_putref_schemas(ComObj*, Variant) {
  return notimpl("putref_schemas (no XSD validation)");
}
int TRT_GUEST_ABI doc2_validate(ComObj*, void** out) {
  if (out) *out = nullptr;
  return notimpl("validate (no DTD/XSD validation)");
}
int TRT_GUEST_ABI doc2_set_property(ComObj* self, u16* name, Variant value) {
  if (!name) return E_INVALIDARG_;
  auto doc = self_doc(self);
  std::string n = utf8_from_bstr(name);
  std::string v;
  if (ieq(n, "SelectionLanguage")) {
    if (!var_to_utf8(&value, &v)) return E_INVALIDARG_;
    if (ieq(v, "XPath")) {
      if (doc) doc->sel_language = "XPath";
      return S_OK_;
    }
    log_line("msxml: setProperty SelectionLanguage='" + v +
             "' -> E_FAIL (only the XPath subset is implemented)");
    return E_FAIL_;
  }
  if (ieq(n, "SelectionNamespaces")) {
    if (!var_to_utf8(&value, &v)) return E_INVALIDARG_;
    if (doc) {
      doc->sel_namespaces = v;
      if (!doc->logged_no_ns) {
        doc->logged_no_ns = true;
        log_line("msxml: SelectionNamespaces stored; namespace prefixes are "
                 "not resolved in XPath");
      }
    }
    return S_OK_;
  }
  if (ieq(n, "ProhibitDTD")) {
    if (doc) doc->prohibit_dtd =
        value.vt == VT_BOOL_ ? value.boolVal != VARIANT_FALSE_
                             : value.vt == VT_I4_ && value.lVal != 0;
    return S_OK_;
  }
  log_line("msxml: setProperty '" + n + "' -> E_FAIL (unknown property)");
  return E_FAIL_;
}
int TRT_GUEST_ABI doc2_get_property(ComObj* self, u16* name, Variant* out) {
  if (!name || !out) return E_INVALIDARG_;
  auto doc = self_doc(self);
  std::string n = utf8_from_bstr(name);
  if (ieq(n, "SelectionLanguage")) {
    var_set_bstr(out, doc ? doc->sel_language : "XPath");
    return S_OK_;
  }
  if (ieq(n, "SelectionNamespaces")) {
    var_set_bstr(out, doc ? doc->sel_namespaces : "");
    return S_OK_;
  }
  if (ieq(n, "ProhibitDTD")) {
    memset(out, 0, sizeof(*out));
    out->vt = VT_BOOL_;
    out->boolVal = (doc && doc->prohibit_dtd) ? VARIANT_TRUE_ : VARIANT_FALSE_;
    return S_OK_;
  }
  log_line("msxml: getProperty '" + n + "' -> E_FAIL (unknown property)");
  return E_FAIL_;
}

// ---- vtables (real MSXML slot order; IDispatch prefix 0..6) ----
#define DISPATCH_SLOTS                                                        \
  (const void*)&com_qi, (const void*)&com_addref, (const void*)&com_release,  \
      (const void*)&com_get_type_info_count,                                  \
      (const void*)&com_get_type_info,                                        \
      (const void*)&com_get_ids_of_names, (const void*)&com_invoke
#define NODE_SLOTS                                                            \
  DISPATCH_SLOTS, (const void*)&node_get_node_name,                           \
      (const void*)&node_get_node_value,                                      \
      (const void*)&node_put_node_value,                                      \
      (const void*)&node_get_node_type,                                       \
      (const void*)&node_get_parent_node,                                     \
      (const void*)&node_get_child_nodes,                                     \
      (const void*)&node_get_first_child,                                     \
      (const void*)&node_get_last_child,                                      \
      (const void*)&node_get_previous_sibling,                                \
      (const void*)&node_get_next_sibling,                                    \
      (const void*)&node_get_attributes,                                      \
      (const void*)&node_insert_before,                                       \
      (const void*)&node_replace_child,                                       \
      (const void*)&node_remove_child,                                        \
      (const void*)&node_append_child,                                        \
      (const void*)&node_has_child_nodes,                                     \
      (const void*)&node_get_owner_document,                                  \
      (const void*)&node_clone_node,                                          \
      (const void*)&node_get_node_type_string,                                \
      (const void*)&node_get_text, (const void*)&node_put_text,               \
      (const void*)&node_get_specified,                                       \
      (const void*)&node_get_definition,                                      \
      (const void*)&node_get_node_typed_value,                                \
      (const void*)&node_put_node_typed_value,                                \
      (const void*)&node_get_data_type,                                       \
      (const void*)&node_put_data_type, (const void*)&node_get_xml,           \
      (const void*)&node_transform_node,                                      \
      (const void*)&node_select_nodes,                                        \
      (const void*)&node_select_single_node,                                  \
      (const void*)&node_get_parsed,                                          \
      (const void*)&node_get_namespace_uri,                                   \
      (const void*)&node_get_prefix, (const void*)&node_get_base_name,        \
      (const void*)&node_transform_node_to_object

const void* const k_node_vtbl[] = {NODE_SLOTS};
const void* const k_element_vtbl[] = {
    NODE_SLOTS, (const void*)&elem_get_tag_name,
    (const void*)&elem_get_attribute, (const void*)&elem_set_attribute,
    (const void*)&elem_remove_attribute,
    (const void*)&elem_get_attribute_node,
    (const void*)&elem_set_attribute_node,
    (const void*)&elem_remove_attribute_node,
    (const void*)&elem_get_elements_by_tag_name,
    (const void*)&elem_normalize};
const void* const k_attribute_vtbl[] = {NODE_SLOTS,
                                        (const void*)&attr_get_name,
                                        (const void*)&attr_get_value,
                                        (const void*)&attr_put_value};
const void* const k_chardata_vtbl[] = {
    NODE_SLOTS, (const void*)&cd_get_data, (const void*)&cd_put_data,
    (const void*)&cd_get_length, (const void*)&cd_substring_data,
    (const void*)&cd_append_data, (const void*)&cd_insert_data,
    (const void*)&cd_delete_data, (const void*)&cd_replace_data};
const void* const k_text_vtbl[] = {
    NODE_SLOTS, (const void*)&cd_get_data, (const void*)&cd_put_data,
    (const void*)&cd_get_length, (const void*)&cd_substring_data,
    (const void*)&cd_append_data, (const void*)&cd_insert_data,
    (const void*)&cd_delete_data, (const void*)&cd_replace_data,
    (const void*)&text_split_text};
const void* const k_pi_vtbl[] = {NODE_SLOTS, (const void*)&pi_get_target,
                                 (const void*)&pi_get_data,
                                 (const void*)&pi_put_data};
const void* const k_document_vtbl[] = {
    NODE_SLOTS, (const void*)&doc_get_doctype,
    (const void*)&doc_get_implementation,
    (const void*)&doc_get_document_element,
    (const void*)&doc_putref_document_element,
    (const void*)&doc_create_element,
    (const void*)&doc_create_document_fragment,
    (const void*)&doc_create_text_node, (const void*)&doc_create_comment,
    (const void*)&doc_create_cdata, (const void*)&doc_create_pi,
    (const void*)&doc_create_attribute,
    (const void*)&doc_create_entity_reference,
    (const void*)&doc_get_elements_by_tag_name,
    (const void*)&doc_create_node, (const void*)&doc_node_from_id,
    (const void*)&doc_load, (const void*)&doc_get_ready_state,
    (const void*)&doc_get_parse_error, (const void*)&doc_get_url,
    (const void*)&doc_get_async, (const void*)&doc_put_async,
    (const void*)&doc_abort, (const void*)&doc_load_xml,
    (const void*)&doc_save, (const void*)&doc_get_validate_on_parse,
    (const void*)&doc_put_validate_on_parse,
    (const void*)&doc_get_resolve_externals,
    (const void*)&doc_put_resolve_externals,
    (const void*)&doc_get_preserve_white_space,
    (const void*)&doc_put_preserve_white_space,
    (const void*)&doc_put_onreadystatechange,
    (const void*)&doc_put_ondataavailable,
    (const void*)&doc_put_ontransformnode,
    // IXMLDOMDocument2
    (const void*)&doc2_get_namespaces, (const void*)&doc2_get_schemas,
    (const void*)&doc2_putref_schemas, (const void*)&doc2_validate,
    (const void*)&doc2_set_property, (const void*)&doc2_get_property};
const void* const k_nodelist_vtbl[] = {DISPATCH_SLOTS,
                                       (const void*)&list_get_item,
                                       (const void*)&list_get_length,
                                       (const void*)&list_next_node,
                                       (const void*)&list_reset,
                                       (const void*)&list_get_new_enum};
const void* const k_namednodemap_vtbl[] = {
    DISPATCH_SLOTS, (const void*)&map_get_named_item,
    (const void*)&map_set_named_item, (const void*)&map_remove_named_item,
    (const void*)&map_get_item, (const void*)&map_get_length,
    (const void*)&map_get_qualified_item,
    (const void*)&map_remove_qualified_item, (const void*)&map_next_node,
    (const void*)&map_reset, (const void*)&map_get_new_enum};
const void* const k_parseerror_vtbl[] = {
    DISPATCH_SLOTS, (const void*)&perr_get_error_code,
    (const void*)&perr_get_url, (const void*)&perr_get_reason,
    (const void*)&perr_get_src_text, (const void*)&perr_get_line,
    (const void*)&perr_get_linepos, (const void*)&perr_get_filepos};

const void* const k_xsltemplate_vtbl[] = {
    DISPATCH_SLOTS, (const void*)&xsltmpl_putref_stylesheet,
    (const void*)&xsltmpl_get_stylesheet,
    (const void*)&xsltmpl_create_processor};
const void* const k_xslprocessor_vtbl[] = {
    DISPATCH_SLOTS, (const void*)&xslproc_put_input,
    (const void*)&xslproc_get_input,
    (const void*)&xslproc_get_owner_template,
    (const void*)&xslproc_set_start_mode,
    (const void*)&xslproc_get_start_mode,
    (const void*)&xslproc_get_start_mode_uri,
    (const void*)&xslproc_put_output, (const void*)&xslproc_get_output,
    (const void*)&xslproc_transform, (const void*)&xslproc_reset,
    (const void*)&xslproc_get_ready_state,
    (const void*)&xslproc_add_parameter,
    (const void*)&xslproc_add_object,
    (const void*)&xslproc_get_stylesheet};

ComObj* make_document() {
  auto doc = std::make_shared<DocState>();
  doc->document = make_node(NODE_DOCUMENT, "", "", doc);
  ComObj* o = new_obj(Kind::Document, k_document_vtbl);
  o->r = ref_of(doc->document);
  o->doc = doc;
  return o;
}

int create_document_for_iid(const void* iid, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!iid_supported(Kind::Document, iid)) return E_NOINTERFACE_;
  *out = make_document();
  return S_OK_;
}

int dom_factory(const void* iid, void** out, void*) {
  return create_document_for_iid(iid, out);
}
int create_xsltemplate_for_iid(const void* iid, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!iid_supported(Kind::XslTemplate, iid)) return E_NOINTERFACE_;
  *out = new_obj(Kind::XslTemplate, k_xsltemplate_vtbl);
  return S_OK_;
}
int xsltemplate_factory(const void* iid, void** out, void*) {
  return create_xsltemplate_for_iid(iid, out);
}

// ---- IClassFactory (DllGetClassObject) ----
int TRT_GUEST_ABI factory_create_instance(ComObj* self, void* outer,
                                          const void* iid, void** out) {
  if (outer) return CLASS_E_NOAGGREGATION_;
  if (self->factory_class == 1) return create_xsltemplate_for_iid(iid, out);
  return create_document_for_iid(iid, out);
}
int TRT_GUEST_ABI factory_lock_server(ComObj*, i32) {
  return S_OK_;  // module never unloads: truthful
}
const void* const k_classfactory_vtbl[] = {
    (const void*)&com_qi, (const void*)&com_addref,
    (const void*)&com_release, (const void*)&factory_create_instance,
    (const void*)&factory_lock_server};

bool is_dom_clsid(const void* clsid) {
  return guid_eq(clsid, k_clsid_domdocument) ||
         guid_eq(clsid, k_clsid_domdocument30) ||
         guid_eq(clsid, k_clsid_domdocument40) ||
         guid_eq(clsid, k_clsid_domdocument60) ||
         guid_eq(clsid, k_clsid_freethreaded) ||
         guid_eq(clsid, k_clsid_freethreaded30) ||
         guid_eq(clsid, k_clsid_freethreaded40) ||
         guid_eq(clsid, k_clsid_freethreaded60);
}
bool is_xsltemplate_clsid(const void* clsid) {
  return guid_eq(clsid, k_clsid_xsltemplate) ||
         guid_eq(clsid, k_clsid_xsltemplate30) ||
         guid_eq(clsid, k_clsid_xsltemplate40) ||
         guid_eq(clsid, k_clsid_xsltemplate60);
}

int TRT_GUEST_ABI msxml_dll_get_class_object(const void* clsid,
                                             const void* iid, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  bool is_dom = is_dom_clsid(clsid);
  bool is_xsl = is_xsltemplate_clsid(clsid);
  if (!is_dom && !is_xsl) {
    log_line("msxml: DllGetClassObject unknown CLSID -> REGDB_E_CLASSNOTREG");
    return REGDB_E_CLASSNOTREG_;
  }
  if (!guid_eq(iid, k_iid_iunknown) && !guid_eq(iid, k_iid_classfactory))
    return E_NOINTERFACE_;
  ComObj* factory = new_obj(Kind::ClassFactory, k_classfactory_vtbl);
  factory->factory_class = is_xsl ? 1 : 0;
  *out = factory;
  return S_OK_;
}
int TRT_GUEST_ABI msxml_dll_can_unload_now(void) {
  return S_FALSE_;  // never unload: truthful
}
int TRT_GUEST_ABI msxml_dll_register_server(void) {
  return notimpl("DllRegisterServer (classes registered in-process at boot)");
}
int TRT_GUEST_ABI msxml_dll_unregister_server(void) {
  return notimpl("DllUnregisterServer (classes registered in-process at boot)");
}

}  // namespace

extern "C" {

int trt_msxml_create_document(const void* iid, void** out) {
  return create_document_for_iid(iid, out);
}

int trt_bridge_register_msxml(void) {
  trt_ole_register_class(k_clsid_domdocument, &dom_factory, nullptr);
  trt_ole_register_class(k_clsid_domdocument30, &dom_factory, nullptr);
  trt_ole_register_class(k_clsid_domdocument40, &dom_factory, nullptr);
  trt_ole_register_class(k_clsid_domdocument60, &dom_factory, nullptr);
  trt_ole_register_class(k_clsid_freethreaded, &dom_factory, nullptr);
  trt_ole_register_class(k_clsid_freethreaded30, &dom_factory, nullptr);
  trt_ole_register_class(k_clsid_freethreaded40, &dom_factory, nullptr);
  trt_ole_register_class(k_clsid_freethreaded60, &dom_factory, nullptr);
  trt_ole_register_class(k_clsid_xsltemplate, &xsltemplate_factory, nullptr);
  trt_ole_register_class(k_clsid_xsltemplate30, &xsltemplate_factory,
                         nullptr);
  trt_ole_register_class(k_clsid_xsltemplate40, &xsltemplate_factory,
                         nullptr);
  trt_ole_register_class(k_clsid_xsltemplate60, &xsltemplate_factory,
                         nullptr);
  static const trt_named_fn k_fns[] = {
      {"DllGetClassObject", (void*)&msxml_dll_get_class_object},
      {"DllCanUnloadNow", (void*)&msxml_dll_can_unload_now},
      {"DllRegisterServer", (void*)&msxml_dll_register_server,
       TRT_IMPL_NAMED_SILENT},
      {"DllUnregisterServer", (void*)&msxml_dll_unregister_server,
       TRT_IMPL_NAMED_SILENT},
  };
  const int n = (int)(sizeof(k_fns) / sizeof(k_fns[0]));
  trt_module_register("msxml3.dll", TRT_ROUTE_BUILTIN, k_fns, n);
  trt_module_register("msxml6.dll", TRT_ROUTE_BUILTIN, k_fns, n);
  trt_module_register("msxml.dll", TRT_ROUTE_BUILTIN, k_fns, n);
  return 0;
}

}  // extern "C"

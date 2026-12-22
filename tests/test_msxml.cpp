// tiramisu/tests/test_msxml.cpp
// The MSXML bridge, proven offline: a real XML parser + IXMLDOMDocument
// surface driven through the actual vtables (slot order is part of the ABI
// under test), honest failures for malformed XML / unsupported XPath / XSLT,
// and CoCreateInstance routing for CLSID_DOMDocument60.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_ole.h"
#include "../src/trt/bridge_msxml.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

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

// VARIANT (x64 layout, mirrors bridge_msxml.cpp)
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
static Variant var_bstr(const char* ascii) {
  Variant v;
  memset(&v, 0, sizeof(v));
  v.vt = 8;  // VT_BSTR
  size_t n = strlen(ascii);
  u8* raw = (u8*)malloc((n + 1) * 2 + 4);
  *(u32*)raw = (u32)(n * 2);
  u16* s = (u16*)(raw + 4);
  for (size_t i = 0; i < n; ++i) s[i] = (u16)ascii[i];
  s[n] = 0;
  v.bstrVal = s;
  return v;
}
static void var_free(Variant* v) {
  if (v->vt == 8 && v->bstrVal) free((u8*)v->bstrVal - 4);
  memset(v, 0, sizeof(*v));
}
static std::string bstr_ascii(u16* b) {
  if (!b) return std::string("<null>");
  u32 bytes = *(u32*)((u8*)b - 4);
  std::string s;
  for (u32 i = 0; i < bytes / 2; ++i) s += b[i] < 128 ? (char)b[i] : '?';
  return s;
}
static void bstr_free(u16* b) {
  if (b) free((u8*)b - 4);
}
static u16* make_bstr(const char* ascii) { return var_bstr(ascii).bstrVal; }

// vtable slot access
struct ComObj {
  void** vtbl;
};
template <typename F>
static F slot(void* obj, int idx) {
  return (F)((ComObj*)obj)->vtbl[idx];
}
typedef int(TRT_GUEST_ABI* FnQI)(void*, const void*, void**);
typedef u32(TRT_GUEST_ABI* FnRef)(void*);
typedef int(TRT_GUEST_ABI* FnBstrOut)(void*, u16**);
typedef int(TRT_GUEST_ABI* FnNodeOut)(void*, void**);
typedef int(TRT_GUEST_ABI* FnLongOut)(void*, i32*);
typedef int(TRT_GUEST_ABI* FnBoolOut)(void*, i16*);
typedef int(TRT_GUEST_ABI* FnVarOut)(void*, Variant*);
typedef int(TRT_GUEST_ABI* FnQuery)(void*, u16*, void**);
typedef int(TRT_GUEST_ABI* FnLoad)(void*, Variant, i16*);
typedef int(TRT_GUEST_ABI* FnLoadXml)(void*, u16*, i16*);
typedef int(TRT_GUEST_ABI* FnGetAttr)(void*, u16*, Variant*);
typedef int(TRT_GUEST_ABI* FnSetAttr)(void*, u16*, Variant);
typedef int(TRT_GUEST_ABI* FnCreate)(void*, u16*, void**);
typedef int(TRT_GUEST_ABI* FnAppend)(void*, void*, void**);
typedef int(TRT_GUEST_ABI* FnRemove)(void*, void*, void**);
typedef int(TRT_GUEST_ABI* FnClone)(void*, i16, void**);
typedef int(TRT_GUEST_ABI* FnPutText)(void*, u16*);
typedef int(TRT_GUEST_ABI* FnSetProp)(void*, u16*, Variant);
typedef int(TRT_GUEST_ABI* FnItem)(void*, i32, void**);
typedef int(TRT_GUEST_ABI* FnNamed)(void*, u16*, void**);

// IXMLDOMNode slots
enum {
  S_QI = 0, S_ADDREF = 1, S_RELEASE = 2,
  S_NODE_NAME = 7, S_NODE_VALUE = 8, S_NODE_TYPE = 10, S_PARENT = 11,
  S_CHILD_NODES = 12, S_FIRST_CHILD = 13, S_ATTRIBUTES = 17,
  S_REMOVE_CHILD = 20, S_APPEND_CHILD = 21, S_HAS_CHILDREN = 22,
  S_CLONE = 24, S_TEXT = 26, S_PUT_TEXT = 27, S_XML = 34,
  S_TRANSFORM = 35, S_SELECT_NODES = 36, S_SELECT_SINGLE = 37,
  // element
  S_TAG_NAME = 43, S_GET_ATTR = 44, S_SET_ATTR = 45,
  S_GET_ELEMENTS = 50,
  // document
  S_DOC_ELEMENT = 45, S_CREATE_ELEMENT = 47, S_CREATE_TEXT = 49,
  S_DOC_GET_ELEMENTS = 55, S_LOAD = 58, S_PARSE_ERROR = 60,
  S_LOAD_XML = 65, S_SAVE = 66, S_PRESERVE_WS = 71, S_PUT_PRESERVE_WS = 72,
  // document2
  S_SET_PROPERTY = 80, S_GET_PROPERTY = 81,
  // nodelist / namednodemap / parseerror
  S_ITEM = 7, S_LENGTH = 8, S_NEXT = 9, S_RESET = 10,
  S_NAMED_ITEM = 7, S_MAP_LENGTH = 11,
  S_ERR_CODE = 7, S_ERR_REASON = 9, S_ERR_LINE = 11,
};

static const u8 k_iid_document[16] = {0x81, 0xBF, 0x33, 0x29, 0x36, 0x7B,
                                      0xD2, 0x11, 0xB2, 0x0E, 0x00, 0xC0,
                                      0x4F, 0x98, 0x3E, 0x60};
static const u8 k_iid_document2[16] = {0x91, 0xBF, 0x33, 0x29, 0x36, 0x7B,
                                       0xD2, 0x11, 0xB2, 0x0E, 0x00, 0xC0,
                                       0x4F, 0x98, 0x3E, 0x60};
static const u8 k_iid_bogus[16] = {0xDE, 0xAD, 0xBE, 0xEF, 0, 0, 0, 0,
                                   0, 0, 0, 0, 0, 0, 0, 1};
static const u8 k_clsid_dom60[16] = {0x05, 0x6A, 0xD9, 0x88, 0x92, 0xF1,
                                     0xD4, 0x11, 0xA6, 0x5F, 0x00, 0x40,
                                     0x96, 0x32, 0x51, 0xE5};
static const u8 k_clsid_xmlhttp[16] = {0x39, 0x8F, 0x07, 0xF5, 0x51, 0xC5,
                                       0xD3, 0x11, 0x89, 0xB9, 0x00, 0x00,
                                       0xF8, 0x1F, 0xE2, 0x21};

static void release(void* o) {
  if (o) slot<FnRef>(o, S_RELEASE)(o);
}
static std::string get_bstr(void* o, int s) {
  u16* b = nullptr;
  int hr = slot<FnBstrOut>(o, s)(o, &b);
  if (hr != 0) return std::string("<hr>");
  std::string r = bstr_ascii(b);
  bstr_free(b);
  return r;
}
static void* select_single(void* ctx, const char* q, int* hr_out) {
  u16* bq = make_bstr(q);
  void* out = nullptr;
  int hr = slot<FnQuery>(ctx, S_SELECT_SINGLE)(ctx, bq, &out);
  bstr_free(bq);
  if (hr_out) *hr_out = hr;
  return out;
}
static i32 list_length(void* list) {
  i32 n = -1;
  slot<FnLongOut>(list, S_LENGTH)(list, &n);
  return n;
}

int main(int argc, char** argv) {
  (void)argc;
  (void)argv;
  trt_bridge_register_ole();
  trt_bridge_register_msxml();

  // --- CoCreateInstance routing ---
  void* doc = nullptr;
  int hr = ole_CoCreateInstance(k_clsid_dom60, nullptr, 1, k_iid_document,
                                &doc);
  CHECK(hr == 0 && doc != nullptr, "CoCreate CLSID_DOMDocument60");
  void* http = nullptr;
  hr = ole_CoCreateInstance(k_clsid_xmlhttp, nullptr, 1, k_iid_document,
                            &http);
  CHECK(hr == (int)0x80040154 && http == nullptr,
        "XMLHTTP CLSID fails REGDB_E_CLASSNOTREG named");
  if (!doc) {
    printf("test_msxml: %d checks, %d failures\n", g_checks, g_failures);
    return 1;
  }

  // --- QI / refcount ---
  void* doc2 = nullptr;
  hr = slot<FnQI>(doc, S_QI)(doc, k_iid_document2, &doc2);
  CHECK(hr == 0 && doc2 == doc, "QI IXMLDOMDocument2");
  release(doc2);
  void* bogus = nullptr;
  hr = slot<FnQI>(doc, S_QI)(doc, k_iid_bogus, &bogus);
  CHECK(hr == (int)0x80004002 && bogus == nullptr, "QI bogus E_NOINTERFACE");
  u32 refs = slot<FnRef>(doc, S_ADDREF)(doc);
  CHECK(refs >= 2, "AddRef increments");
  slot<FnRef>(doc, S_RELEASE)(doc);

  // --- loadXML well-formed ---
  const char* xml =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
      "<!-- config -->"
      "<root version=\"2\">"
      "<item id=\"1\" name=\"a&amp;b\">first</item>"
      "<item id=\"2\">sec<![CDATA[<ond>]]>&#65;</item>"
      "<group><item id=\"3\">third</item></group>"
      "<?pi data?>"
      "</root>";
  u16* bxml = make_bstr(xml);
  i16 ok = 0;
  hr = slot<FnLoadXml>(doc, S_LOAD_XML)(doc, bxml, &ok);
  bstr_free(bxml);
  CHECK(hr == 0 && ok == -1, "loadXML well-formed ok");

  void* root = nullptr;
  hr = slot<FnNodeOut>(doc, S_DOC_ELEMENT)(doc, &root);
  CHECK(hr == 0 && root != nullptr, "documentElement present");
  CHECK(get_bstr(root, S_TAG_NAME) == "root", "documentElement tagName");
  Variant v;
  u16* bver = make_bstr("version");
  hr = slot<FnGetAttr>(root, S_GET_ATTR)(root, bver, &v);
  bstr_free(bver);
  CHECK(hr == 0 && v.vt == 8 && bstr_ascii(v.bstrVal) == "2",
        "getAttribute version=2");
  var_free(&v);
  u16* bmiss = make_bstr("missing");
  hr = slot<FnGetAttr>(root, S_GET_ATTR)(root, bmiss, &v);
  bstr_free(bmiss);
  CHECK(hr == 0 && v.vt == 1, "getAttribute missing is VT_NULL");

  // childNodes: item, item, group, pi (whitespace none here)
  void* children = nullptr;
  slot<FnNodeOut>(root, S_CHILD_NODES)(root, &children);
  CHECK(list_length(children) == 4, "root childNodes length 4");
  release(children);

  // text concatenation incl CDATA + numeric entity
  void* item2 = select_single(doc, "/root/item[@id='2']", &hr);
  CHECK(hr == 0 && item2 != nullptr, "selectSingleNode /root/item[@id='2']");
  CHECK(get_bstr(item2, S_TEXT) == "sec<ond>A", "get_text CDATA+entity");
  release(item2);

  void* item1 = select_single(root, "item[1]", &hr);
  CHECK(item1 != nullptr && get_bstr(item1, S_TEXT) == "first",
        "selectSingleNode item[1] positional");
  Variant nv;
  u16* bname = make_bstr("name");
  slot<FnGetAttr>(item1, S_GET_ATTR)(item1, bname, &nv);
  bstr_free(bname);
  CHECK(nv.vt == 8 && bstr_ascii(nv.bstrVal) == "a&b",
        "attribute entity decode a&b");
  var_free(&nv);
  release(item1);

  // selectNodes descendant + union + attribute step
  u16* bq = make_bstr("//item");
  void* items = nullptr;
  hr = slot<FnQuery>(doc, S_SELECT_NODES)(doc, bq, &items);
  bstr_free(bq);
  CHECK(hr == 0 && list_length(items) == 3, "selectNodes //item = 3");
  void* first = nullptr;
  slot<FnItem>(items, S_ITEM)(items, 0, &first);
  CHECK(first && get_bstr(first, S_TEXT) == "first", "nodeList item(0)");
  release(first);
  void* oob = (void*)1;
  slot<FnItem>(items, S_ITEM)(items, 99, &oob);
  CHECK(oob == nullptr, "nodeList item OOB is NULL");
  release(items);

  void* attr = select_single(doc, "/root/item[1]/@name", &hr);
  CHECK(attr != nullptr, "selectSingleNode @name");
  i32 ntype = 0;
  slot<FnLongOut>(attr, S_NODE_TYPE)(attr, &ntype);
  CHECK(ntype == 2, "attribute nodeType=2");
  CHECK(get_bstr(attr, S_TEXT) == "a&b", "attribute get_text");
  release(attr);

  void* none = select_single(doc, "/root/nope", &hr);
  CHECK(hr == 0 && none == nullptr, "selectSingleNode no match NULL+S_OK");
  void* bad = select_single(doc, "count(//item)", &hr);
  CHECK(hr == (int)0x80004005 && bad == nullptr,
        "unsupported XPath count() E_FAIL named, not empty success");
  bad = select_single(doc, "//item/following-sibling::item", &hr);
  CHECK(hr == (int)0x80004005, "unsupported axis E_FAIL");

  // getElementsByTagName + attributes map
  u16* btag = make_bstr("item");
  void* bytag = nullptr;
  slot<FnQuery>(doc, S_DOC_GET_ELEMENTS)(doc, btag, &bytag);
  bstr_free(btag);
  CHECK(list_length(bytag) == 3, "getElementsByTagName item = 3");
  release(bytag);
  void* attrs = nullptr;
  slot<FnNodeOut>(root, S_ATTRIBUTES)(root, &attrs);
  i32 map_len = -1;
  if (attrs) slot<FnLongOut>(attrs, S_MAP_LENGTH)(attrs, &map_len);
  CHECK(attrs && map_len == 1, "attributes map length 1");
  u16* bver2 = make_bstr("version");
  void* named = nullptr;
  slot<FnNamed>(attrs, S_NAMED_ITEM)(attrs, bver2, &named);
  bstr_free(bver2);
  CHECK(named && get_bstr(named, S_TEXT) == "2", "getNamedItem version");
  release(named);
  release(attrs);

  // get_xml round-trip fragments
  std::string docxml = get_bstr(doc, S_XML);
  CHECK(docxml.find("<?xml") == 0, "document xml keeps declaration");
  CHECK(docxml.find("<root version=\"2\">") != std::string::npos,
        "document xml root+attr");
  CHECK(docxml.find("a&amp;b") != std::string::npos, "xml escapes &");
  CHECK(docxml.find("<![CDATA[<ond>]]>") != std::string::npos,
        "xml keeps CDATA");

  // --- mutation: createElement/setAttribute/appendChild/removeChild ---
  u16* bnew = make_bstr("added");
  void* added = nullptr;
  hr = slot<FnCreate>(doc, S_CREATE_ELEMENT)(doc, bnew, &added);
  bstr_free(bnew);
  CHECK(hr == 0 && added != nullptr, "createElement");
  u16* bk = make_bstr("k");
  Variant kv = var_bstr("v");
  slot<FnSetAttr>(added, S_SET_ATTR)(added, bk, kv);
  bstr_free(bk);
  var_free(&kv);
  u16* btxt = make_bstr("hello");
  slot<FnPutText>(added, S_PUT_TEXT)(added, btxt);
  bstr_free(btxt);
  void* appended = nullptr;
  hr = slot<FnAppend>(root, S_APPEND_CHILD)(root, added, &appended);
  CHECK(hr == 0 && appended != nullptr, "appendChild");
  release(appended);
  std::string rootxml = get_bstr(root, S_XML);
  CHECK(rootxml.find("<added k=\"v\">hello</added>") != std::string::npos,
        "appended element in xml");
  void* removed = nullptr;
  hr = slot<FnRemove>(root, S_REMOVE_CHILD)(root, added, &removed);
  CHECK(hr == 0 && removed != nullptr, "removeChild");
  release(removed);
  release(added);

  // cloneNode deep independence
  void* clone = nullptr;
  slot<FnClone>(root, S_CLONE)(root, -1, &clone);
  u16* bclone = make_bstr("changed");
  slot<FnPutText>(clone, S_PUT_TEXT)(clone, bclone);
  bstr_free(bclone);
  CHECK(get_bstr(root, S_TEXT).find("changed") == std::string::npos,
        "clone mutation does not touch original");
  release(clone);
  release(root);

  // --- honest failures ---
  u16* bxsl = make_bstr("");
  u16* xout = nullptr;
  typedef int(TRT_GUEST_ABI* FnTransform)(void*, void*, u16**);
  hr = slot<FnTransform>(doc, S_TRANSFORM)(doc, doc, &xout);
  bstr_free(bxsl);
  CHECK(hr == (int)0x80004001, "transformNode E_NOTIMPL");
  u16* bprop = make_bstr("SelectionLanguage");
  Variant pv = var_bstr("XSLPattern");
  hr = slot<FnSetProp>(doc, S_SET_PROPERTY)(doc, bprop, pv);
  var_free(&pv);
  CHECK(hr == (int)0x80004005, "SelectionLanguage XSLPattern E_FAIL");
  pv = var_bstr("XPath");
  hr = slot<FnSetProp>(doc, S_SET_PROPERTY)(doc, bprop, pv);
  var_free(&pv);
  bstr_free(bprop);
  CHECK(hr == 0, "SelectionLanguage XPath S_OK");

  // --- malformed XML: S_OK + ok=FALSE + parseError named ---
  u16* bbad = make_bstr("<root><a></b></root>");
  ok = -1;
  hr = slot<FnLoadXml>(doc, S_LOAD_XML)(doc, bbad, &ok);
  bstr_free(bbad);
  CHECK(hr == 0 && ok == 0, "malformed loadXML S_OK + FALSE");
  void* perr = nullptr;
  slot<FnNodeOut>(doc, S_PARSE_ERROR)(doc, &perr);
  i32 code = 0, line = 0;
  slot<FnLongOut>(perr, S_ERR_CODE)(perr, &code);
  slot<FnLongOut>(perr, S_ERR_LINE)(perr, &line);
  std::string reason = get_bstr(perr, S_ERR_REASON);
  CHECK(code != 0 && line >= 1, "parseError code+line set");
  CHECK(reason.find("mismatched") != std::string::npos,
        "parseError reason names mismatch");
  release(perr);
  void* noroot = nullptr;
  slot<FnNodeOut>(doc, S_DOC_ELEMENT)(doc, &noroot);
  CHECK(noroot == nullptr, "failed load clears tree");

  u16* bent = make_bstr("<root>&nosuch;</root>");
  ok = -1;
  slot<FnLoadXml>(doc, S_LOAD_XML)(doc, bent, &ok);
  bstr_free(bent);
  CHECK(ok == 0, "unknown entity is parse failure");

  // --- preserveWhiteSpace ---
  u16* bws = make_bstr("<root>\n  <a/>\n  <b/>\n</root>");
  ok = 0;
  slot<FnLoadXml>(doc, S_LOAD_XML)(doc, bws, &ok);
  CHECK(ok == -1, "ws doc loads");
  void* wsroot = nullptr;
  slot<FnNodeOut>(doc, S_DOC_ELEMENT)(doc, &wsroot);
  void* wsch = nullptr;
  slot<FnNodeOut>(wsroot, S_CHILD_NODES)(wsroot, &wsch);
  CHECK(list_length(wsch) == 2, "preserveWhiteSpace=false strips ws text");
  release(wsch);
  release(wsroot);
  typedef int(TRT_GUEST_ABI* FnPutBool)(void*, i16);
  slot<FnPutBool>(doc, S_PUT_PRESERVE_WS)(doc, -1);
  ok = 0;
  slot<FnLoadXml>(doc, S_LOAD_XML)(doc, bws, &ok);
  bstr_free(bws);
  wsroot = nullptr;
  slot<FnNodeOut>(doc, S_DOC_ELEMENT)(doc, &wsroot);
  wsch = nullptr;
  slot<FnNodeOut>(wsroot, S_CHILD_NODES)(wsroot, &wsch);
  CHECK(list_length(wsch) == 5, "preserveWhiteSpace=true keeps ws text");
  release(wsch);
  release(wsroot);
  slot<FnPutBool>(doc, S_PUT_PRESERVE_WS)(doc, 0);

  // --- load() missing file: S_OK + FALSE + named reason ---
  Variant src = var_bstr("C:\\definitely-not-here-msxml-test.xml");
  ok = -1;
  hr = slot<FnLoad>(doc, S_LOAD)(doc, src, &ok);
  var_free(&src);
  CHECK(hr == 0 && ok == 0, "load missing file S_OK + FALSE");
  perr = nullptr;
  slot<FnNodeOut>(doc, S_PARSE_ERROR)(doc, &perr);
  reason = get_bstr(perr, S_ERR_REASON);
  CHECK(reason.find("cannot open") != std::string::npos,
        "load missing file reason named");
  release(perr);

  release(doc);
  printf("test_msxml: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}

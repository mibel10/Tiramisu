// tiramisu/src/trt/bridge_msxml.h
// MSXML (msxml3.dll / msxml6.dll / msxml.dll) bridge. See bridge_msxml.cpp.
//
// CLSID_DOMDocument{,30,40,60} + FreeThreadedDOMDocument{,30,40,60}
// CoCreate into a real small XML parser + IXMLDOMDocument/Node/Element/
// NodeList/NamedNodeMap/Attribute/ParseError surface, and
// CLSID_XSLTemplate{,30,40,60} into IXSLTemplate/IXSLProcessor over a
// real XSLT 1.0 core engine (transformNode/transformNodeToObject too).
// XMLHTTP and friends are NOT registered: they keep failing
// REGDB_E_CLASSNOTREG named, so games take their fallback path.
#ifndef TIRAMISU_BRIDGE_MSXML_H
#define TIRAMISU_BRIDGE_MSXML_H

#ifdef __cplusplus
extern "C" {
#endif

// Register msxml3/msxml6/msxml as BUILTIN and the DOMDocument +
// XSLTemplate CLSID personalities with the ole32 bridge. Idempotent.
int trt_bridge_register_msxml(void);

// Host/test entry: create a DOMDocument for the requested IID
// (IXMLDOMDocument/2, IXMLDOMNode, IDispatch, IUnknown).
int trt_msxml_create_document(const void* iid, void** out);

#ifdef __cplusplus
}
#endif

#endif

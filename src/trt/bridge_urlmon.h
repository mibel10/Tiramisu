// tiramisu/src/trt/bridge_urlmon.h
// urlmon.dll for the guest (bridge_urlmon.cpp). R7 slice 1 (2026-12-22).
//
// REAL: URLDownloadToFileA/W, URLDownloadToCacheFileA/W,
// URLOpenBlockingStreamA/W, URLOpenStreamA/W (asynchronous with a
// callback: worker-thread download, OnDataAvailable delivery),
// URLOpenPullStreamA/W (blocking-read pull model) over the shared
// net_http transport (plain HTTP streaming; HTTPS through the OS TLS stack
// on console/desktop, honest INET_E_SECURITY_PROBLEM where no TLS stack
// exists — never a silent downgrade to HTTP), file:// through the VFS,
// redirects, IBindStatusCallback OnStartBinding/OnProgress/OnStopBinding
// with real byte counts, FindMimeFromData content sniffing,
// CoInternetParseUrl/CombineUrl/CompareUrl/QueryInfo, IsValidURL,
// ObtainUserAgentString, CoInternetGetSession (option store),
// CoInternetCreateSecurityManager / CoInternetCreateZoneManager with
// MapUrlToZone + named default zone-action policies (guest-set overrides
// are stored and honoured by later queries).
//
// Async moniker binding (slice 2): CreateURLMoniker/Ex, IMoniker
// BindToStorage/BindToObject (IStream only) with IBindCtx +
// Register/RevokeBindStatusCallback, GetBindInfo BINDF_ASYNCHRONOUS /
// BINDF_ASYNCSTORAGE (E_PENDING reads), OnDataAvailable with truthful
// BSCF flags and byte counts, OnObjectAvailable, IBinding
// Abort/Suspend/Resume/GetBindResult, IInternetSession::CreateBinding,
// IPersistStream Save/Load ([MS-OSHARED] URLMoniker format).
//
// HONEST LIMITS (named in the log, never fake success): no pluggable
// protocols (RegisterNameSpace/RegisterMimeFilter E_NOTIMPL), no
// IStorage/object activation or code download (BindToObject to a
// non-stream IID is E_NOINTERFACE), GetClassID E_NOTIMPL (the
// CLSID_URLMoniker value is unverified and not invented), Abort takes
// effect at the next chunk boundary, no persistent zone mappings, no
// custom policies, no
// security UI (PromptAction is E_NOTIMPL — user consent is never faked),
// zone policies are reported defaults only: nothing here is a browser
// engine and no policy is enforced against guest code. FTP and other
// non-http/https/file schemes fail INET_E_UNKNOWN_PROTOCOL.
#ifndef TIRAMISU_BRIDGE_URLMON_H
#define TIRAMISU_BRIDGE_URLMON_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Register urlmon.dll as BUILTIN.
int trt_bridge_register_urlmon(void);

#ifdef __cplusplus
}
#endif

#endif

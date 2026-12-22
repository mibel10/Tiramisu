// tiramisu/src/trt/bridge_httpapi.h
// HTTP Server API (httpapi.dll): a real HTTP/1.1 server over host
// sockets. See bridge_httpapi.cpp for what is real and what is parked
// named (SSL, HTTP/2, authentication, async overlapped I/O).
#ifndef TIRAMISU_BRIDGE_HTTPAPI_H
#define TIRAMISU_BRIDGE_HTTPAPI_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Register httpapi.dll as BUILTIN with its server exports. Idempotent.
int trt_bridge_register_httpapi(void);

#ifdef __cplusplus
}
#endif

#endif

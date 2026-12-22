// tiramisu/src/trt/bridge_net_services.h
// sensapi / rasapi32 / httpapi / websocket honest surface (R11 slice 1).
// See bridge_net_services.cpp. Never fake connected/online/listening.
#ifndef TIRAMISU_BRIDGE_NET_SERVICES_H
#define TIRAMISU_BRIDGE_NET_SERVICES_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Register sensapi.dll, rasapi32.dll, httpapi.dll and websocket.dll as
// BUILTIN with their honest-surface exports. Idempotent.
int trt_bridge_register_net_services(void);

// Test hooks (offline gate): inject the IsNetworkAlive WAN probe result
// and clock so tests never generate real external traffic and can prove
// the probe cache. Passing nullptr restores the live probe / real clock
// and clears the cache.
typedef int (*trt_net_services_probe_fn)(void);
typedef u64 (*trt_net_services_clock_fn)(void);
void trt_net_services_set_probe_for_test(trt_net_services_probe_fn fn);
void trt_net_services_set_clock_for_test(trt_net_services_clock_fn fn);

#ifdef __cplusplus
}
#endif

#endif

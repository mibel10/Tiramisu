// tiramisu/src/trt/bridge_directplay.cpp
// DirectPlay honest-fail exports (see bridge_directplay.h).
//
// Every create/enumerate entry point returns E_NOTIMPL and nulls its
// out-pointer. No fake session, no fake lobby, no success the game could
// mistake for working multiplayer. The first call logs the reason in plain
// words so the failure card / log names DirectPlay, not a bare HRESULT.
#include "bridge_directplay.h"
#include "thunk.h"
#include "trt.h"

#include <atomic>
#include <cstdio>

namespace {

// E_NOTIMPL: the documented COM "not implemented" failure. DirectPlay's own
// DPERR_* codes are not invented here.
constexpr i32 k_e_notimpl = static_cast<i32>(0x80004001u);

std::atomic<bool> g_logged{false};

i32 directplay_unsupported(const char* what, void** out) {
  if (out) *out = nullptr;
  if (!g_logged.exchange(true)) {
    char line[192];
    snprintf(line, sizeof(line),
             "trt: DirectPlay %s -> E_NOTIMPL (DirectPlay multiplayer is "
             "not supported on this console)",
             what);
    trt_core_log(line);
  }
  return k_e_notimpl;
}

}  // namespace

extern "C" {

// dplayx.dll (DirectPlay 4/6/7 + lobby)
i32 TRT_GUEST_ABI trt_dplay_DirectPlayCreate(void* guid, void** out,
                                             void* outer) {
  (void)guid;
  (void)outer;
  return directplay_unsupported("DirectPlayCreate", out);
}
i32 TRT_GUEST_ABI trt_dplay_DirectPlayEnumerateA(void* callback,
                                                 void* context) {
  (void)callback;
  (void)context;
  return directplay_unsupported("DirectPlayEnumerateA", nullptr);
}
i32 TRT_GUEST_ABI trt_dplay_DirectPlayEnumerateW(void* callback,
                                                 void* context) {
  (void)callback;
  (void)context;
  return directplay_unsupported("DirectPlayEnumerateW", nullptr);
}
i32 TRT_GUEST_ABI trt_dplay_DirectPlayLobbyCreateA(void* guid, void** out,
                                                   void* outer, void* data,
                                                   u32 data_size) {
  (void)guid;
  (void)outer;
  (void)data;
  (void)data_size;
  return directplay_unsupported("DirectPlayLobbyCreateA", out);
}
i32 TRT_GUEST_ABI trt_dplay_DirectPlayLobbyCreateW(void* guid, void** out,
                                                   void* outer, void* data,
                                                   u32 data_size) {
  (void)guid;
  (void)outer;
  (void)data;
  (void)data_size;
  return directplay_unsupported("DirectPlayLobbyCreateW", out);
}

// dpnet.dll (DirectPlay8 peer/client/server/address/lobbied app)
i32 TRT_GUEST_ABI trt_dplay_DirectPlay8PeerCreate(void* iid, void** out,
                                                  void* outer) {
  (void)iid;
  (void)outer;
  return directplay_unsupported("DirectPlay8PeerCreate", out);
}
i32 TRT_GUEST_ABI trt_dplay_DirectPlay8ClientCreate(void* iid, void** out,
                                                    void* outer) {
  (void)iid;
  (void)outer;
  return directplay_unsupported("DirectPlay8ClientCreate", out);
}
i32 TRT_GUEST_ABI trt_dplay_DirectPlay8ServerCreate(void* iid, void** out,
                                                    void* outer) {
  (void)iid;
  (void)outer;
  return directplay_unsupported("DirectPlay8ServerCreate", out);
}
i32 TRT_GUEST_ABI trt_dplay_DirectPlay8AddressCreate(void* iid, void** out,
                                                     void* outer) {
  (void)iid;
  (void)outer;
  return directplay_unsupported("DirectPlay8AddressCreate", out);
}
i32 TRT_GUEST_ABI trt_dplay_DirectPlay8LobbiedApplicationCreate(void* iid,
                                                                void** out,
                                                                void* outer) {
  (void)iid;
  (void)outer;
  return directplay_unsupported("DirectPlay8LobbiedApplicationCreate", out);
}

// dpnhpast.dll (DirectPlay8 NAT resolver)
i32 TRT_GUEST_ABI trt_dplay_DirectPlay8NATResolverCreate(void* iid, void** out,
                                                         void* outer) {
  (void)iid;
  (void)outer;
  return directplay_unsupported("DirectPlay8NATResolverCreate", out);
}

// dpvoice.dll (DirectPlay Voice)
i32 TRT_GUEST_ABI trt_dplay_DirectPlayVoiceCreate(void* guid, void** out,
                                                  void* outer) {
  (void)guid;
  (void)outer;
  return directplay_unsupported("DirectPlayVoiceCreate", out);
}

int trt_bridge_register_directplay(void) {
  static const trt_named_fn k_dplayx[] = {
      {"DirectPlayCreate", (void*)&trt_dplay_DirectPlayCreate,
       TRT_IMPL_NAMED_SILENT},
      {"DirectPlayEnumerateA", (void*)&trt_dplay_DirectPlayEnumerateA,
       TRT_IMPL_NAMED_SILENT},
      {"DirectPlayEnumerateW", (void*)&trt_dplay_DirectPlayEnumerateW,
       TRT_IMPL_NAMED_SILENT},
      {"DirectPlayLobbyCreateA", (void*)&trt_dplay_DirectPlayLobbyCreateA,
       TRT_IMPL_NAMED_SILENT},
      {"DirectPlayLobbyCreateW", (void*)&trt_dplay_DirectPlayLobbyCreateW,
       TRT_IMPL_NAMED_SILENT},
  };
  static const trt_named_fn k_dpnet[] = {
      {"DirectPlay8PeerCreate", (void*)&trt_dplay_DirectPlay8PeerCreate,
       TRT_IMPL_NAMED_SILENT},
      {"DirectPlay8ClientCreate", (void*)&trt_dplay_DirectPlay8ClientCreate,
       TRT_IMPL_NAMED_SILENT},
      {"DirectPlay8ServerCreate", (void*)&trt_dplay_DirectPlay8ServerCreate,
       TRT_IMPL_NAMED_SILENT},
      {"DirectPlay8AddressCreate", (void*)&trt_dplay_DirectPlay8AddressCreate,
       TRT_IMPL_NAMED_SILENT},
      {"DirectPlay8LobbiedApplicationCreate",
       (void*)&trt_dplay_DirectPlay8LobbiedApplicationCreate,
       TRT_IMPL_NAMED_SILENT},
  };
  static const trt_named_fn k_dpnhpast[] = {
      {"DirectPlay8NATResolverCreate",
       (void*)&trt_dplay_DirectPlay8NATResolverCreate, TRT_IMPL_NAMED_SILENT},
  };
  static const trt_named_fn k_dpvoice[] = {
      {"DirectPlayVoiceCreate", (void*)&trt_dplay_DirectPlayVoiceCreate,
       TRT_IMPL_NAMED_SILENT},
  };
  trt_module_register("dplayx.dll", TRT_ROUTE_BUILTIN, k_dplayx,
                      (int)(sizeof(k_dplayx) / sizeof(k_dplayx[0])));
  trt_module_register("dpnet.dll", TRT_ROUTE_BUILTIN, k_dpnet,
                      (int)(sizeof(k_dpnet) / sizeof(k_dpnet[0])));
  trt_module_register("dpnhpast.dll", TRT_ROUTE_BUILTIN, k_dpnhpast,
                      (int)(sizeof(k_dpnhpast) / sizeof(k_dpnhpast[0])));
  trt_module_register("dpvoice.dll", TRT_ROUTE_BUILTIN, k_dpvoice,
                      (int)(sizeof(k_dpvoice) / sizeof(k_dpvoice[0])));
  return 0;
}

}  // extern "C"

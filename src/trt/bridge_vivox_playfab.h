// tiramisu/src/trt/bridge_vivox_playfab.h
// Honest offline-safe Vivox (vx_sdk.dll / vivoxsdk.dll) and PlayFab
// (PlayFabCore.dll / PlayFabServices.dll / PlayFabMultiplayer.dll /
// Party.dll) bridges, plus the minimal xgameruntime.dll XAsync surface
// PlayFab titles need to observe async completion.
//
// Contract (honest runtime, zero fake backend): local lifecycle and
// local-only state succeed for real; anything that needs the Vivox or
// PlayFab service (connector/login/channel join, title/entity login,
// lobby/matchmaking, Party network) fails named in the SDK's own error
// space and delivers the failure through the same response / event /
// state-change / XAsync completion path the real SDK uses, so titles
// reach their offline handling instead of hanging. No session tickets,
// entity IDs/tokens, network descriptors or connected state are ever
// invented. Real service connectivity is parked: it needs title
// credentials and a network route this runtime does not provide.
#ifndef TIRAMISU_BRIDGE_VIVOX_PLAYFAB_H
#define TIRAMISU_BRIDGE_VIVOX_PLAYFAB_H

#ifdef __cplusplus
extern "C" {
#endif

int trt_bridge_register_vivox_playfab(void);

#ifdef __cplusplus
}
#endif

#endif

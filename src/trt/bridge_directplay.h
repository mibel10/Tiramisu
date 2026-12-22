// tiramisu/src/trt/bridge_directplay.h
// DirectPlay (dplayx/dpnet/dpnhpast/dpvoice) honest-fail surface.
//
// DirectPlay multiplayer is NOT SUPPORTED: there are no DP8 sessions, lobby,
// or voice here, and none is simulated. These exports exist so a title that
// imports DirectPlay binds and then fails visibly with a named, documented
// failure (E_NOTIMPL, out-pointers nulled) instead of dying on a generic
// missing-module error — and the launch preflight names DirectPlay in the
// verdict before first launch (TRT_PRE_DIRECTPLAY).
#ifndef TIRAMISU_BRIDGE_DIRECTPLAY_H
#define TIRAMISU_BRIDGE_DIRECTPLAY_H

#ifdef __cplusplus
extern "C" {
#endif

int trt_bridge_register_directplay(void);

#ifdef __cplusplus
}
#endif

#endif

// tiramisu/src/trt/bridge_comctl.h
// COMCTL32 for the guest (bridge_comctl.cpp).
//
// Common controls: state-only window classes (progress/trackbar/updown/
// status/tab/header/tooltip/link/toolbar/datetime/monthcal/hotkey/
// listview/treeview) with real message state and no rendering, plus real
// SetWindowSubclass chain dispatch. InitCommonControlsEx returns TRUE
// only for ICC bits backed by those classes; userex/cool/internet/
// pagescroller/nativefont return FALSE.
//
// OrTMM imports COMCTL32 BY ORDINAL: #380 = InitCommonControlsEx on x64.
// The bridge registers the same function under the "#380" ordinal name so
// an ordinal-only import binds to the real bridge function.
#ifndef TIRAMISU_BRIDGE_COMCTL_H
#define TIRAMISU_BRIDGE_COMCTL_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Register comctl32.dll as BUILTIN (InitCommonControls/Ex + ordinal #380).
int trt_bridge_register_comctl(void);

#ifdef __cplusplus
}
#endif

#endif

// tiramisu/src/trt/bridge_mfc.h
// MFC/ATL legacy honesty bundle slice 1 (R15): mfc140.dll / mfc140u.dll /
// atl140.dll. See bridge_mfc.cpp for what is real (CStringA/CStringW string
// core, ATL COM-pointer/connection helpers) and what is a named failure
// (CWnd/CDialog window creation, COM server registration -- never fake
// window/dialog/registration success).
#ifndef TIRAMISU_BRIDGE_MFC_H
#define TIRAMISU_BRIDGE_MFC_H

#ifdef __cplusplus
extern "C" {
#endif

// Register mfc140/mfc140u/atl140 as BUILTIN. Idempotent.
int trt_bridge_register_mfc(void);

#ifdef __cplusplus
}
#endif

#endif

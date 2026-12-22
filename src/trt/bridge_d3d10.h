// tiramisu/src/trt/bridge_d3d10.h
// The D3D10 / D3D10.1 bridge (R3 slice 1, 2026-12-22).
//
// Before this, d3d10.dll / d3d10_1.dll / d3d10core.dll had NO bridge at
// all: imports fell to the dynamic synthesizer and got fake success.
// Now device creation routes onto the host D3D11 device/context pair
// (trt_gpu_hooks_get) through a real ID3D10Device[1] wrapper object:
// the guest never sees the raw host device, so interface identity is
// ours to keep (QI for ID3D10Device/Device1/IUnknown returns the same
// wrapper; IDXGIDevice is a stable sub-object of it).
//
// Semantics that honestly map onto D3D11 are forwarded (most of the
// device vtable; enum values and desc layouts largely coincide, the
// exceptions are translated in bridge_d3d10.cpp). Semantics that do
// not map fail by name: E_NOTIMPL / DXGI_ERROR_UNSUPPORTED /
// E_NOINTERFACE / E_INVALIDARG plus a trt_core_log line. Nothing here
// fakes success.
#ifndef TIRAMISU_BRIDGE_D3D10_H
#define TIRAMISU_BRIDGE_D3D10_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Register d3d10.dll / d3d10_1.dll / d3d10core.dll as BUILTIN.
// Called from trt_bridge_register_d3d() so both existing call sites
// (host boot + offline tests) pick it up.
int trt_bridge_register_d3d10(void);

#ifdef __cplusplus
}
#endif

#endif // TIRAMISU_BRIDGE_D3D10_H

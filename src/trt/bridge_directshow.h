// tiramisu/src/trt/bridge_directshow.h
// DirectShow slice 1 (R5, 2026-12-22): registered honest surface +
// FilterGraph shell for quartz / devenum / amstream / strmiids / qcap /
// qedit / msdmo.
//
// Plainly: there is NO DirectShow decoder and NO renderer here. No
// cutscene plays through this bridge. What exists is the real COM
// surface a 2000s title probes first -- a FilterGraph object whose
// QueryInterface answers IGraphBuilder / IFilterGraph / IMediaControl /
// IMediaEvent[Ex] / IMediaSeeking / IMediaPosition / IBasicVideo /
// IBasicAudio / IVideoWindow with truthful state, a CaptureGraphBuilder2
// and a SystemDeviceEnum shell, and the quartz AMGetErrorText formatters.
//
// Honesty contract (never fake playback success):
//   * RenderFile / AddSourceFilter / Render / Connect fail named with
//     VFW_E_CANNOT_RENDER and queue EC_ERRORABORT carrying that HRESULT,
//     so the title's documented skip path runs and event waiters wake.
//     There is never an EC_COMPLETE for a file that did not play, never
//     State_Running, and never invented geometry / fps / duration.
//   * IMediaControl::Run/Pause on the (always) unrendered graph fail
//     VFW_E_NOT_CONNECTED; Stop is S_OK (already stopped); GetState is
//     State_Stopped.
//   * WaitForCompletion never hangs: it returns immediately with the
//     queued EC_ERRORABORT outcome, or E_ABORT when no event is queued
//     (no completion is ever coming from a graph that cannot render).
//     GetEvent likewise returns E_ABORT immediately on an empty queue
//     instead of blocking for msTimeout. This is the documented
//     skip-cutscene semantics, mirrored from the MF EOS reader.
//   * Seeking reports zero capabilities; duration/position fail
//     VFW_E_NOT_CONNECTED. Video size fails VFW_E_NOT_CONNECTED.
//     Window/audio put_* properties are stored and readable (real
//     state), but get_Visible is always OAFALSE: no window exists.
//   * devenum enumerates truthful-empty (S_FALSE + NULL: no capture
//     devices, no renderer moniker yet). amstream/qedit classes and the
//     VMR9 fail REGDB_E_CLASSNOTREG named. msdmo DMOEnum is S_FALSE
//     empty. DllRegisterServer/UnregisterServer are E_NOTIMPL named
//     everywhere (no registry COM server registration).
//
// The launch preflight names quartz/devenum/amstream imports as a note
// ("uses DirectShow video -- cutscenes unsupported (skipped)"), never a
// whole-game NOT SUPPORTED blocker: cutscene-only is the common case.
#ifndef TIRAMISU_BRIDGE_DIRECTSHOW_H
#define TIRAMISU_BRIDGE_DIRECTSHOW_H

#ifdef __cplusplus
extern "C" {
#endif

// Register quartz/devenum/amstream/strmiids/qcap/qedit/msdmo as BUILTIN
// and the DirectShow CLSID personalities with the ole bridge.
int trt_bridge_register_directshow(void);

#ifdef __cplusplus
}
#endif

#endif  // TIRAMISU_BRIDGE_DIRECTSHOW_H

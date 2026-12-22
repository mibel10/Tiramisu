// tiramisu/src/trt/bridge_directshow.h
// DirectShow slices 1+2 (2026-12-22): registered honest surface +
// FilterGraph for quartz / devenum / amstream / strmiids / qcap /
// qedit / msdmo, plus a real AVI/WAV/MP3/Ogg source+renderer engine.
//
// What plays for real: RIFF/WAVE (PCM, IEEE float, A-law, u-law,
// IMA-ADPCM, MS-ADPCM, MP3-in-WAV), standalone MP3 and Ogg Vorbis,
// and single-segment AVI with uncompressed video (RGB24/32, YUY2,
// UYVY, I420/IYUV, YV12, NV12) and/or audio in the formats above
// (MP3-in-AVI included). Audio is decoded to s16 PCM with the in-tree
// ACM/dr_mp3/stb_vorbis decoders and paced into the host voice sink;
// position/duration come from the real stream data; seeking is
// frame-accurate against the decoded PCM and the AVI chunk table;
// EC_COMPLETE is queued only when the clock reaches the stop
// position. AddSourceFilter returns a real IBaseFilter with IPin
// output pins (media types, connection state); EnumFilters lists the
// source and renderer filters that actually exist.
//
// Honesty contract (never fake playback success):
//   * Unsupported containers/codecs (WMV, MPEG, H.264/Xvid AVI, AC3,
//     ...) fail RenderFile/AddSourceFilter named with
//     VFW_E_CANNOT_RENDER and queue EC_ERRORABORT carrying that
//     HRESULT, so the title's documented skip path runs. A missing
//     file is VFW_E_NOT_FOUND. There is never an EC_COMPLETE for a
//     file that did not play, and never invented geometry/duration.
//   * Parked, named in logs: compressed-video decoding, partial
//     render (audio-only when video is unsupported), OpenDML AVIX,
//     multi-audio/multi-video-stream AVI, files over the 128MB load
//     cap, guest filter hosting, external reference clocks, variable
//     playback rate, segment seeking, IVideoWindow presentation (no
//     compositor surface yet; IBasicVideo geometry/GetCurrentImage
//     are real), GetEventHandle, and filter CLSIDs.
//   * WaitForCompletion/GetEvent wait only while the graph is
//     actually running; otherwise they return E_ABORT immediately
//     instead of hanging. IMediaEventEx notify-window messages are
//     posted for real (wParam 0, lParam = instance data).
//   * devenum enumerates truthful-empty (S_FALSE + NULL: no capture
//     devices). amstream/qedit classes and the VMR9 fail
//     REGDB_E_CLASSNOTREG named. msdmo DMOEnum is S_FALSE empty.
//     DllRegisterServer/UnregisterServer are E_NOTIMPL named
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

// tiramisu/src/trt/bridge_dmusic.h
// DirectMusic family (dmusic/dmsynth/dmloader/dmime/dmstyle/dmband/
// dmcompos/dmusic32/dmscript): SMF segment playback through a DLS
// collection via a software synth to the host audio sink. See
// bridge_dmusic.cpp for implemented vs named-fail surface.
#ifndef TIRAMISU_BRIDGE_DMUSIC_H
#define TIRAMISU_BRIDGE_DMUSIC_H

#ifdef __cplusplus
extern "C" {
#endif

// Register the DirectMusic family modules as BUILTIN and the real /
// named-fail CLSID personalities with the ole32 bridge. Idempotent.
int trt_bridge_register_dmusic(void);

// Host/test entry: create an object for a CLSID/IID pair
// (Performance/Loader/Composer/DirectMusic core/Segment/Collection),
// or the named REGDB_E_CLASSNOTREG failure for the remaining
// DirectMusic classes (style/band/script/song/...).
int trt_dmusic_create(const void* clsid, const void* iid, void** out);

#ifdef __cplusplus
}
#endif

#endif

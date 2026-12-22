// tiramisu/src/trt/bridge_dmusic.h
// DirectMusic family (dmusic/dmsynth/dmloader/dmime/dmstyle/dmband/
// dmcompos/dmusic32/dmscript) honest shell. See bridge_dmusic.cpp.
#ifndef TIRAMISU_BRIDGE_DMUSIC_H
#define TIRAMISU_BRIDGE_DMUSIC_H

#ifdef __cplusplus
extern "C" {
#endif

// Register the DirectMusic family modules as BUILTIN and the shell /
// named-fail CLSID personalities with the ole32 bridge. Idempotent.
int trt_bridge_register_dmusic(void);

// Host/test entry: create a shell object for a CLSID/IID pair
// (Performance/Loader/Composer/DirectMusic core), or the named
// REGDB_E_CLASSNOTREG failure for the remaining DirectMusic classes.
int trt_dmusic_create(const void* clsid, const void* iid, void** out);

#ifdef __cplusplus
}
#endif

#endif

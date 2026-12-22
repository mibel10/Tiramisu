#ifndef TRT_BRIDGE_DSTORAGE_H
#define TRT_BRIDGE_DSTORAGE_H
extern "C" int trt_bridge_register_dstorage(void);

// SDK version this bridge implements: DirectStorage 1.2.3 ABI (the queue /
// request layouts in bridge_dstorage.cpp mirror Microsoft.Direct3D.
// DirectStorage 1.2.3). Encoded major*100+minor*10+patch = 123. Unity's
// player probes the main exe for an exported DStorageSDKVersion data
// symbol (Agility-style contract); when the guest exe does not export it,
// trt_GetProcAddress synthesizes it from this constant and logs the
// handout so telemetry shows whether the title progressed past the probe.
// The encoding is not publicly documented by Microsoft/Unity; 123 is the
// honest statement of the ABI served here, not a guessed guest value.
#define TRT_DSTORAGE_SDK_VERSION 123u
extern "C" unsigned int* trt_dstorage_sdk_version_ptr(void);
#endif

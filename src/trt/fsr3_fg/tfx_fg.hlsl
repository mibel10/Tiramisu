// tiramisu/src/trt/fsr3_fg/tfx_fg.hlsl
// TFX (Tiramisu Flux) Phase 1 Frame Generation shaders (Direct3D 11 SM 5.0).
//
// Adapts AMD FidelityFX SDK v1.1.4 (MIT License, GPUOpen-LibrariesAndSDKs/FidelityFX-SDK)
// ffx_opticalflow + ffx_frameinterpolation headers to Direct3D 11 cs_5_0:
//   - Replaces SM6 wave intrinsics with LDS groupshared reductions (FFX_SPD_NO_WAVE_OPERATIONS,
//     non-FFX_WAVE 64-lane SAD/min reductions).
//   - Uses single-component 32-bit UAVs (R32_UINT packed int16x2 optical flow & SCD slots) and
//     SRV reads between passes so Feature Level 11.0 executes without TypedUAVLoadAdditionalFormats.
//   - Flow-only frame interpolation tuned for game content (low sub-pixel deadzone, zero-div
//     guards, frame-1 warmup, sRGB/linear output symmetry, mip-pyramid hole inpainting).
//
// Copyright (c) 2024 Advanced Micro Devices, Inc. (FidelityFX SDK components, MIT)
// Tiramisu D3D11 SM5.0 integration (c) Tiramisu contributors (MIT)

#define FFX_GPU  1
#define FFX_HLSL 1
#define FFX_HALF 0
#define FFX_HLSL_SM 50

// Disable SM6 wave/subgroup intrinsics in SPD and OpticalFlow.
#define FFX_SPD_NO_WAVE_OPERATIONS 1
#undef FFX_WAVE

// Use portable SAD/QSad in FL11.0 SM5.0 (or msad4 only when explicitly enabled).
#define FFX_OPTICALFLOW_FIX_TOP_LEFT_BIAS 1
#define FFX_LOCAL_SEARCH_FALLBACK 1
#define FFX_OPTICALFLOW_BLOCK_SIZE 8

// Core FidelityFX GPU definitions
#ifdef __cplusplus
// (never compiled as C++)
#endif
#include "ffx_core.h"

#pragma warning(disable: 3205)
#pragma warning(disable: 3571)

// ---------------------------------------------------------------------------
// Optical Flow passes
// ---------------------------------------------------------------------------
#if defined(TFX_FG_PASS_PREPARE_LUMA) || defined(TFX_FG_PASS_LUMA_PYRAMID) || \
    defined(TFX_FG_PASS_GENERATE_SCD_HISTOGRAM) || defined(TFX_FG_PASS_COMPUTE_SCD_DIVERGENCE) || \
    defined(TFX_FG_PASS_COMPUTE_OF) || defined(TFX_FG_PASS_FILTER_OF) || \
    defined(TFX_FG_PASS_SCALE_OF)

#include "opticalflow/ffx_opticalflow_common.h"

cbuffer cbOF : register(b0)
{
    FfxInt32x2   iInputLumaResolution;
    FfxUInt32    uOpticalFlowPyramidLevel;
    FfxUInt32    uOpticalFlowPyramidLevelCount;

    FfxUInt32    iFrameIndex;
    FfxUInt32    backbufferTransferFunction;
    FfxFloat32x2 minMaxLuminance;
};

cbuffer cbOF_SPD : register(b1)
{
    FfxUInt32   mips;
    FfxUInt32   numWorkGroups;
    FfxUInt32x2 workGroupOffset;
    FfxUInt32   numWorkGroupOpticalFlowInputPyramid;
    FfxUInt32   pad0_;
    FfxUInt32   pad1_;
    FfxUInt32   pad2_;
};

FfxInt32x2 DisplaySize()                   { return iInputLumaResolution; }
FfxUInt32  FrameIndex()                    { return iFrameIndex; }
FfxUInt32  BackbufferTransferFunction()    { return backbufferTransferFunction; }
FfxFloat32x2 MinMaxLuminance()             { return minMaxLuminance; }
// Game-content tuning: 0.55 threshold rejects 2D UI flashes while catching real cuts.
FfxBoolean CrossedSceneChangeThreshold(FfxFloat32 sceneChangeValue) { return sceneChangeValue > 0.55f; }
FfxUInt32  OpticalFlowPyramidLevel()       { return uOpticalFlowPyramidLevel; }
FfxUInt32  OpticalFlowPyramidLevelCount()  { return uOpticalFlowPyramidLevelCount; }
FfxUInt32  NumWorkGroups()                 { return numWorkGroupOpticalFlowInputPyramid; }

// Packed int16x2 helpers in R32_UINT so LoadRwOpticalFlow obeys D3D11 SM5.0 X3676.
FfxUInt32 TfxPackOfVec(FfxInt32x2 v)
{
    return (FfxUInt32(v.x) & 0xFFFFu) | ((FfxUInt32(v.y) & 0xFFFFu) << 16u);
}
FfxInt32x2 TfxUnpackOfVec(FfxUInt32 p)
{
    return FfxInt32x2(FfxInt32(p << 16u) >> 16, FfxInt32(p) >> 16);
}

#if defined(TFX_FG_PASS_PREPARE_LUMA)
Texture2D<FfxFloat32x4>   r_input_color         : register(t0);
RWTexture2D<FfxUInt32>    rw_optical_flow_input : register(u0);

FfxFloat32x4 LoadInputColor(FfxUInt32x2 iPxHistory)
{
    FfxInt32x2 clamped = clamp(FfxInt32x2(iPxHistory), FfxInt32x2(0, 0), iInputLumaResolution - FfxInt32x2(1, 1));
    return r_input_color[clamped];
}
void StoreOpticalFlowInput(FfxInt32x2 iPxPos, FfxUInt32 fLuma)
{
    if (iPxPos.x >= 0 && iPxPos.y >= 0 && iPxPos.x < iInputLumaResolution.x && iPxPos.y < iInputLumaResolution.y)
        rw_optical_flow_input[iPxPos] = fLuma;
}

#include "opticalflow/ffx_opticalflow_prepare_luma.h"

[numthreads(16, 16, 1)]
void CS(int2 iGlobalId : SV_DispatchThreadID, int iLocalIndex : SV_GroupIndex)
{
    PrepareLuma(iGlobalId, iLocalIndex);
}
#endif // TFX_FG_PASS_PREPARE_LUMA

#if defined(TFX_FG_PASS_LUMA_PYRAMID)
Texture2D<FfxUInt32>  r_optical_flow_input         : register(t0);
RWTexture2D<FfxUInt32> rw_optical_flow_input_level_1 : register(u0);
RWTexture2D<FfxUInt32> rw_optical_flow_input_level_2 : register(u1);
RWTexture2D<FfxUInt32> rw_optical_flow_input_level_3 : register(u2);
RWTexture2D<FfxUInt32> rw_optical_flow_input_level_4 : register(u3);
RWTexture2D<FfxUInt32> rw_optical_flow_input_level_5 : register(u4);
RWTexture2D<FfxUInt32> rw_optical_flow_input_level_6 : register(u5);

FfxUInt32 LoadRwOpticalFlowInput(FfxInt32x2 iPxPos)
{
    FfxInt32x2 clamped = clamp(iPxPos, FfxInt32x2(0, 0), iInputLumaResolution - FfxInt32x2(1, 1));
    return r_optical_flow_input[clamped];
}

void SPD_SetMipmap(int2 iPxPos, int index, float value)
{
    FfxUInt32 uVal = FfxUInt32(clamp(round(value), 0.0f, 255.0f));
    switch (index)
    {
    case 0: rw_optical_flow_input_level_1[iPxPos] = uVal; break;
    case 1: rw_optical_flow_input_level_2[iPxPos] = uVal; break;
    case 2: rw_optical_flow_input_level_3[iPxPos] = uVal; break;
    case 3: rw_optical_flow_input_level_4[iPxPos] = uVal; break;
    case 4: rw_optical_flow_input_level_5[iPxPos] = uVal; break;
    case 5: rw_optical_flow_input_level_6[iPxPos] = uVal; break;
    }
}

#include "opticalflow/ffx_opticalflow_compute_luminance_pyramid.h"

[numthreads(256, 1, 1)]
void CS(int2 iGlobalId : SV_DispatchThreadID, int2 iGroupId : SV_GroupID, int iLocalIndex : SV_GroupIndex)
{
    ComputeOpticalFlowInputPyramid(iGroupId, iLocalIndex);
}
#endif // TFX_FG_PASS_LUMA_PYRAMID

#if defined(TFX_FG_PASS_GENERATE_SCD_HISTOGRAM)
Texture2D<FfxUInt32>   r_optical_flow_input         : register(t0);
RWTexture2D<FfxUInt32> rw_optical_flow_scd_histogram : register(u0);

FfxUInt32 LoadOpticalFlowInput(FfxInt32x2 iPxPos)
{
    return r_optical_flow_input[iPxPos];
}
void AtomicIncrementSCDHistogram(FfxInt32 iIndex, FfxUInt32 valueToAdd)
{
    InterlockedAdd(rw_optical_flow_scd_histogram[FfxInt32x2(iIndex, 0)], valueToAdd);
}

#include "opticalflow/ffx_opticalflow_generate_scd_histogram.h"

[numthreads(32, 8, 1)]
void CS(int3 iGlobalId : SV_DispatchThreadID, int2 iLocalId : SV_GroupThreadID,
        int2 iGroupId : SV_GroupID, int iLocalIndex : SV_GroupIndex)
{
    int2 iGroupSize = int2(32, 8);
    GenerateSceneChangeDetectionHistogram(iGlobalId, iLocalId, iLocalIndex, iGroupId, iGroupSize);
}
#endif // TFX_FG_PASS_GENERATE_SCD_HISTOGRAM

#if defined(TFX_FG_PASS_COMPUTE_SCD_DIVERGENCE)
RWTexture2D<FfxUInt32>  rw_optical_flow_scd_histogram          : register(u0);
RWTexture2D<FfxFloat32> rw_optical_flow_scd_previous_histogram : register(u1);
RWTexture2D<FfxUInt32>  rw_optical_flow_scd_temp               : register(u2);
RWTexture2D<FfxUInt32>  rw_optical_flow_scd_output             : register(u3);

FfxUInt32 LoadRwSCDHistogram(FfxInt32 iIndex) { return rw_optical_flow_scd_histogram[FfxInt32x2(iIndex, 0)]; }
void StoreSCDHistogram(FfxInt32 iIndex, FfxUInt32 v) { rw_optical_flow_scd_histogram[FfxInt32x2(iIndex, 0)] = v; }
FfxFloat32 LoadRwSCDPreviousHistogram(FfxInt32 iIndex) { return rw_optical_flow_scd_previous_histogram[FfxInt32x2(iIndex, 0)]; }
void StoreSCDPreviousHistogram(FfxInt32 iIndex, FfxFloat32 v) { rw_optical_flow_scd_previous_histogram[FfxInt32x2(iIndex, 0)] = v; }
FfxUInt32 LoadRwSCDTemp(FfxInt32 iIndex) { return rw_optical_flow_scd_temp[FfxInt32x2(iIndex, 0)]; }
void AtomicIncrementSCDTemp(FfxInt32 iIndex, FfxUInt32 valueToAdd) { InterlockedAdd(rw_optical_flow_scd_temp[FfxInt32x2(iIndex, 0)], valueToAdd); }
void ResetSCDTemp()
{
    rw_optical_flow_scd_temp[FfxInt32x2(0, 0)] = 0;
    rw_optical_flow_scd_temp[FfxInt32x2(1, 0)] = 0;
    rw_optical_flow_scd_temp[FfxInt32x2(2, 0)] = 0;
}
FfxUInt32 LoadRwSCDOutput(FfxInt32 iIndex) { return rw_optical_flow_scd_output[FfxInt32x2(iIndex, 0)]; }
void StoreSCDOutput(FfxInt32 iIndex, FfxUInt32 v) { rw_optical_flow_scd_output[FfxInt32x2(iIndex, 0)] = v; }
FfxUInt32 AtomicIncrementSCDOutput(FfxInt32 iIndex, FfxUInt32 valueToAdd)
{
    FfxUInt32 initialValue;
    InterlockedAdd(rw_optical_flow_scd_output[FfxInt32x2(iIndex, 0)], valueToAdd, initialValue);
    return initialValue;
}

#include "opticalflow/ffx_opticalflow_compute_scd_divergence.h"

[numthreads(256, 1, 1)]
void CS(int3 iGlobalId : SV_DispatchThreadID, int2 iLocalId : SV_GroupThreadID,
        int2 iGroupId : SV_GroupID, int iLocalIndex : SV_GroupIndex)
{
    int2 iGroupSize = int2(256, 1);
    ComputeSCDHistogramsDivergence(iGlobalId, iLocalId, iLocalIndex, iGroupId, iGroupSize);
}
#endif // TFX_FG_PASS_COMPUTE_SCD_DIVERGENCE

#if defined(TFX_FG_PASS_COMPUTE_OF) || defined(TFX_FG_PASS_FILTER_OF) || defined(TFX_FG_PASS_SCALE_OF)
Texture2D<FfxUInt32>   r_optical_flow_input          : register(t0);
Texture2D<FfxUInt32>   r_optical_flow_previous_input : register(t1);
Texture2D<FfxUInt32>   r_optical_flow                : register(t2);
Texture2D<FfxUInt32>   r_optical_flow_previous       : register(t3);

RWTexture2D<FfxUInt32> rw_optical_flow               : register(u0);
RWTexture2D<FfxUInt32> rw_optical_flow_next_level    : register(u0);
RWTexture2D<FfxUInt32> rw_optical_flow_scd_output    : register(u1);

FfxUInt32 LoadOpticalFlowInput(FfxInt32x2 iPxPos) { return r_optical_flow_input[iPxPos]; }
FfxUInt32 LoadOpticalFlowPreviousInput(FfxInt32x2 iPxPos) { return r_optical_flow_previous_input[iPxPos]; }

FfxInt32x2 LoadOpticalFlow(FfxInt32x2 iPxPos)
{
    FfxInt32x2 levelSize = max(FfxInt32x2(1, 1), ((iInputLumaResolution + 7) / 8) >> uOpticalFlowPyramidLevel);
    FfxInt32x2 c = clamp(iPxPos, FfxInt32x2(0, 0), levelSize - FfxInt32x2(1, 1));
    return TfxUnpackOfVec(r_optical_flow[c]);
}
FfxInt32x2 LoadRwOpticalFlow(FfxInt32x2 iPxPos) { return TfxUnpackOfVec(rw_optical_flow[iPxPos]); }
FfxInt32x2 LoadPreviousOpticalFlow(FfxInt32x2 iPxPos)
{
    FfxInt32x2 levelSize = max(FfxInt32x2(1, 1), ((iInputLumaResolution + 7) / 8) >> uOpticalFlowPyramidLevel);
    FfxInt32x2 c = clamp(iPxPos, FfxInt32x2(0, 0), levelSize - FfxInt32x2(1, 1));
    return TfxUnpackOfVec(r_optical_flow_previous[c]);
}
void StoreOpticalFlow(FfxInt32x2 iPxPos, FfxInt32x2 motionVector)
{
    rw_optical_flow[iPxPos] = TfxPackOfVec(motionVector);
}
void StoreOpticalFlowNextLevel(FfxInt32x2 iPxPos, FfxInt32x2 motionVector)
{
    rw_optical_flow_next_level[iPxPos] = TfxPackOfVec(motionVector);
}

FfxUInt32 LoadRwSCDOutput(FfxInt32 iIndex) { return rw_optical_flow_scd_output[FfxInt32x2(iIndex, 0)]; }
FfxBoolean IsSceneChanged()
{
    if (FrameIndex() == 0)
        return true;
    return (LoadRwSCDOutput(SCD_OUTPUT_HISTORY_BITS_SLOT) & 1u) != 0;
}

FfxUInt32 LoadFirstImagePackedLuma(FfxInt32x2 iPxPos)
{
    const FfxInt32 w = max(1, iInputLumaResolution.x >> uOpticalFlowPyramidLevel);
    const FfxInt32 h = max(1, iInputLumaResolution.y >> uOpticalFlowPyramidLevel);
    FfxInt32x2 adj = FfxInt32x2(clamp(iPxPos.x, 0, max(0, w - 4)), clamp(iPxPos.y, 0, h - 1));
    FfxUInt32 l0 = LoadOpticalFlowInput(FfxInt32x2(min(w - 1, adj.x + 0), adj.y));
    FfxUInt32 l1 = LoadOpticalFlowInput(FfxInt32x2(min(w - 1, adj.x + 1), adj.y));
    FfxUInt32 l2 = LoadOpticalFlowInput(FfxInt32x2(min(w - 1, adj.x + 2), adj.y));
    FfxUInt32 l3 = LoadOpticalFlowInput(FfxInt32x2(min(w - 1, adj.x + 3), adj.y));
    return GetPackedLuma(w, iPxPos.x, l0, l1, l2, l3);
}

FfxUInt32 LoadSecondImagePackedLuma(FfxInt32x2 iPxPos)
{
    const FfxInt32 w = max(1, iInputLumaResolution.x >> uOpticalFlowPyramidLevel);
    const FfxInt32 h = max(1, iInputLumaResolution.y >> uOpticalFlowPyramidLevel);
    FfxInt32x2 adj = FfxInt32x2(clamp(iPxPos.x, 0, max(0, w - 4)), clamp(iPxPos.y, 0, h - 1));
    FfxUInt32 l0 = LoadOpticalFlowPreviousInput(FfxInt32x2(min(w - 1, adj.x + 0), adj.y));
    FfxUInt32 l1 = LoadOpticalFlowPreviousInput(FfxInt32x2(min(w - 1, adj.x + 1), adj.y));
    FfxUInt32 l2 = LoadOpticalFlowPreviousInput(FfxInt32x2(min(w - 1, adj.x + 2), adj.y));
    FfxUInt32 l3 = LoadOpticalFlowPreviousInput(FfxInt32x2(min(w - 1, adj.x + 3), adj.y));
    return GetPackedLuma(w, iPxPos.x, l0, l1, l2, l3);
}

#if defined(TFX_FG_PASS_COMPUTE_OF)
#include "opticalflow/ffx_opticalflow_compute_optical_flow_v5.h"
[numthreads(64, 1, 1)]
void CS(int2 iGlobalId : SV_DispatchThreadID, int2 iLocalId : SV_GroupThreadID,
        int2 iGroupId : SV_GroupID, int iLocalIndex : SV_GroupIndex)
{
    ComputeOpticalFlowAdvanced(iGlobalId, iLocalId, iGroupId, iLocalIndex);
}
#elif defined(TFX_FG_PASS_FILTER_OF)
#include "opticalflow/ffx_opticalflow_filter_optical_flow_v5.h"
[numthreads(16, 4, 1)]
void CS(int2 iGlobalId : SV_DispatchThreadID, int2 iLocalId : SV_GroupThreadID,
        int2 iGroupId : SV_GroupID, int iLocalIndex : SV_GroupIndex)
{
    FilterOpticalFlow(iGlobalId, iLocalId, iGroupId, iLocalIndex);
}
#elif defined(TFX_FG_PASS_SCALE_OF)
#define FFX_OPTICALFLOW_THREAD_GROUP_WIDTH  4
#define FFX_OPTICALFLOW_THREAD_GROUP_HEIGHT 4
#define FFX_OPTICALFLOW_THREAD_GROUP_DEPTH  4
#include "opticalflow/ffx_opticalflow_scale_optical_flow_advanced_v5.h"
[numthreads(4, 4, 4)]
void CS(int3 iGlobalId : SV_DispatchThreadID, int3 iLocalId : SV_GroupThreadID)
{
    ScaleOpticalFlowAdvanced(iGlobalId, iLocalId);
}
#endif
#endif // OF Compute / Filter / Scale
#endif // Optical Flow passes

// ---------------------------------------------------------------------------
// Frame Interpolation passes (Phase 1 flow-only: prev + curr + optical flow)
// ---------------------------------------------------------------------------
#if defined(TFX_FG_PASS_OF_VECTOR_FIELD) || defined(TFX_FG_PASS_FRAME_INTERPOLATION) || \
    defined(TFX_FG_PASS_INPAINTING_PYRAMID) || defined(TFX_FG_PASS_INPAINTING)

#define FFX_FRAMEINTERPOLATION_BIND_CB_FRAMEINTERPOLATION 1
#define FFX_FRAMEINTERPOLATION_BIND_SRV_OPTICAL_FLOW_MOTION_VECTOR_FIELD_X 1
#define FFX_FRAMEINTERPOLATION_BIND_SRV_OPTICAL_FLOW_MOTION_VECTOR_FIELD_Y 1

cbuffer cbFI : register(b0)
{
    FfxInt32x2   renderSize;
    FfxInt32x2   displaySize;

    FfxFloat32x2 displaySizeRcp;
    FfxFloat32   cameraNear;
    FfxFloat32   cameraFar;

    FfxInt32x2   upscalerTargetSize;
    FfxInt32     Mode;
    FfxInt32     reset;

    FfxFloat32x4 fDeviceToViewDepth;

    FfxFloat32   deltaTime;
    FfxInt32     HUDLessAttachedFactor;
    FfxInt32x2   distortionFieldSize;

    FfxFloat32x2 opticalFlowScale;
    FfxInt32     opticalFlowBlockSize;
    FfxUInt32    dispatchFlags;

    FfxInt32x2   maxRenderSize;
    FfxInt32     opticalFlowHalfResMode;
    FfxInt32     NumInstances;

    FfxInt32x2   interpolationRectBase;
    FfxInt32x2   interpolationRectSize;

    FfxFloat32x2 tfxCameraMv;
    FfxUInt32    tfxCameraEnabled;
    FfxUInt32    backBufferTransferFunction;

    FfxFloat32x2 minMaxLuminance;
    FfxFloat32   fTanHalfFOV;
    FfxUInt32    tfxFrameIndexSinceLastReset;

    FfxFloat32x2 fJitter;
    FfxFloat32x2 fMotionVectorScale;

    FfxUInt32    tfxOutputSrgbEncode;
    FfxUInt32    tfxDepthEnabled;
    FfxUInt32    tfxDepthInverted;
    FfxUInt32    tfxHudEnabled;
};

cbuffer cbFI_HUD : register(b2)
{
    FfxUInt32  tfxHudCompEnabled;
    FfxUInt32  tfxHudNearest;
    FfxUInt32  tfxHudRectCount;
    FfxUInt32  tfxHudUseMaskTex;
    FfxInt32x4 tfxHudRects[8];
};

FfxFloat32x2 Jitter()                     { return fJitter; }
FfxFloat32x2 MotionVectorScale()          { return fMotionVectorScale; }
FfxInt32x2   InterpolationRectBase()      { return interpolationRectBase; }
FfxInt32x2   InterpolationRectSize()      { return interpolationRectSize; }
FfxInt32x2   RenderSize()                 { return renderSize; }
FfxInt32x2   DisplaySize()                { return displaySize; }
FfxBoolean   Reset()                      { return reset != 0; }
FfxFloat32x4 DeviceToViewSpaceTransformFactors(){ return fDeviceToViewDepth; }
FfxInt32x2   GetOpticalFlowSize()               { return max(FfxInt32x2(1, 1), (displaySize + opticalFlowBlockSize - 1) / opticalFlowBlockSize); }
FfxInt32x2   GetOpticalFlowSize2()              { return GetOpticalFlowSize(); }
FfxFloat32x2 GetOpticalFlowScale()              { return opticalFlowScale; }
FfxInt32     GetOpticalFlowBlockSize()          { return opticalFlowBlockSize; }
FfxInt32     GetHUDLessAttachedFactor()         { return 0; }
FfxInt32x2   GetDistortionFieldSize()           { return distortionFieldSize; }
FfxUInt32    GetDispatchFlags()                 { return dispatchFlags; }
FfxInt32x2   GetMaxRenderSize()                 { return maxRenderSize; }
FfxFloat32x3 GetDebugBarColor()                 { return FfxFloat32x3(0.0, 0.0, 0.0); }
FfxFloat32   TanHalfFoV()                       { return fTanHalfFOV; }
FfxUInt32    BackBufferTransferFunction()       { return backBufferTransferFunction; }
FfxFloat32   MinLuminance()                     { return minMaxLuminance[0]; }
FfxFloat32   MaxLuminance()                     { return minMaxLuminance[1]; }
FfxUInt32    FrameIndexSinceLastReset()         { return tfxFrameIndexSinceLastReset; }

SamplerState s_LinearClamp : register(s0);

Texture2D<FfxFloat32x4> r_previous_interpolation_source : register(t0);
Texture2D<FfxFloat32x4> r_current_interpolation_source  : register(t1);
Texture2D<FfxUInt32>    r_optical_flow                  : register(t2);
Texture2D<FfxUInt32>    r_optical_flow_motion_vector_field_x : register(t3);
Texture2D<FfxUInt32>    r_optical_flow_motion_vector_field_y : register(t4);
Texture2D<FfxFloat32x4> r_output                        : register(t5);
Texture2D<FfxFloat32x4> r_inpainting_pyramid            : register(t6);
Texture2D<FfxUInt32>    r_optical_flow_scd              : register(t7);
Texture2D<FfxFloat32>   r_previous_depth                : register(t8);
Texture2D<FfxFloat32>   r_current_depth                 : register(t9);
Texture2D<FfxFloat32x4> r_hud_mask                      : register(t10);

FfxFloat32x3 LoadPreviousBackbuffer(FfxInt32x2 iPxPos)
{
    FfxInt32x2 c = clamp(iPxPos, FfxInt32x2(0, 0), displaySize - FfxInt32x2(1, 1));
    return r_previous_interpolation_source[c].rgb;
}
FfxFloat32x3 SamplePreviousBackbuffer(FfxFloat32x2 fUv)
{
    return r_previous_interpolation_source.SampleLevel(s_LinearClamp, saturate(fUv), 0).rgb;
}
FfxFloat32x3 LoadCurrentBackbuffer(FfxInt32x2 iPxPos)
{
    FfxInt32x2 c = clamp(iPxPos, FfxInt32x2(0, 0), displaySize - FfxInt32x2(1, 1));
    return r_current_interpolation_source[c].rgb;
}
FfxFloat32x3 SampleCurrentBackbuffer(FfxFloat32x2 fUv)
{
    return r_current_interpolation_source.SampleLevel(s_LinearClamp, saturate(fUv), 0).rgb;
}

FfxFloat32x2 LoadOpticalFlow(FfxInt32x2 iPxPos)
{
    FfxInt32x2 ofSz = GetOpticalFlowSize();
    FfxInt32x2 c = clamp(iPxPos, FfxInt32x2(0, 0), ofSz - FfxInt32x2(1, 1));
    FfxUInt32 p = r_optical_flow[c];
    FfxInt32x2 mv = FfxInt32x2(FfxInt32(p << 16u) >> 16, FfxInt32(p) >> 16);
    return FfxFloat32x2(mv) * GetOpticalFlowScale();
}
FfxFloat32 LoadOpticalFlowConfidence(FfxInt32x2 iPxPos) { return 1.0f; }

FfxUInt32x2 LoadOpticalFlowFieldMv(FfxInt32x2 iPxSample)
{
    return FfxUInt32x2(r_optical_flow_motion_vector_field_x[iPxSample],
                       r_optical_flow_motion_vector_field_y[iPxSample]);
}
FfxFloat32x4 LoadFrameInterpolationOutput(FfxInt32x2 iPxInput)
{
    FfxInt32x2 c = clamp(iPxInput, FfxInt32x2(0, 0), displaySize - FfxInt32x2(1, 1));
    return r_output[c];
}
FfxFloat32x4 LoadInpaintingPyramid(FfxInt32 mipLevel, FfxUInt32x2 iPxInput)
{
    return r_inpainting_pyramid.mips[mipLevel][iPxInput];
}
FfxBoolean HasSceneChanged()
{
    return (reset != 0) || ((r_optical_flow_scd[FfxInt32x2(1, 0)] & 1u) != 0u);
}
FfxFloat32x4 LoadPresentBackbuffer(FfxInt32x2 iPxInput) { return r_current_interpolation_source[iPxInput]; }

// Unused Phase 2 stubs to satisfy common header references cleanly.
FfxFloat32x4 ComputeMvInpaintingLevel(FfxFloat32x2 fUv, const FfxInt32 iMipLevel, const FfxInt32x2 iTexSize)
{
    return FfxFloat32x4(0, 0, 0, 0);
}

#include "frameinterpolation/ffx_frameinterpolation_common.h"

#if defined(TFX_FG_PASS_OF_VECTOR_FIELD)
RWTexture2D<FfxUInt32> rw_optical_flow_motion_vector_field_x : register(u0);
RWTexture2D<FfxUInt32> rw_optical_flow_motion_vector_field_y : register(u1);

void UpdateOpticalflowMotionVectorField(FfxInt32x2 iPxPos, FfxUInt32x2 packedVector)
{
    InterlockedMax(rw_optical_flow_motion_vector_field_x[iPxPos], packedVector.x);
    InterlockedMax(rw_optical_flow_motion_vector_field_y[iPxPos], packedVector.y);
}

#include "frameinterpolation/ffx_frameinterpolation_optical_flow_vector_field.h"

[numthreads(8, 8, 1)]
void CS(FfxInt32x2 iPxPos : SV_DispatchThreadID)
{
    FfxInt32x2 ofSz = GetOpticalFlowSize();
    if (iPxPos.x < ofSz.x && iPxPos.y < ofSz.y)
        computeOpticalFlowVectorField(iPxPos);
}
#endif // TFX_FG_PASS_OF_VECTOR_FIELD

#if defined(TFX_FG_PASS_FRAME_INTERPOLATION)
RWTexture2D<FfxFloat32x4> rw_output : register(u0);

FfxFloat32x3 TfxSampleBilinearColor(FfxBoolean isCurrent, FfxFloat32x2 fUv, FfxFloat32x2 fMv, FfxInt32x2 texSize, out FfxFloat32 outWeight)
{
    FfxFloat32x2 fReprojectedUv = fUv + fMv;
    BilinearSamplingData bilinearInfo = GetBilinearSamplingData(fReprojectedUv, texSize);
    FfxFloat32x3 fColor = FfxFloat32x3(0.0, 0.0, 0.0);
    FfxFloat32 fWeightSum = 0.0f;
    for (FfxInt32 i = 0; i < 4; ++i)
    {
        FfxInt32x2 p = bilinearInfo.iBasePos + bilinearInfo.iOffsets[i];
        if (IsInRect(p, interpolationRectBase, interpolationRectSize))
        {
            FfxFloat32 w = bilinearInfo.fWeights[i];
            fColor += (isCurrent ? LoadCurrentBackbuffer(p) : LoadPreviousBackbuffer(p)) * w;
            fWeightSum += w;
        }
    }
    outWeight = fWeightSum;
    return (fWeightSum > 0.0f) ? (fColor / fWeightSum) : FfxFloat32x3(0.0, 0.0, 0.0);
}

FfxFloat32 TfxDepthToCloseness(FfxFloat32 d)
{
    return (tfxDepthInverted != 0u) ? saturate(d) : saturate(1.0f - d);
}

FfxFloat32 TfxLoadDepthCloseness(FfxBoolean isCurrent, FfxFloat32x2 fUv)
{
    FfxUInt32 dw = 0u, dh = 0u;
    if (isCurrent) r_current_depth.GetDimensions(dw, dh);
    else           r_previous_depth.GetDimensions(dw, dh);
    if (dw == 0u || dh == 0u) return 0.0f;
    FfxInt32x2 maxPx = FfxInt32x2(FfxInt32(dw) - 1, FfxInt32(dh) - 1);
    FfxInt32x2 px = clamp(FfxInt32x2(floor(saturate(fUv) * FfxFloat32x2(dw, dh))), FfxInt32x2(0, 0), maxPx);
    FfxFloat32 d = isCurrent ? r_current_depth[px] : r_previous_depth[px];
    return TfxDepthToCloseness(d);
}

[numthreads(8, 8, 1)]
void CS(FfxInt32x2 iPxPos : SV_DispatchThreadID)
{
    if (!IsInRect(iPxPos, interpolationRectBase, interpolationRectSize))
        return;

    if (HasSceneChanged() || tfxFrameIndexSinceLastReset == 0)
    {
        rw_output[iPxPos] = FfxFloat32x4(LoadCurrentBackbuffer(iPxPos), 0.0f);
        return;
    }

    const FfxFloat32x2 fUv = (FfxFloat32x2(iPxPos) + 0.5f) / FfxFloat32x2(displaySize);
    VectorFieldEntry ofMv;
    SampleOpticalFlowMotionVectorField(fUv, ofMv);

    FfxFloat32 wPrev = 0.0f, wCurr = 0.0f;
    FfxFloat32x3 prevOf = TfxSampleBilinearColor(false, fUv, +ofMv.fMotionVector, displaySize, wPrev);
    FfxFloat32x3 currOf = TfxSampleBilinearColor(true,  fUv, -ofMv.fMotionVector, displaySize, wCurr);

    FfxFloat32 ofT = 0.5f;
    if (wPrev > 0.0f && wCurr > 0.0f)      ofT = 0.5f;
    else if (wPrev > 0.0f)                 ofT = 0.0f;
    else                                   ofT = 1.0f;

    FfxFloat32x3 fColor = lerp(prevOf, currOf, ofT);

    // Phase 2 Dispatch B camera motion compensation: when a reliable dominant
    // global camera pan is active, fill un-splatted gaps/borders, refine
    // block-quantized MVs, and reject periodic OF outliers using photometric
    // agreement while preserving independently moving local objects.
    FfxFloat32x2 activeMv = ofMv.fMotionVector;
    FfxBoolean usedCamera = false;
    if (tfxCameraEnabled != 0u)
    {
        const FfxFloat32x2 camHalf = tfxCameraMv * 0.5f;
        FfxFloat32 wPrevCam = 0.0f, wCurrCam = 0.0f;
        FfxFloat32x3 prevCam = TfxSampleBilinearColor(false, fUv, +camHalf, displaySize, wPrevCam);
        FfxFloat32x3 currCam = TfxSampleBilinearColor(true,  fUv, -camHalf, displaySize, wCurrCam);
        const FfxFloat32 errCam = (wPrevCam > 0.0f && wCurrCam > 0.0f)
            ? max(abs(prevCam.r - currCam.r), max(abs(prevCam.g - currCam.g), abs(prevCam.b - currCam.b)))
            : 0.0f;

        FfxBoolean pickCam = false;
        if (!ofMv.bValid)
        {
            if (wPrevCam <= 0.0f || wCurrCam <= 0.0f)
            {
                pickCam = true;
            }
            else
            {
                FfxFloat32x3 prevRaw = LoadPreviousBackbuffer(iPxPos);
                FfxFloat32x3 currRaw = LoadCurrentBackbuffer(iPxPos);
                FfxFloat32 errZero = max(abs(prevRaw.r - currRaw.r), max(abs(prevRaw.g - currRaw.g), abs(prevRaw.b - currRaw.b)));
                if (errCam <= errZero + 0.03f || errZero > 0.02f)
                {
                    pickCam = true;
                }
            }
        }
        else
        {
            const FfxFloat32 mvDeltaPx = length((ofMv.fMotionVector - camHalf) * FfxFloat32x2(displaySize));
            if (mvDeltaPx <= 1.5f)
            {
                pickCam = true;
            }
            else if (wPrevCam > 0.0f && wCurrCam > 0.0f)
            {
                if (wPrev > 0.0f && wCurr > 0.0f)
                {
                    const FfxFloat32 errOf = max(abs(prevOf.r - currOf.r), max(abs(prevOf.g - currOf.g), abs(prevOf.b - currOf.b)));
                    if (errCam + 0.02f < errOf)
                    {
                        pickCam = true;
                    }
                }
                else if (errCam < 0.10f)
                {
                    pickCam = true;
                }
            }
            else
            {
                const FfxFloat32 errOf = (wPrev > 0.0f && wCurr > 0.0f)
                    ? max(abs(prevOf.r - currOf.r), max(abs(prevOf.g - currOf.g), abs(prevOf.b - currOf.b)))
                    : 1.0f;
                if (errOf > 0.06f)
                {
                    pickCam = true;
                }
            }
        }

        if (pickCam)
        {
            usedCamera = true;
            activeMv = camHalf;
            prevOf = prevCam;
            currOf = currCam;
            wPrev = wPrevCam;
            wCurr = wCurrCam;
            if (wPrev >= 0.5f && wCurr >= 0.5f)      ofT = 0.5f;
            else if (wPrev >= wCurr && wPrev > 0.0f) ofT = 0.0f;
            else                                     ofT = 1.0f;
            fColor = lerp(prevOf, currOf, ofT);
        }
    }

    // Phase 2 depth-assisted disocclusion: when depth is available and the two
    // reprojected samples disagree across a foreground/background boundary, pick
    // the farther (exposed background) sample directly instead of ghosting or blurring.
    FfxFloat32 fInpaint = 0.0f;
    FfxBoolean depthResolved = false;
    if (tfxDepthEnabled != 0u && wPrev > 0.0f && wCurr > 0.0f)
    {
        FfxFloat32 cPrev = TfxLoadDepthCloseness(false, fUv + activeMv);
        FfxFloat32 cCurr = TfxLoadDepthCloseness(true,  fUv - activeMv);
        FfxFloat32 cPrevHere = TfxLoadDepthCloseness(false, fUv);
        FfxFloat32 cCurrHere = TfxLoadDepthCloseness(true,  fUv);
        FfxFloat32 depthDiff = cPrev - cCurr;
        FfxFloat32 relSep = abs(depthDiff) / max(max(cPrev, cCurr), 0.02f);
        FfxFloat32 hereDiff = cPrevHere - cCurrHere;
        FfxFloat32 maxHere = max(cPrevHere, cCurrHere);
        FfxFloat32 relSepHere = abs(hereDiff) / max(maxHere, 0.02f);
        FfxFloat32 relWarpDrop = (maxHere - min(cPrev, cCurr)) / max(maxHere, 0.02f);
        if (!usedCamera && relSepHere > 0.15f && relWarpDrop > 0.15f)
        {
            // Pixel sits in a foreground/background transition across prev/curr and the
            // warped taps did not keep both samples on the foreground. Optical flow across
            // an occlusion edge is leaked or mismatched, so select the unwarped
            // exposed-background frame directly at iPxPos.
            fColor = (hereDiff > 0.0f) ? LoadCurrentBackbuffer(iPxPos) : LoadPreviousBackbuffer(iPxPos);
            depthResolved = true;
        }
        else if (relSep > 0.15f)
        {
            if (depthDiff > 0.0f)
            {
                fColor = (!usedCamera && cCurrHere + 0.05f < cCurr) ? LoadCurrentBackbuffer(iPxPos) : currOf;
            }
            else
            {
                fColor = (!usedCamera && cPrevHere + 0.05f < cPrev) ? LoadPreviousBackbuffer(iPxPos) : prevOf;
            }
            depthResolved = true;
        }
    }

    // Flow-only disocclusion / consistency guard for game content:
    // If no moving splat claimed this pixel (!ofMv.bValid) yet prev != curr strongly,
    // a moving sprite uncovered background or occluded new foreground. Mark weight for
    // the spatial inpainting pyramid while reducing semi-transparent ghosting.
    if (!depthResolved)
    {
        if (!usedCamera && !ofMv.bValid)
        {
            FfxFloat32x3 prevRaw = LoadPreviousBackbuffer(iPxPos);
            FfxFloat32x3 currRaw = LoadCurrentBackbuffer(iPxPos);
            FfxFloat32 colorDiff = max(abs(prevRaw.r - currRaw.r), max(abs(prevRaw.g - currRaw.g), abs(prevRaw.b - currRaw.b)));
            if (colorDiff > 0.12f)
            {
                fInpaint = saturate((colorDiff - 0.12f) * 3.0f);
            }
        }
        else if (usedCamera && wPrev > 0.0f && wCurr > 0.0f)
        {
            FfxFloat32 colorDiffCam = max(abs(prevOf.r - currOf.r), max(abs(prevOf.g - currOf.g), abs(prevOf.b - currOf.b)));
            if (colorDiffCam > 0.18f)
            {
                fInpaint = saturate((colorDiffCam - 0.18f) * 3.0f);
            }
        }
    }

    rw_output[iPxPos] = FfxFloat32x4(fColor, fInpaint);
}
#endif // TFX_FG_PASS_FRAME_INTERPOLATION

#if defined(TFX_FG_PASS_INPAINTING_PYRAMID)
cbuffer cbInpaintingPyramid : register(b1)
{
    FfxUInt32   mips;
    FfxUInt32   numWorkGroups;
    FfxUInt32x2 workGroupOffset;
};

FfxUInt32   NumMips()         { return min(mips, 6u); }
FfxUInt32   NumWorkGroups()   { return numWorkGroups; }
FfxUInt32x2 WorkGroupOffset() { return workGroupOffset; }

RWTexture2D<FfxFloat32x4> rw_inpainting_pyramid0 : register(u0);
RWTexture2D<FfxFloat32x4> rw_inpainting_pyramid1 : register(u1);
RWTexture2D<FfxFloat32x4> rw_inpainting_pyramid2 : register(u2);
RWTexture2D<FfxFloat32x4> rw_inpainting_pyramid3 : register(u3);
RWTexture2D<FfxFloat32x4> rw_inpainting_pyramid4 : register(u4);
RWTexture2D<FfxFloat32x4> rw_inpainting_pyramid5 : register(u5);

groupshared FfxFloat32 spdIntermediateR[16][16];
groupshared FfxFloat32 spdIntermediateG[16][16];
groupshared FfxFloat32 spdIntermediateB[16][16];
groupshared FfxFloat32 spdIntermediateA[16][16];

// Matches FidelityFX ffx_frameinterpolation_compute_inpainting_pyramid.h while keeping
// 6-mip LDS SPD and float2-compatible callbacks for SM5.0 D3DCompile / glslang.
FfxFloat32x4 SpdLoadSourceImage(FfxFloat32x2 tex, FfxUInt32 slice)
{
    FfxInt32x2 iTex = FfxInt32x2(tex);
    FfxFloat32x4 fColor = LoadFrameInterpolationOutput(iTex);
    fColor.w = ffxSaturate(1.0f - fColor.w);
    if (!IsInRect(iTex, InterpolationRectBase(), InterpolationRectSize()))
        fColor.w = 0.0f;
    return fColor;
}
FfxFloat32x4 SpdLoad(FfxInt32x2 tex, FfxUInt32 slice) { return FfxFloat32x4(0.0, 0.0, 0.0, 0.0); }
void SpdStore(FfxInt32x2 pix, FfxFloat32x4 v, FfxUInt32 index, FfxUInt32 slice)
{
    switch (index)
    {
    case 0: rw_inpainting_pyramid0[pix] = v; break;
    case 1: rw_inpainting_pyramid1[pix] = v; break;
    case 2: rw_inpainting_pyramid2[pix] = v; break;
    case 3: rw_inpainting_pyramid3[pix] = v; break;
    case 4: rw_inpainting_pyramid4[pix] = v; break;
    case 5: rw_inpainting_pyramid5[pix] = v; break;
    }
}
void SpdIncreaseAtomicCounter(FfxUInt32 slice) {}
FfxUInt32 SpdGetAtomicCounter() { return 0; }
void SpdResetAtomicCounter(FfxUInt32 slice) {}
FfxFloat32x4 SpdLoadIntermediate(FfxUInt32 x, FfxUInt32 y)
{
    return FfxFloat32x4(spdIntermediateR[x][y], spdIntermediateG[x][y],
                        spdIntermediateB[x][y], spdIntermediateA[x][y]);
}
void SpdStoreIntermediate(FfxUInt32 x, FfxUInt32 y, FfxFloat32x4 v)
{
    spdIntermediateR[x][y] = v.x;
    spdIntermediateG[x][y] = v.y;
    spdIntermediateB[x][y] = v.z;
    spdIntermediateA[x][y] = v.w;
}
FfxFloat32x4 SpdReduce4(FfxFloat32x4 v0, FfxFloat32x4 v1, FfxFloat32x4 v2, FfxFloat32x4 v3)
{
    FfxFloat32 sum = v0.w + v1.w + v2.w + v3.w;
    if (sum == 0.0f) return FfxFloat32x4(0.0, 0.0, 0.0, 0.0);
    return (v0 * v0.w + v1 * v1.w + v2 * v2.w + v3 * v3.w) / sum;
}

#include "spd/ffx_spd.h"

[numthreads(256, 1, 1)]
void CS(FfxUInt32x3 iGroupId : SV_GroupID, FfxUInt32 iLocalIndex : SV_GroupIndex)
{
    SpdDownsample(iGroupId.xy + WorkGroupOffset(), iLocalIndex, NumMips(), NumWorkGroups(), iGroupId.z);
}
#endif // TFX_FG_PASS_INPAINTING_PYRAMID

#if defined(TFX_FG_PASS_INPAINTING)
RWTexture2D<FfxFloat32x4> rw_output : register(u0);

FfxFloat32 TfxSrgbEncodeChannel(FfxFloat32 v)
{
    FfxFloat32 c = saturate(v);
    return (c <= 0.0031308f) ? (c * 12.92f) : (1.055f * pow(c, 1.0f / 2.4f) - 0.055f);
}

FfxFloat32x3 TfxSrgbEncodeExact(FfxFloat32x3 rgb)
{
    return FfxFloat32x3(TfxSrgbEncodeChannel(rgb.r),
                        TfxSrgbEncodeChannel(rgb.g),
                        TfxSrgbEncodeChannel(rgb.b));
}

// SRV-backed adaptation of FidelityFX SDK ComputeInpainting (ffx_frameinterpolation_inpainting.h)
// limited to 6 populated mips and without RWTexture2D<float4> typed UAV load.
[numthreads(8, 8, 1)]
void CS(FfxInt32x2 iPxPos : SV_DispatchThreadID)
{
    if (!IsInRect(iPxPos, interpolationRectBase, interpolationRectSize))
        return;

    FfxFloat32x4 interpolated = LoadFrameInterpolationOutput(iPxPos);
    FfxFloat32x3 outRgb = interpolated.rgb;
    const FfxFloat32 wInpaint = interpolated.a;
    if (wInpaint > FFX_FRAMEINTERPOLATION_EPSILON)
    {
        FfxFloat32x2 fUv = (FfxFloat32x2(iPxPos) + 0.5f) / FfxFloat32x2(displaySize);
        FfxFloat32x4 acc = FfxFloat32x4(0.0, 0.0, 0.0, 0.0);
        FfxInt32x2 mipSz = displaySize;
        for (FfxInt32 iMip = 0; iMip < 6; ++iMip)
        {
            mipSz = max(FfxInt32x2(1, 1), mipSz / 2);
            BilinearSamplingData b = GetBilinearSamplingData(fUv, mipSz);
            FfxFloat32x4 mipCol = FfxFloat32x4(0, 0, 0, 0);
            for (FfxInt32 s = 0; s < 4; ++s)
            {
                FfxInt32x2 p = b.iBasePos + b.iOffsets[s];
                if (IsOnScreen(p, mipSz))
                {
                    FfxFloat32x4 smp = LoadInpaintingPyramid(iMip, p);
                    FfxFloat32 sw = b.fWeights[s] * FfxFloat32(smp.w > 0.0f);
                    mipCol += FfxFloat32x4(smp.rgb * sw, sw);
                }
            }
            if (mipCol.w > 0.0f)
            {
                FfxFloat32x3 normCol = mipCol.rgb / mipCol.w;
                FfxFloat32 mipWeight = pow(1.0f - FfxFloat32(iMip) / 6.0f, 3.0f) * mipCol.w;
                acc += FfxFloat32x4(normCol, 1.0f) * mipWeight;
            }
        }
        if (acc.w > FFX_FRAMEINTERPOLATION_EPSILON)
        {
            outRgb = lerp(outRgb, acc.rgb / acc.w, wInpaint * 0.5f);
        }
    }

    if (tfxOutputSrgbEncode != 0u)
    {
        outRgb = TfxSrgbEncodeExact(outRgb);
    }

    if (tfxHudCompEnabled != 0u)
    {
        FfxBoolean isHud = false;
        const FfxUInt32 rectCount = min(tfxHudRectCount, 8u);
        for (FfxUInt32 r = 0u; r < rectCount; ++r)
        {
            FfxInt32x4 rc = tfxHudRects[r];
            if (iPxPos.x >= rc.x && iPxPos.y >= rc.y &&
                iPxPos.x < (rc.x + rc.z) && iPxPos.y < (rc.y + rc.w))
            {
                isHud = true;
                break;
            }
        }
        FfxFloat32x3 nearestRgb = (tfxHudNearest != 0u)
            ? LoadPreviousBackbuffer(iPxPos)
            : LoadCurrentBackbuffer(iPxPos);
        if (tfxOutputSrgbEncode != 0u)
        {
            nearestRgb = TfxSrgbEncodeExact(nearestRgb);
        }
        if (!isHud && tfxHudUseMaskTex != 0u)
        {
            FfxFloat32x3 preHudRgb = r_hud_mask[iPxPos].rgb;
            if (tfxOutputSrgbEncode != 0u)
            {
                preHudRgb = TfxSrgbEncodeExact(preHudRgb);
            }
            if (any(abs(preHudRgb - nearestRgb) > (0.5f / 255.0f)))
            {
                isHud = true;
            }
        }
        if (isHud)
        {
            outRgb = nearestRgb;
        }
    }

    rw_output[iPxPos] = FfxFloat32x4(outRgb, 1.0f);
}
#endif // TFX_FG_PASS_INPAINTING
#endif // Frame Interpolation passes

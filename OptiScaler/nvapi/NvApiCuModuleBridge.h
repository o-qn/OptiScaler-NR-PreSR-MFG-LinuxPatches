#pragma once

#include "NvApiTypes.h"
#include "NvApiCuModulePolicy.h"

#include <cstdint>

namespace NvApiCuModuleBridge
{

// Exact ABI mirrors of NVIDIA NVAPI D3D12 CUDA-module & Cubin-V2 parameter structs
// so this bridge compiles regardless of the pinned external/nvapi header version.
struct Dim3
{
    NvU32 x;
    NvU32 y;
    NvU32 z;
};

struct CuKernelLaunchParams
{
    NVDX_ObjectHandle hFunction;
    Dim3 gridDim;
    Dim3 blockDim;
    NvU32 dynSharedMemBytes;
    const void* pParams;
    NvU32 paramSize;
};

struct CuKernelLaunchParamsEx
{
    NVDX_ObjectHandle hFunction;
    Dim3 gridDim;
    Dim3 blockDim;
    NvU32 dynSharedMemBytes;
    const void* pParams;
    NvU32 paramSize;
    void** kernelParams;
};

struct CreateCubinShaderParamsV2
{
    size_t structSizeIn;
    size_t structSizeOut;
    ID3D12Device* pDevice;
    const void* pCubin;
    NvU32 size;
    NvU32 blockX;
    NvU32 blockY;
    NvU32 blockZ;
    NvU32 dynSharedMemBytes;
    const char* pShaderName;
    NvU32 flags;
    NVDX_ObjectHandle hShader;
};

// Called from NvApiHooks::hkNvAPI_QueryInterface (both External FG and normal modes).
// Returns a bridge/wrapper function pointer if InterfaceId is handled on Linux/vkd3d-proton,
// or nullptr if the caller should proceed with normal NVAPI dispatch.
void* TryResolveInterface(unsigned int InterfaceId, PFN_NvApi_QueryInterface origQueryInterface);

// Linux External FG native Reflex FPS limiter (via NvAPI_D3D_SetSleepMode minimumIntervalUs).
// 0 disables the cap and restores the game's requested minimumIntervalUs.
void SetReflexBaseFpsLimit(float fps);
float GetReflexBaseFpsLimit();
bool IsReflexSleepHookActive();

// Linux Software Flip Metering (burst de-clumper) for External FG when SyncInterval == 0.
void SetSoftwareFlipPacerEnabled(bool enabled);
bool IsSoftwareFlipPacerEnabled();
void PacePresentIfNeeded(uint32_t syncInterval);
void GetSoftwareFlipPacerStats(uint64_t& outPacedFrames, uint64_t& outSeenPresents, uint32_t& outLastWaitUs);

} // namespace NvApiCuModuleBridge

#pragma once

#include <reflex2/types.h>

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D12CommandQueue;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
struct IDXGISwapChain;
struct NVSDK_NGX_Parameter;
class Config;
class IFeature_Dx11;

namespace sl
{
struct Constants;
struct ResourceTag;
} // namespace sl

namespace Reflex2Bridge
{

bool IsRuntimeAvailable();
void RefreshRuntimeAvailability();
bool IsD3D12Ready();
bool IsUsingDx11Bridge();
bool IsDx11BridgeFailed();
void SetStreamlineContext(bool slV2D3D12Seen, bool hooksAttached);
void SetFrameWarpEnabledHint(bool enabled);
void OnStreamlineConstants(const sl::Constants& values, uint32_t frameId);
void OnStreamlineTags(const sl::ResourceTag* tags, uint32_t numTags, uint32_t frameId = 0,
                      ID3D12GraphicsCommandList* cmdList = nullptr);
void OnStreamlineEvaluate(uint32_t featureId, uint32_t frameId, ID3D12GraphicsCommandList* cmdList);
void OnStreamlineMarker(uint32_t marker, uint32_t frameId);
void OnReflexMarker(uint32_t marker, uint32_t frameId);
void OnDx12UpscalerEvaluate(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* params,
                            ID3D12Resource* depth, ID3D12Resource* motionVectors, uint32_t depthState, uint32_t mvState,
                            uint32_t renderW, uint32_t renderH, uint32_t outputW, uint32_t outputH, bool depthInverted,
                            bool lowResMv, uint32_t frameId);
void OnDx11UpscalerEvaluate(ID3D11Device* dx11Device, ID3D11DeviceContext* dx11Ctx, NVSDK_NGX_Parameter* params,
                            IFeature_Dx11* feature, uint32_t frameId);
void OnRawMouseDelta(int32_t dx, int32_t dy);
void OnGameMouseRead();
uint64_t OnRawMouseArrived(int32_t dx, int32_t dy);
void OnRawMouseConsumed(uint64_t seq, int64_t leadTotalX = 0, int64_t leadTotalY = 0);
uint64_t CurrentRawMouseSeq();
void ComputeDrawAheadForGamePacket(int32_t rawDx, int32_t rawDy, int32_t& outAddDx, int32_t& outAddDy,
                                   int64_t& outLeadTotalX, int64_t& outLeadTotalY);
bool PollDrawAheadSettle(int32_t& outSettleDx, int32_t& outSettleDy, int64_t& outLeadTotalX, int64_t& outLeadTotalY);
void ResetDrawAheadLead();
void OnBeforePresent(IDXGISwapChain* pSwapChain, ID3D12CommandQueue* cq, uint32_t frameId);
void OnBeforePresentDx11(IDXGISwapChain* pSwapChain, ID3D11Device* dx11Device, uint32_t frameId);
void SetHostFrameGenActive(bool active);
void RetryInit();
const char* GetInputPathLabel(reflex2::WarpPauseReason pausedReason = reflex2::WarpPauseReason::None);
void RenderMenu(Config* config, float menuResScale);
reflex2::WarpStatus GetStatus();
void BeginNgxShutdown();
void EndNgxShutdown();
void Shutdown();

struct ScopedNgxShutdown
{
    ScopedNgxShutdown() { BeginNgxShutdown(); }
    ~ScopedNgxShutdown() { EndNgxShutdown(); }
    ScopedNgxShutdown(const ScopedNgxShutdown&) = delete;
    ScopedNgxShutdown& operator=(const ScopedNgxShutdown&) = delete;
};

struct ScopedDx11NgxShutdown
{
    bool active = false;
    ScopedDx11NgxShutdown()
    {
        if (IsUsingDx11Bridge())
        {
            active = true;
            BeginNgxShutdown();
        }
    }
    ~ScopedDx11NgxShutdown()
    {
        if (active)
            EndNgxShutdown();
    }
    ScopedDx11NgxShutdown(const ScopedDx11NgxShutdown&) = delete;
    ScopedDx11NgxShutdown& operator=(const ScopedDx11NgxShutdown&) = delete;
};

} // namespace Reflex2Bridge

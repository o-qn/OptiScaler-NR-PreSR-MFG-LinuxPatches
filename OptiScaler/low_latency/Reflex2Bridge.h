#pragma once

#include <reflex2/types.h>

#include <cstdint>

struct ID3D12CommandQueue;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
struct IDXGISwapChain;
struct NVSDK_NGX_Parameter;
class Config;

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
void OnRawMouseDelta(int32_t dx, int32_t dy);
uint64_t OnRawMouseArrived(int32_t dx, int32_t dy);
void OnRawMouseConsumed(uint64_t seq);
uint64_t CurrentRawMouseSeq();
void OnBeforePresent(IDXGISwapChain* pSwapChain, ID3D12CommandQueue* cq, uint32_t frameId);
void SetHostFrameGenActive(bool active);
void RetryInit();
void RenderMenu(Config* config, float menuResScale);
reflex2::WarpStatus GetStatus();
void Shutdown();

} // namespace Reflex2Bridge

#pragma once

#include <reflex2/types.h>

#include <cstdint>

struct ID3D12CommandQueue;
struct IDXGISwapChain;

namespace sl
{
struct Constants;
struct ResourceTag;
} // namespace sl

namespace Reflex2Bridge
{

void OnStreamlineConstants(const sl::Constants& values, uint32_t frameId);
void OnStreamlineTags(const sl::ResourceTag* tags, uint32_t numTags);
void OnBeforePresent(IDXGISwapChain* pSwapChain, ID3D12CommandQueue* cq, uint32_t frameId);
reflex2::WarpStatus GetStatus();
void Shutdown();

} // namespace Reflex2Bridge

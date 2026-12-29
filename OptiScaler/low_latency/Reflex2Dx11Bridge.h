#pragma once

#include <reflex2/types.h>

#include <functional>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D12CommandQueue;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
struct IDXGISwapChain;

namespace Reflex2Dx11Bridge
{

// Resolves/creates OptiScaler's shared DX12 device & queue for a DX11 game
// and ensures NGX D3D12 is initialized on it.
bool EnsureDx12(ID3D11Device* dx11Device, ID3D12Device*& outDx12Device, ID3D12CommandQueue*& outDx12Queue);

// Copies DX11 upscaler depth/MV into double-buffered NT-shared textures,
// waits on the previous DX12 completion fence per input slot, converts packed
// depth formats to R32_FLOAT via DepthTransfer_Dx11, and records/submits
// recordFn on a 4-slot DX12 command allocator ring.
bool CopyUpscalerInputsToDx12(
    ID3D11Device* dx11Device, ID3D11DeviceContext* dx11Ctx, ID3D11Texture2D* depthTex, ID3D11Texture2D* mvTex,
    reflex2::UpscalerFrameInputs& inOutInputs,
    const std::function<void(const reflex2::UpscalerFrameInputs&, ID3D12GraphicsCommandList*)>& recordFn);

// Runs a presentation-only DX11 -> DX12 -> DX11 round trip using
// swapChain->GetBuffer(0). Skips copy-back and DX11 stall when warpFn returns false.
bool RunPresentRoundTrip(IDXGISwapChain* swapChain, ID3D11Device* dx11Device,
                         const std::function<bool(ID3D12CommandQueue*, ID3D12Resource*)>& warpFn);

// Returns true after the DX11<->DX12 bridge hits a permanent failure or exhausts retries.
bool IsPermanentlyFailed();

// Clears permanent/transient failure state so the bridge can retry (e.g. on Retry or Off->On toggle).
void ResetFailureState();

// Drains outstanding GPU fences and releases (or detaches on timeout) all
// DX11<->DX12 interop resources.
void Shutdown();

} // namespace Reflex2Dx11Bridge

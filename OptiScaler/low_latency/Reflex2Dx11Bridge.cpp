#include <pch.h>

#include "Reflex2Dx11Bridge.h"

#include <Logger.h>
#include <State.h>
#include <Util.h>
#include <proxies/NVNGX_Proxy.h>
#include <shaders/depth_transfer/DT_Dx11.h>
#include <with_dx12/with_dx12.h>

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi.h>
#include <nvsdk_ngx.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>

namespace Reflex2Dx11Bridge
{

namespace
{

template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;

constexpr size_t kInputSlots = 2;
constexpr size_t kEvalCmdSlots = 4;
constexpr DWORD kFenceWaitTimeoutMs = 5000;
constexpr uint32_t kMaxRetries = 5;
constexpr ULONGLONG kRetryBaseDelayMs = 1000ull;
constexpr ULONGLONG kRetryMaxDelayMs = 16000ull;

enum class FailureScope : uint8_t
{
    None,
    Interop,
    Eval,
    Present,
};

struct SharedTexKey
{
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool convertedFromPacked = false;

    bool matches(UINT w, UINT h, DXGI_FORMAT f, bool packed) const
    {
        return width == w && height == h && format == f && convertedFromPacked == packed;
    }
};

struct InputSlot
{
    ComPtr<ID3D11Texture2D> sharedDepth11;
    ComPtr<ID3D12Resource> sharedDepth12;
    SharedTexKey depthKey {};
    std::unique_ptr<DepthTransfer_Dx11> depthTransfer;

    ComPtr<ID3D11Texture2D> sharedMv11;
    ComPtr<ID3D12Resource> sharedMv12;
    SharedTexKey mvKey {};

    UINT64 doneFenceValue = 0;
};

struct EvalCmdSlot
{
    ComPtr<ID3D12CommandAllocator> alloc;
    UINT64 fenceValue = 0;
};

struct BridgeState
{
    std::mutex mutex;
    bool permanentlyFailed = false;
    bool needsReset = false;
    uint32_t retryCount = 0;
    ULONGLONG nextRetryTickMs = 0;
    FailureScope lastFailureScope = FailureScope::None;

    ComPtr<ID3D11Device5> dx11Device;
    ComPtr<ID3D11DeviceContext4> dx11Context;
    ComPtr<ID3D12Device> dx12Device;
    ComPtr<ID3D12CommandQueue> dx12Queue;

    // Eval interop fences & rings
    ComPtr<ID3D11Fence> evalCopyFence11;
    ComPtr<ID3D12Fence> evalCopyFence12;
    UINT64 evalCopyFenceValue = 0;
    UINT64 evalCopySignaledValue = 0;

    ComPtr<ID3D11Fence> evalDoneFence11;
    ComPtr<ID3D12Fence> evalDoneFence12;
    UINT64 evalDoneFenceValue = 0;
    UINT64 evalDoneSignaledValue = 0;

    HANDLE evalFenceEvent = nullptr;
    ComPtr<ID3D12GraphicsCommandList> evalCmdList;
    std::array<EvalCmdSlot, kEvalCmdSlots> cmdSlots {};
    std::array<InputSlot, kInputSlots> inputSlots {};
    uint64_t evalSeq = 0;

    // Dedicated Present interop fence & backbuffer copy
    ComPtr<ID3D11Fence> presentFence11;
    ComPtr<ID3D12Fence> presentFence12;
    ComPtr<ID3D11Texture2D> sharedColor11;
    ComPtr<ID3D12Resource> sharedColor12;
    SharedTexKey colorKey {};
    UINT64 presentFenceValue = 0;
    UINT64 presentLastSignaledValue = 0;
    UINT64 presentCompletedRoundTrip = 0;
    HANDLE presentFenceEvent = nullptr;

    // One-time diagnostic flags
    bool loggedDeferredCtx = false;
    bool loggedUnsupportedColorFmt = false;
    bool loggedUnsupportedDepthDesc = false;
    bool loggedUnsupportedMvDesc = false;
    bool loggedInitOk = false;
};

BridgeState g_state;
std::atomic<bool> g_permanentlyFailed { false };

bool isSupportedSharedInputDesc(const D3D11_TEXTURE2D_DESC& desc)
{
    return desc.SampleDesc.Count == 1 && desc.MipLevels >= 1 && desc.ArraySize >= 1 &&
           desc.Usage == D3D11_USAGE_DEFAULT && desc.CPUAccessFlags == 0;
}

DXGI_FORMAT toSharedInputFormat(DXGI_FORMAT fmt, bool isDepth)
{
    if (!isDepth)
        return fmt;

    switch (fmt)
    {
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_TYPELESS;
    default:
        return fmt;
    }
}

void resetRetryStateLocked()
{
    g_state.permanentlyFailed = false;
    g_permanentlyFailed.store(false, std::memory_order_release);
    g_state.needsReset = false;
    g_state.retryCount = 0;
    g_state.nextRetryTickMs = 0;
    g_state.lastFailureScope = FailureScope::None;
}

void recordPermanentFailureLocked(const char* context)
{
    LOG_ERROR("Reflex2Dx11: {} (permanent failure until Retry/Shutdown)", context);
    g_state.permanentlyFailed = true;
    g_permanentlyFailed.store(true, std::memory_order_release);
    g_state.nextRetryTickMs = 0;
}

void recordTransientFailureLocked(const char* context, FailureScope scope, bool resetInterop)
{
    g_state.lastFailureScope = scope;
    if (resetInterop)
        g_state.needsReset = true;
    ++g_state.retryCount;
    if (g_state.retryCount >= kMaxRetries)
    {
        LOG_ERROR("Reflex2Dx11: {} failed ({}/{}); pausing retries until Retry/Shutdown", context, g_state.retryCount,
                  kMaxRetries);
        g_state.permanentlyFailed = true;
        g_permanentlyFailed.store(true, std::memory_order_release);
        g_state.nextRetryTickMs = 0;
        return;
    }
    const ULONGLONG delayMs = (std::min) (kRetryBaseDelayMs << (g_state.retryCount - 1), kRetryMaxDelayMs);
    g_state.nextRetryTickMs = GetTickCount64() + delayMs;
    LOG_WARN("Reflex2Dx11: {} failed ({}/{}); retrying in {} ms", context, g_state.retryCount, kMaxRetries, delayMs);
}

void noteScopeSuccessLocked(FailureScope scope)
{
    if (g_state.retryCount > 0 && g_state.lastFailureScope == scope)
        resetRetryStateLocked();
}

bool isPackedDepthFormat(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return true;
    default:
        return false;
    }
}

bool isSupportedBackbufferFormat(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return true;
    default:
        return false;
    }
}

bool waitFence12Locked(ID3D12Fence* fence, HANDLE event, UINT64 value)
{
    if (!fence || value == 0)
        return true;

    const UINT64 completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX)
    {
        LOG_ERROR("Reflex2Dx11: DX12 fence device removed while waiting for {}", value);
        return false;
    }
    if (completed >= value)
        return true;
    if (!event)
        return false;

    const HRESULT hr = fence->SetEventOnCompletion(value, event);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: ID3D12Fence::SetEventOnCompletion({}) failed: 0x{:08X}", value,
                  static_cast<uint32_t>(hr));
        return false;
    }

    const DWORD waitRes = WaitForSingleObject(event, kFenceWaitTimeoutMs);
    if (waitRes != WAIT_OBJECT_0)
    {
        LOG_ERROR("Reflex2Dx11: WaitForSingleObject on DX12 fence {} failed/timed out (res={})", value, waitRes);
        return false;
    }

    const UINT64 after = fence->GetCompletedValue();
    return after != UINT64_MAX && after >= value;
}

bool waitFence11Locked(ID3D11Fence* fence, HANDLE event, UINT64 value)
{
    if (!fence || value == 0)
        return true;

    const UINT64 completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX)
    {
        LOG_ERROR("Reflex2Dx11: DX11 fence device removed while waiting for {}", value);
        return false;
    }
    if (completed >= value)
        return true;
    if (!event)
        return false;

    const HRESULT hr = fence->SetEventOnCompletion(value, event);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: ID3D11Fence::SetEventOnCompletion({}) failed: 0x{:08X}", value,
                  static_cast<uint32_t>(hr));
        return false;
    }

    const DWORD waitRes = WaitForSingleObject(event, kFenceWaitTimeoutMs);
    if (waitRes != WAIT_OBJECT_0)
    {
        LOG_ERROR("Reflex2Dx11: WaitForSingleObject on DX11 fence {} failed/timed out (res={})", value, waitRes);
        return false;
    }

    const UINT64 after = fence->GetCompletedValue();
    return after != UINT64_MAX && after >= value;
}

bool createSharedFencePair(ID3D11Device5* dev11, ID3D12Device* dev12, const char* label, ComPtr<ID3D11Fence>& outF11,
                           ComPtr<ID3D12Fence>& outF12)
{
    HRESULT hr = dev11->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&outF11));
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: CreateFence({}) failed: 0x{:08X}", label, static_cast<uint32_t>(hr));
        return false;
    }

    HANDLE handle = nullptr;
    hr = outF11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle);
    if (FAILED(hr) || !handle)
    {
        LOG_ERROR("Reflex2Dx11: fence CreateSharedHandle({}) failed: 0x{:08X}", label, static_cast<uint32_t>(hr));
        return false;
    }

    hr = dev12->OpenSharedHandle(handle, IID_PPV_ARGS(&outF12));
    CloseHandle(handle);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: fence OpenSharedHandle({}) failed: 0x{:08X}", label, static_cast<uint32_t>(hr));
        return false;
    }

    return true;
}

bool openDx12SharedTexture(ID3D11Texture2D* tex11, ID3D12Device* dev12, const char* label,
                           ComPtr<ID3D12Resource>& out12)
{
    ComPtr<IDXGIResource1> res1;
    HRESULT hr = tex11->QueryInterface(IID_PPV_ARGS(&res1));
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: QueryInterface(IDXGIResource1) for {} failed: 0x{:08X}", label,
                  static_cast<uint32_t>(hr));
        return false;
    }

    HANDLE handle = nullptr;
    hr = res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle);
    if (FAILED(hr) || !handle)
    {
        LOG_ERROR("Reflex2Dx11: texture CreateSharedHandle({}) failed: 0x{:08X}", label, static_cast<uint32_t>(hr));
        return false;
    }

    hr = dev12->OpenSharedHandle(handle, IID_PPV_ARGS(&out12));
    CloseHandle(handle);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: texture OpenSharedHandle({}) failed: 0x{:08X}", label, static_cast<uint32_t>(hr));
        return false;
    }

    return true;
}

void releaseOrDetachLocked(bool drained)
{
    auto releaseOrDetach = [drained](auto& ptr)
    {
        if (drained)
            ptr.Reset();
        else
            ptr.Detach();
    };

    for (auto& slot : g_state.inputSlots)
    {
        if (drained)
            slot.depthTransfer.reset();
        else
            (void) slot.depthTransfer.release();

        releaseOrDetach(slot.sharedDepth12);
        releaseOrDetach(slot.sharedDepth11);
        releaseOrDetach(slot.sharedMv12);
        releaseOrDetach(slot.sharedMv11);
        slot.depthKey = {};
        slot.mvKey = {};
        slot.doneFenceValue = 0;
    }

    for (auto& cmd : g_state.cmdSlots)
    {
        releaseOrDetach(cmd.alloc);
        cmd.fenceValue = 0;
    }

    releaseOrDetach(g_state.evalCmdList);
    releaseOrDetach(g_state.evalCopyFence12);
    releaseOrDetach(g_state.evalCopyFence11);
    releaseOrDetach(g_state.evalDoneFence12);
    releaseOrDetach(g_state.evalDoneFence11);

    releaseOrDetach(g_state.sharedColor12);
    releaseOrDetach(g_state.sharedColor11);
    releaseOrDetach(g_state.presentFence12);
    releaseOrDetach(g_state.presentFence11);
    g_state.colorKey = {};

    releaseOrDetach(g_state.dx11Context);
    releaseOrDetach(g_state.dx11Device);
    releaseOrDetach(g_state.dx12Queue);
    releaseOrDetach(g_state.dx12Device);

    if (g_state.evalFenceEvent)
    {
        if (drained)
            CloseHandle(g_state.evalFenceEvent);
        g_state.evalFenceEvent = nullptr;
    }
    if (g_state.presentFenceEvent)
    {
        if (drained)
            CloseHandle(g_state.presentFenceEvent);
        g_state.presentFenceEvent = nullptr;
    }

    g_state.evalCopyFenceValue = 0;
    g_state.evalCopySignaledValue = 0;
    g_state.evalDoneFenceValue = 0;
    g_state.evalDoneSignaledValue = 0;
    g_state.evalSeq = 0;
    g_state.presentFenceValue = 0;
    g_state.presentLastSignaledValue = 0;
    g_state.presentCompletedRoundTrip = 0;
    g_state.loggedInitOk = false;
}

void shutdownLocked()
{
    const bool evalCopyDrained =
        waitFence11Locked(g_state.evalCopyFence11.Get(), g_state.evalFenceEvent, g_state.evalCopySignaledValue);
    const bool evalDoneDrained =
        evalCopyDrained &&
        waitFence12Locked(g_state.evalDoneFence12.Get(), g_state.evalFenceEvent, g_state.evalDoneSignaledValue);
    const UINT64 presentWaitValue = (std::max) (g_state.presentCompletedRoundTrip, g_state.presentLastSignaledValue);
    const bool presentDrained =
        waitFence11Locked(g_state.presentFence11.Get(), g_state.presentFenceEvent, presentWaitValue);
    const bool drained = evalCopyDrained && evalDoneDrained && presentDrained;
    if (!drained)
    {
        LOG_WARN("Reflex2Dx11: GPU drain timed out during shutdown (evalCopy={}, evalDone={}, present={}); detaching "
                 "live refs",
                 evalCopyDrained, evalDoneDrained, presentDrained);
    }
    releaseOrDetachLocked(drained);
}

bool isBlockedLocked()
{
    if (g_state.permanentlyFailed)
        return true;
    if (g_state.nextRetryTickMs == 0)
        return false;
    if (GetTickCount64() < g_state.nextRetryTickMs)
        return true;
    if (g_state.needsReset)
    {
        shutdownLocked();
        g_state.needsReset = false;
    }
    g_state.nextRetryTickMs = 0;
    return false;
}

bool ensureInteropLocked(ID3D11Device* dx11Dev, ID3D12Device* dx12Dev, ID3D12CommandQueue* dx12Q)
{
    if (!dx11Dev || !dx12Dev || !dx12Q || isBlockedLocked())
        return false;

    ComPtr<ID3D11Device5> dev11;
    HRESULT hr = dx11Dev->QueryInterface(IID_PPV_ARGS(&dev11));
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: QueryInterface(ID3D11Device5) failed: 0x{:08X}", static_cast<uint32_t>(hr));
        recordPermanentFailureLocked("QueryInterface(ID3D11Device5)");
        return false;
    }

    if (g_state.dx11Device)
    {
        if (g_state.dx11Device.Get() == dev11.Get() && g_state.dx12Device.Get() == dx12Dev &&
            g_state.dx12Queue.Get() == dx12Q)
        {
            return true;
        }
        LOG_INFO("Reflex2Dx11: device/queue changed; rebuilding interop bridge");
        shutdownLocked();
    }

    ComPtr<ID3D12Device> queueDev;
    hr = dx12Q->GetDevice(IID_PPV_ARGS(&queueDev));
    if (FAILED(hr) || queueDev.Get() != dx12Dev)
    {
        LOG_ERROR("Reflex2Dx11: DX12 queue device mismatch (hr=0x{:08X})", static_cast<uint32_t>(hr));
        recordPermanentFailureLocked("DX12 queue device mismatch");
        return false;
    }

    ComPtr<ID3D11DeviceContext> immCtx;
    dx11Dev->GetImmediateContext(&immCtx);
    ComPtr<ID3D11DeviceContext4> ctx11;
    if (!immCtx || FAILED(hr = immCtx.As(&ctx11)))
    {
        LOG_ERROR("Reflex2Dx11: QueryInterface(ID3D11DeviceContext4) failed: 0x{:08X}", static_cast<uint32_t>(hr));
        recordPermanentFailureLocked("QueryInterface(ID3D11DeviceContext4)");
        return false;
    }

    g_state.dx11Device = dev11;
    g_state.dx11Context = ctx11;
    g_state.dx12Device = dx12Dev;
    g_state.dx12Queue = dx12Q;

    if (!createSharedFencePair(dev11.Get(), dx12Dev, "evalCopy", g_state.evalCopyFence11, g_state.evalCopyFence12) ||
        !createSharedFencePair(dev11.Get(), dx12Dev, "evalDone", g_state.evalDoneFence11, g_state.evalDoneFence12) ||
        !createSharedFencePair(dev11.Get(), dx12Dev, "present", g_state.presentFence11, g_state.presentFence12))
    {
        releaseOrDetachLocked(true);
        recordTransientFailureLocked("createSharedFencePair", FailureScope::Interop, false);
        return false;
    }

    g_state.evalFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_state.presentFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_state.evalFenceEvent || !g_state.presentFenceEvent)
    {
        LOG_ERROR("Reflex2Dx11: CreateEventW failed: {}", GetLastError());
        releaseOrDetachLocked(true);
        recordTransientFailureLocked("CreateEventW", FailureScope::Interop, false);
        return false;
    }

    for (size_t i = 0; i < kEvalCmdSlots; ++i)
    {
        hr = dx12Dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_state.cmdSlots[i].alloc));
        if (FAILED(hr))
        {
            LOG_ERROR("Reflex2Dx11: CreateCommandAllocator[{}] failed: 0x{:08X}", i, static_cast<uint32_t>(hr));
            releaseOrDetachLocked(true);
            recordTransientFailureLocked("CreateCommandAllocator", FailureScope::Interop, false);
            return false;
        }
    }

    hr = dx12Dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_state.cmdSlots[0].alloc.Get(), nullptr,
                                    IID_PPV_ARGS(&g_state.evalCmdList));
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: CreateCommandList failed: 0x{:08X}", static_cast<uint32_t>(hr));
        releaseOrDetachLocked(true);
        recordTransientFailureLocked("CreateCommandList", FailureScope::Interop, false);
        return false;
    }
    hr = g_state.evalCmdList->Close();
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: initial evalCmdList->Close failed: 0x{:08X}", static_cast<uint32_t>(hr));
        releaseOrDetachLocked(true);
        recordTransientFailureLocked("evalCmdList->Close", FailureScope::Interop, false);
        return false;
    }

    if (!g_state.loggedInitOk)
    {
        g_state.loggedInitOk = true;
        LOG_INFO("Reflex2Dx11: interop bridge initialized (inputSlots={}, evalCmdSlots={})", kInputSlots,
                 kEvalCmdSlots);
    }

    noteScopeSuccessLocked(FailureScope::Interop);
    return true;
}

bool ensureSharedInputTextureLocked(InputSlot& slot, ID3D11Texture2D* srcTex, const D3D11_TEXTURE2D_DESC& srcDesc,
                                    bool isDepth, bool packedDepth, ComPtr<ID3D11Texture2D>& out11,
                                    ComPtr<ID3D12Resource>& out12, SharedTexKey& key, const char* label)
{
    if (out11 && out12 && key.matches(srcDesc.Width, srcDesc.Height, srcDesc.Format, packedDepth))
        return true;

    // CPU-wait this slot only on creation/resize (never during steady state).
    if (!waitFence12Locked(g_state.evalDoneFence12.Get(), g_state.evalFenceEvent, slot.doneFenceValue))
    {
        recordTransientFailureLocked("evalDoneFence12 wait on input resize", FailureScope::Eval, true);
        return false;
    }

    out12.Reset();
    out11.Reset();
    key = {};

    if (packedDepth)
    {
        // Recreate DepthTransfer_Dx11 alongside the output texture so its cached
        // _currentOutResource pointer can never alias a recycled texture address.
        slot.depthTransfer = std::make_unique<DepthTransfer_Dx11>("Reflex2DT", g_state.dx11Device.Get());
        if (!slot.depthTransfer->IsInit())
        {
            LOG_ERROR("Reflex2Dx11: DepthTransfer_Dx11 init failed for {}", label);
            slot.depthTransfer.reset();
            recordTransientFailureLocked("DepthTransfer_Dx11 init", FailureScope::Eval, false);
            return false;
        }

        ID3D11Texture2D* rawTex = nullptr;
        if (!slot.depthTransfer->CreateBufferResource(g_state.dx11Device.Get(), srcTex, rawTex, true) || !rawTex)
        {
            LOG_ERROR("Reflex2Dx11: DepthTransfer_Dx11::CreateBufferResource failed for {}", label);
            slot.depthTransfer.reset();
            recordTransientFailureLocked("DepthTransfer_Dx11::CreateBufferResource", FailureScope::Eval, false);
            return false;
        }
        out11.Attach(rawTex);
    }
    else
    {
        D3D11_TEXTURE2D_DESC desc = srcDesc;
        desc.Format = toSharedInputFormat(srcDesc.Format, isDepth);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.CPUAccessFlags = 0;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        const HRESULT hr = g_state.dx11Device->CreateTexture2D(&desc, nullptr, &out11);
        if (FAILED(hr))
        {
            LOG_ERROR("Reflex2Dx11: CreateTexture2D({}) failed ({}x{}, srcFmt={}, sharedFmt={}): 0x{:08X}", label,
                      desc.Width, desc.Height, static_cast<uint32_t>(srcDesc.Format),
                      static_cast<uint32_t>(desc.Format), static_cast<uint32_t>(hr));
            recordTransientFailureLocked("CreateTexture2D(input)", FailureScope::Eval, false);
            return false;
        }
    }

    if (!openDx12SharedTexture(out11.Get(), g_state.dx12Device.Get(), label, out12))
    {
        out11.Reset();
        recordTransientFailureLocked("openDx12SharedTexture(input)", FailureScope::Eval, false);
        return false;
    }

    key.width = srcDesc.Width;
    key.height = srcDesc.Height;
    key.format = srcDesc.Format;
    key.convertedFromPacked = packedDepth;

    LOG_INFO("Reflex2Dx11: created shared {} texture ({}x{}, srcFmt={}, packed={})", label, srcDesc.Width,
             srcDesc.Height, static_cast<uint32_t>(srcDesc.Format), isDepth && packedDepth);
    return true;
}

bool ensureSharedColorTextureLocked(const D3D11_TEXTURE2D_DESC& srcDesc)
{
    if (g_state.sharedColor11 && g_state.sharedColor12 &&
        g_state.colorKey.matches(srcDesc.Width, srcDesc.Height, srcDesc.Format, false))
    {
        return true;
    }

    const UINT64 presentWaitValue = (std::max) (g_state.presentCompletedRoundTrip, g_state.presentLastSignaledValue);
    if (!waitFence11Locked(g_state.presentFence11.Get(), g_state.presentFenceEvent, presentWaitValue))
    {
        recordTransientFailureLocked("presentFence11 wait on color resize", FailureScope::Present, true);
        return false;
    }

    g_state.sharedColor12.Reset();
    g_state.sharedColor11.Reset();
    g_state.colorKey = {};

    D3D11_TEXTURE2D_DESC desc = srcDesc;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.CPUAccessFlags = 0;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    const HRESULT hr = g_state.dx11Device->CreateTexture2D(&desc, nullptr, &g_state.sharedColor11);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: CreateTexture2D(color) failed ({}x{}, fmt={}): 0x{:08X}", desc.Width, desc.Height,
                  static_cast<uint32_t>(desc.Format), static_cast<uint32_t>(hr));
        recordTransientFailureLocked("CreateTexture2D(color)", FailureScope::Present, false);
        return false;
    }

    if (!openDx12SharedTexture(g_state.sharedColor11.Get(), g_state.dx12Device.Get(), "color", g_state.sharedColor12))
    {
        g_state.sharedColor11.Reset();
        recordTransientFailureLocked("openDx12SharedTexture(color)", FailureScope::Present, false);
        return false;
    }

    g_state.colorKey.width = srcDesc.Width;
    g_state.colorKey.height = srcDesc.Height;
    g_state.colorKey.format = srcDesc.Format;
    g_state.colorKey.convertedFromPacked = false;

    LOG_INFO("Reflex2Dx11: created shared color texture ({}x{}, fmt={})", srcDesc.Width, srcDesc.Height,
             static_cast<uint32_t>(srcDesc.Format));
    return true;
}

} // namespace

bool EnsureDx12(ID3D11Device* dx11Device, ID3D12Device*& outDx12Device, ID3D12CommandQueue*& outDx12Queue)
{
    outDx12Device = nullptr;
    outDx12Queue = nullptr;

    if (!dx11Device)
        return false;

    std::scoped_lock lock(g_state.mutex);
    if (isBlockedLocked())
        return false;

    if (!WithDx12::IsInited() && !WithDx12::PrepareD3D12ForD3D11(dx11Device, D3D_FEATURE_LEVEL_11_0))
    {
        LOG_ERROR("Reflex2Dx11: WithDx12::PrepareD3D12ForD3D11 failed");
        recordTransientFailureLocked("WithDx12::PrepareD3D12ForD3D11", FailureScope::Interop, false);
        return false;
    }

    ID3D12Device* dx12Dev = WithDx12::GetD3D12Device();
    ID3D12CommandQueue* dx12Q = WithDx12::GetD3D12CommandQueue();
    if (!dx12Dev || !dx12Q)
        return false;

    NVNGXProxy::ResetDx12IfDeviceChanged(dx12Dev);
    if (!NVNGXProxy::IsDx12Inited())
    {
        LOG_INFO("Reflex2Dx11: bootstrapping OptiScaler NGX D3D12 session on shared device");
        NVNGXProxy::BootstrapDx12(dx12Dev);
    }

    if (!NVNGXProxy::IsDx12Inited())
        return false;

    outDx12Device = dx12Dev;
    outDx12Queue = dx12Q;
    return true;
}

bool CopyUpscalerInputsToDx12(
    ID3D11Device* dx11Device, ID3D11DeviceContext* dx11Ctx, ID3D11Texture2D* depthTex, ID3D11Texture2D* mvTex,
    reflex2::UpscalerFrameInputs& inOutInputs,
    const std::function<void(const reflex2::UpscalerFrameInputs&, ID3D12GraphicsCommandList*)>& recordFn)
{
    if (!dx11Device || !dx11Ctx || !depthTex || !recordFn)
        return false;

    std::scoped_lock lock(g_state.mutex);
    if (isBlockedLocked())
        return false;

    if (dx11Ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
    {
        if (!g_state.loggedDeferredCtx)
        {
            g_state.loggedDeferredCtx = true;
            LOG_WARN("Reflex2Dx11: upscaler evaluated on deferred D3D11 context; skipping Frame Warp capture");
        }
        return false;
    }

    if (!WithDx12::IsInited())
        return false;

    ID3D12Device* dx12Dev = WithDx12::GetD3D12Device();
    ID3D12CommandQueue* dx12Q = WithDx12::GetD3D12CommandQueue();
    if (!ensureInteropLocked(dx11Device, dx12Dev, dx12Q))
        return false;

    D3D11_TEXTURE2D_DESC depthDesc {};
    depthTex->GetDesc(&depthDesc);
    if (!isSupportedSharedInputDesc(depthDesc))
    {
        if (!g_state.loggedUnsupportedDepthDesc)
        {
            g_state.loggedUnsupportedDepthDesc = true;
            LOG_WARN(
                "Reflex2Dx11: unsupported depth desc (fmt={}, samples={}, mips={}, array={}, usage={}, cpu=0x{:X})",
                static_cast<uint32_t>(depthDesc.Format), depthDesc.SampleDesc.Count, depthDesc.MipLevels,
                depthDesc.ArraySize, static_cast<uint32_t>(depthDesc.Usage), depthDesc.CPUAccessFlags);
        }
        return false;
    }

    const bool packedDepth = isPackedDepthFormat(depthDesc.Format);
    InputSlot& inputSlot = g_state.inputSlots[g_state.evalSeq % kInputSlots];
    EvalCmdSlot& cmdSlot = g_state.cmdSlots[g_state.evalSeq % kEvalCmdSlots];

    if (!ensureSharedInputTextureLocked(inputSlot, depthTex, depthDesc, true, packedDepth, inputSlot.sharedDepth11,
                                        inputSlot.sharedDepth12, inputSlot.depthKey, "depth"))
    {
        return false;
    }

    D3D11_TEXTURE2D_DESC mvDesc {};
    bool useMv = false;
    if (mvTex)
    {
        mvTex->GetDesc(&mvDesc);
        if (isSupportedSharedInputDesc(mvDesc))
        {
            if (!ensureSharedInputTextureLocked(inputSlot, mvTex, mvDesc, false, false, inputSlot.sharedMv11,
                                                inputSlot.sharedMv12, inputSlot.mvKey, "mv"))
            {
                return false;
            }
            useMv = true;
        }
        else if (!g_state.loggedUnsupportedMvDesc)
        {
            g_state.loggedUnsupportedMvDesc = true;
            LOG_WARN("Reflex2Dx11: unsupported mv desc (fmt={}, samples={}, mips={}, array={}, usage={}, cpu=0x{:X})",
                     static_cast<uint32_t>(mvDesc.Format), mvDesc.SampleDesc.Count, mvDesc.MipLevels, mvDesc.ArraySize,
                     static_cast<uint32_t>(mvDesc.Usage), mvDesc.CPUAccessFlags);
        }
    }

    // Pure GPU-to-GPU wait so DX11 never overwrites this input slot while
    // DX12 is still copying from it into FrameWarpEngine's rings.
    if (inputSlot.doneFenceValue > 0)
    {
        const HRESULT waitHr = g_state.dx11Context->Wait(g_state.evalDoneFence11.Get(), inputSlot.doneFenceValue);
        if (FAILED(waitHr))
        {
            LOG_ERROR("Reflex2Dx11: dx11Context->Wait(evalDoneFence11, {}) failed: 0x{:08X}", inputSlot.doneFenceValue,
                      static_cast<uint32_t>(waitHr));
            recordTransientFailureLocked("dx11Context->Wait(evalDoneFence11)", FailureScope::Eval, true);
            return false;
        }
    }

    if (packedDepth)
    {
        // Unbind OM targets/DSV to avoid D3D11 DSV+SRV hazards if depth is still bound.
        ID3D11RenderTargetView* prevRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* prevDsv = nullptr;
        g_state.dx11Context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, &prevDsv);
        g_state.dx11Context->OMSetRenderTargets(0, nullptr, nullptr);

        const bool dtOk = inputSlot.depthTransfer->Dispatch(g_state.dx11Device.Get(), g_state.dx11Context.Get(),
                                                            depthTex, inputSlot.sharedDepth11.Get());

        g_state.dx11Context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, prevDsv);
        for (auto*& rtv : prevRtvs)
        {
            if (rtv)
                rtv->Release();
        }
        if (prevDsv)
            prevDsv->Release();

        if (!dtOk)
        {
            LOG_ERROR("Reflex2Dx11: DepthTransfer_Dx11::Dispatch failed");
            return false;
        }
    }
    else
    {
        g_state.dx11Context->CopySubresourceRegion(inputSlot.sharedDepth11.Get(), 0, 0, 0, 0, depthTex, 0, nullptr);
    }

    if (useMv)
        g_state.dx11Context->CopySubresourceRegion(inputSlot.sharedMv11.Get(), 0, 0, 0, 0, mvTex, 0, nullptr);

    const UINT64 copyReady = ++g_state.evalCopyFenceValue;
    HRESULT hr = g_state.dx11Context->Signal(g_state.evalCopyFence11.Get(), copyReady);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: dx11Context->Signal(evalCopyFence11, {}) failed: 0x{:08X}", copyReady,
                  static_cast<uint32_t>(hr));
        recordTransientFailureLocked("dx11Context->Signal(evalCopyFence11)", FailureScope::Eval, true);
        return false;
    }
    g_state.evalCopySignaledValue = copyReady;
    g_state.dx11Context->Flush();

    if (!waitFence12Locked(g_state.evalDoneFence12.Get(), g_state.evalFenceEvent, cmdSlot.fenceValue))
    {
        recordTransientFailureLocked("evalDoneFence12 wait on cmdSlot", FailureScope::Eval, true);
        return false;
    }

    hr = cmdSlot.alloc->Reset();
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: cmdSlot.alloc->Reset failed: 0x{:08X}", static_cast<uint32_t>(hr));
        recordTransientFailureLocked("cmdSlot.alloc->Reset", FailureScope::Eval, true);
        return false;
    }

    hr = g_state.evalCmdList->Reset(cmdSlot.alloc.Get(), nullptr);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: evalCmdList->Reset failed: 0x{:08X}", static_cast<uint32_t>(hr));
        recordTransientFailureLocked("evalCmdList->Reset", FailureScope::Eval, true);
        return false;
    }

    // State 0 relies on D3D12 implicit COMMON -> COPY_SOURCE -> COMMON promotion/decay.
    inOutInputs.depth = inputSlot.sharedDepth12.Get();
    inOutInputs.depthState = 0;
    inOutInputs.mv = useMv ? inputSlot.sharedMv12.Get() : nullptr;
    inOutInputs.mvState = 0;

    recordFn(inOutInputs, g_state.evalCmdList.Get());

    hr = g_state.evalCmdList->Close();
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: evalCmdList->Close failed: 0x{:08X}", static_cast<uint32_t>(hr));
        recordTransientFailureLocked("evalCmdList->Close", FailureScope::Eval, true);
        return false;
    }

    hr = g_state.dx12Queue->Wait(g_state.evalCopyFence12.Get(), copyReady);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: dx12Queue->Wait(evalCopyFence12, {}) failed: 0x{:08X}", copyReady,
                  static_cast<uint32_t>(hr));
        recordTransientFailureLocked("dx12Queue->Wait(evalCopyFence12)", FailureScope::Eval, true);
        return false;
    }

    ID3D12CommandList* lists[] = { g_state.evalCmdList.Get() };
    g_state.dx12Queue->ExecuteCommandLists(1, lists);

    const UINT64 doneVal = ++g_state.evalDoneFenceValue;
    hr = g_state.dx12Queue->Signal(g_state.evalDoneFence12.Get(), doneVal);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: dx12Queue->Signal(evalDoneFence12, {}) failed: 0x{:08X}", doneVal,
                  static_cast<uint32_t>(hr));
        recordTransientFailureLocked("dx12Queue->Signal(evalDoneFence12)", FailureScope::Eval, true);
        return false;
    }
    g_state.evalDoneSignaledValue = doneVal;

    inputSlot.doneFenceValue = doneVal;
    cmdSlot.fenceValue = doneVal;
    ++g_state.evalSeq;
    noteScopeSuccessLocked(FailureScope::Eval);
    return true;
}

bool RunPresentRoundTrip(IDXGISwapChain* swapChain, ID3D11Device* dx11Device,
                         const std::function<bool(ID3D12CommandQueue*, ID3D12Resource*)>& warpFn)
{
    if (!swapChain || !dx11Device || !warpFn)
        return false;

    std::scoped_lock lock(g_state.mutex);
    if (isBlockedLocked() || !WithDx12::IsInited())
        return false;

    ID3D12Device* dx12Dev = WithDx12::GetD3D12Device();
    ID3D12CommandQueue* dx12Q = WithDx12::GetD3D12CommandQueue();
    if (!ensureInteropLocked(dx11Device, dx12Dev, dx12Q))
        return false;

    // On DX11 swapchains (both blt and flip model), buffer 0 is always the active render target.
    ComPtr<ID3D11Texture2D> backbuffer11;
    HRESULT hr = swapChain->GetBuffer(0, IID_PPV_ARGS(&backbuffer11));
    if (FAILED(hr) || !backbuffer11)
    {
        LOG_ERROR("Reflex2Dx11: swapChain->GetBuffer(0) failed: 0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    D3D11_TEXTURE2D_DESC bbDesc {};
    backbuffer11->GetDesc(&bbDesc);
    if (bbDesc.SampleDesc.Count != 1 || bbDesc.ArraySize != 1 || bbDesc.MipLevels != 1 ||
        !isSupportedBackbufferFormat(bbDesc.Format))
    {
        if (!g_state.loggedUnsupportedColorFmt)
        {
            g_state.loggedUnsupportedColorFmt = true;
            LOG_WARN("Reflex2Dx11: unsupported backbuffer format/desc (fmt={}, samples={}, mips={}, array={})",
                     static_cast<uint32_t>(bbDesc.Format), bbDesc.SampleDesc.Count, bbDesc.MipLevels, bbDesc.ArraySize);
        }
        return false;
    }

    if (!ensureSharedColorTextureLocked(bbDesc))
        return false;

    g_state.dx11Context->CopyResource(g_state.sharedColor11.Get(), backbuffer11.Get());
    const UINT64 copyDone = ++g_state.presentFenceValue;
    hr = g_state.dx11Context->Signal(g_state.presentFence11.Get(), copyDone);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: dx11Context->Signal(presentFence11, {}) failed: 0x{:08X}", copyDone,
                  static_cast<uint32_t>(hr));
        recordTransientFailureLocked("dx11Context->Signal(presentFence11)", FailureScope::Present, true);
        return false;
    }
    g_state.presentLastSignaledValue = copyDone;
    g_state.dx11Context->Flush();

    hr = g_state.dx12Queue->Wait(g_state.presentFence12.Get(), copyDone);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: dx12Queue->Wait(presentFence12, {}) failed: 0x{:08X}", copyDone,
                  static_cast<uint32_t>(hr));
        recordTransientFailureLocked("dx12Queue->Wait(presentFence12)", FailureScope::Present, true);
        return false;
    }

    const bool warped = warpFn(g_state.dx12Queue.Get(), g_state.sharedColor12.Get());
    if (!warped)
    {
        // Always signal presentFence12 after the queued Wait so presentCompletedRoundTrip
        // tracks true DX12 completion (even if warpFn submitted partial GPU work before returning false).
        const UINT64 skipDone = ++g_state.presentFenceValue;
        hr = g_state.dx12Queue->Signal(g_state.presentFence12.Get(), skipDone);
        if (FAILED(hr))
        {
            LOG_ERROR("Reflex2Dx11: dx12Queue->Signal(presentFence12 skip, {}) failed: 0x{:08X}", skipDone,
                      static_cast<uint32_t>(hr));
            recordTransientFailureLocked("dx12Queue->Signal(presentFence12 skip)", FailureScope::Present, true);
            return false;
        }
        g_state.presentLastSignaledValue = skipDone;
        g_state.presentCompletedRoundTrip = skipDone;
        // GPU-side wait so the next frame's CopyResource cannot overwrite sharedColor11
        // before DX12 drains past the queued Wait (and any partial work from warpFn).
        hr = g_state.dx11Context->Wait(g_state.presentFence11.Get(), skipDone);
        if (FAILED(hr))
        {
            LOG_ERROR("Reflex2Dx11: dx11Context->Wait(presentFence11 skip, {}) failed: 0x{:08X}", skipDone,
                      static_cast<uint32_t>(hr));
            recordTransientFailureLocked("dx11Context->Wait(presentFence11 skip)", FailureScope::Present, true);
        }
        return false;
    }

    const UINT64 warpDone = ++g_state.presentFenceValue;
    hr = g_state.dx12Queue->Signal(g_state.presentFence12.Get(), warpDone);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: dx12Queue->Signal(presentFence12, {}) failed: 0x{:08X}", warpDone,
                  static_cast<uint32_t>(hr));
        recordTransientFailureLocked("dx12Queue->Signal(presentFence12)", FailureScope::Present, true);
        return false;
    }
    g_state.presentLastSignaledValue = warpDone;

    hr = g_state.dx11Context->Wait(g_state.presentFence11.Get(), warpDone);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: dx11Context->Wait(presentFence11, {}) failed: 0x{:08X}", warpDone,
                  static_cast<uint32_t>(hr));
        recordTransientFailureLocked("dx11Context->Wait(presentFence11)", FailureScope::Present, true);
        return false;
    }

    g_state.dx11Context->CopyResource(backbuffer11.Get(), g_state.sharedColor11.Get());

    const UINT64 roundTripDone = ++g_state.presentFenceValue;
    hr = g_state.dx11Context->Signal(g_state.presentFence11.Get(), roundTripDone);
    if (FAILED(hr))
    {
        LOG_ERROR("Reflex2Dx11: dx11Context->Signal(presentFence11 roundtrip, {}) failed: 0x{:08X}", roundTripDone,
                  static_cast<uint32_t>(hr));
        recordTransientFailureLocked("dx11Context->Signal(presentFence11 roundtrip)", FailureScope::Present, true);
        return false;
    }
    g_state.presentLastSignaledValue = roundTripDone;
    g_state.presentCompletedRoundTrip = roundTripDone;
    g_state.dx11Context->Flush();
    noteScopeSuccessLocked(FailureScope::Present);
    return true;
}

bool IsPermanentlyFailed() { return g_permanentlyFailed.load(std::memory_order_acquire); }

void ResetFailureState()
{
    std::scoped_lock lock(g_state.mutex);
    if (g_state.needsReset)
        shutdownLocked();
    resetRetryStateLocked();
}

void Shutdown()
{
    std::scoped_lock lock(g_state.mutex);
    shutdownLocked();
    resetRetryStateLocked();
    g_state.loggedDeferredCtx = false;
    g_state.loggedUnsupportedColorFmt = false;
    g_state.loggedUnsupportedDepthDesc = false;
    g_state.loggedUnsupportedMvDesc = false;
}

} // namespace Reflex2Dx11Bridge

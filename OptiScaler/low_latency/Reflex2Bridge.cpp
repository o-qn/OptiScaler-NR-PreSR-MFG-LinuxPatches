#include <pch.h>

#include "Reflex2Bridge.h"
#include "Reflex2Dx11Bridge.h"

#include <Config.h>
#include <Logger.h>
#include <State.h>
#include <Util.h>
#include <framegen/xefg/XeFGPacing.h>
#include <low_latency/Reflex2ExternalPolicy.h>
#include <menu/MenuLayout.h>
#include <menu/input/input_system.h>
#include <menu/menu_common.h>
#include <menu/menu_overlay_base.h>
#include <proxies/KernelBase_Proxy.h>
#include <proxies/NVNGX_Proxy.h>
#include <upscalers/IFeature_Dx11.h>
#include <with_dx12/with_dx12.h>

#include <d3d11.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_params.h>
#include <reflex2/framewarp_engine.h>
#include <reflex2/math.h>
#include <sl.h>

#include <dxgi1_4.h>
#include <imgui/imgui.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace Reflex2Bridge
{

namespace
{

std::mutex g_bridgeMutex;
reflex2::FrameWarpEngine& engine()
{
    // Deliberately leaked: never run ~FrameWarpEngine() during DLL_PROCESS_DETACH
    // when worker threads and _nvngx.dll may already be gone. Explicit Shutdown()
    // from ShutdownDx12() is the sole teardown path.
    static auto* instance = new reflex2::FrameWarpEngine();
    return *instance;
}
std::atomic<bool> g_ngxShuttingDown { false };
std::atomic<uint32_t> g_ngxShutdownDepth { 0 };
std::atomic<uint32_t> g_inFlightEngineCalls { 0 };
std::atomic<bool> g_engineInitialized { false };
std::atomic<bool> g_initAttempted { false };
std::atomic<bool> g_waitingForNgx { false };
std::atomic<ID3D12Device*> g_initializedDevice { nullptr };
constexpr uint32_t kMaxInitRetries = 5;
constexpr ULONGLONG kInitRetryBaseDelayMs = 1000ull;
constexpr ULONGLONG kInitRetryMaxDelayMs = 16000ull;
std::atomic<uint32_t> g_initRetryCount { 0 };
std::atomic<ULONGLONG> g_nextInitRetryTickMs { 0 };

class ScopedEngineCall
{
  public:
    ScopedEngineCall()
    {
        if (g_ngxShuttingDown.load(std::memory_order_acquire) || !g_engineInitialized.load(std::memory_order_acquire))
            return;

        // seq_cst Dekker handshake with Shutdown()/RetryInit()/re-init:
        // store(false) + load(inFlight) on teardown vs fetch_add(1) + load(flags) here.
        g_inFlightEngineCalls.fetch_add(1, std::memory_order_seq_cst);
        if (g_ngxShuttingDown.load(std::memory_order_seq_cst) || !g_engineInitialized.load(std::memory_order_seq_cst))
        {
            g_inFlightEngineCalls.fetch_sub(1, std::memory_order_release);
            return;
        }
        active_ = true;
    }

    ~ScopedEngineCall()
    {
        if (active_)
            g_inFlightEngineCalls.fetch_sub(1, std::memory_order_release);
    }

    explicit operator bool() const { return active_; }

    ScopedEngineCall(const ScopedEngineCall&) = delete;
    ScopedEngineCall& operator=(const ScopedEngineCall&) = delete;

  private:
    bool active_ = false;
};

void waitForInFlightEngineCallsLocked()
{
    uint32_t spins = 0;
    while (g_inFlightEngineCalls.load(std::memory_order_seq_cst) != 0)
    {
        if (++spins < 64)
            YieldProcessor();
        else if (spins < 256)
            std::this_thread::yield();
        else
            std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}

void resetInitRetryState()
{
    g_initRetryCount.store(0, std::memory_order_release);
    g_nextInitRetryTickMs.store(0, std::memory_order_release);
}

void recordInitFailureLocked(const char* context)
{
    const uint32_t attempt = g_initRetryCount.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (attempt >= kMaxInitRetries)
    {
        LOG_ERROR("Reflex2: {} failed ({}/{}); pausing automatic retries until manual Retry", context, attempt,
                  kMaxInitRetries);
        g_nextInitRetryTickMs.store(UINT64_MAX, std::memory_order_release);
        return;
    }
    const ULONGLONG delayMs = (std::min) (kInitRetryBaseDelayMs << (attempt - 1), kInitRetryMaxDelayMs);
    g_nextInitRetryTickMs.store(GetTickCount64() + delayMs, std::memory_order_release);
    LOG_WARN("Reflex2: {} failed ({}/{}); retrying in {} ms", context, attempt, kMaxInitRetries, delayMs);
}

bool canRetryInitNow()
{
    if (g_engineInitialized.load(std::memory_order_acquire))
        return false;
    const ULONGLONG nextTick = g_nextInitRetryTickMs.load(std::memory_order_acquire);
    return nextTick != UINT64_MAX && GetTickCount64() >= nextTick;
}
bool g_loggedWaitingForNgx = false;
bool g_loggedFirstWarp = false;
bool g_loggedFirstCamera = false;
bool g_loggedFovMismatch = false;
bool g_loggedFirstDepth = false;
bool g_loggedFirstHudless = false;
bool g_loggedFirstMouse = false;
bool g_loggedFirstSimStart = false;
bool g_loggedFirstSimEnd = false;
bool g_loggedFirstPresentStart = false;
bool g_loggedFirstUpscaler = false;
bool g_loggedFirstReflexMarker = false;
bool g_loggedXefgHintSeen = false;
bool g_loggedXefgHintMissing = false;
uint32_t g_xefgActiveFramesWithoutHint = 0u;
std::atomic<bool> g_sawUpscalerInputs { false };
std::atomic<bool> g_usingDx11Bridge { false };
std::atomic<int> g_frameWarpEnabledState { -1 }; // -1 = unchecked, 0 = off, 1 = on
std::atomic<bool> g_hostFgActive { false };
std::atomic<bool> g_slV2D3D12Seen { false };
std::atomic<bool> g_slHooksAttached { false };
std::atomic<uint64_t> g_lastStreamlineMarkerTickMs { 0 };
std::atomic<uint64_t> g_lastStreamlineTokenTickMs { 0 };
std::atomic<uint64_t> g_lastStreamlineCameraTickMs { 0 };
std::atomic<uint32_t> g_lastStreamlineFrameToken { 0 };
std::atomic<uint32_t> g_lastStreamlinePresentToken { 0 };
std::atomic<uint32_t> g_lastObservedPresentFrameId { 0 };
std::atomic<uint32_t> g_prevObservedPresentFrameId { 0 };
std::atomic<uint32_t> g_xefgBurstCurFrameId { 0 };
std::atomic<uint64_t> g_lastDirectInputTickMs { 0 };
std::atomic<uint64_t> g_lastDx11UpscalerCaptureTickMs { 0 };

bool areStreamlineHooksMissing(bool externalFg, bool slV2D3D12Seen, bool slHooksAttached, bool sawUpscalerInputs)
{
    if (!slV2D3D12Seen || slHooksAttached)
        return false;
    return externalFg || !sawUpscalerInputs;
}

void syncUpscalerFgActive()
{
    const auto& state = State::Instance();
    if (state.externalFrameGeneration)
        return;

    if (state.activeFgInput == FGInput::Upscaler && state.activeFgOutput != FGOutput::NoFG)
    {
        auto* fg = state.currentFG;
        const bool active = fg != nullptr && fg->IsActive() && !fg->IsPaused() && !fg->IsPassthrough();
        SetHostFrameGenActive(active);
    }
}

bool isFrameWarpEnabledFast()
{
    const int cached = g_frameWarpEnabledState.load(std::memory_order_acquire);
    if (cached >= 0)
        return cached == 1;
    const bool enabled = Config::Instance()->Reflex2FrameWarp.value_or_default();
    g_frameWarpEnabledState.store(enabled ? 1 : 0, std::memory_order_release);
    return enabled;
}
std::atomic<uint64_t> g_mouseEvents { 0 };
std::atomic<uint64_t> g_arrivedMouseEvents { 0 };
ULONGLONG g_lastStatsLogTickMs = 0;
float g_debugZoomOut = 0.0f;                 // Runtime-only debug FOV scale; always resets on restart.
std::atomic<int> g_runtimeAvailState { -1 }; // -1 = unchecked, 0 = missing, 1 = present
std::wstring g_cachedLatewarpDir;
bool g_loggedRuntimeAvailability = false;

PFN_D3D12_AllocateParameters g_ngxAllocateParams = nullptr;
PFN_D3D12_DestroyParameters g_ngxDestroyParams = nullptr;
PFN_D3D12_CreateFeature g_ngxCreateFeature = nullptr;
PFN_D3D12_EvaluateFeature g_ngxEvaluateFeature = nullptr;
PFN_D3D12_ReleaseFeature g_ngxReleaseFeature = nullptr;

bool loadNgxEntryPoints()
{
    if (!NVNGXProxy::IsDx12Inited())
        return false;

    HMODULE mod = NVNGXProxy::NVNGXModule();
    if (!mod)
    {
        LOG_ERROR("Reflex2: NVNGX module (_nvngx.dll) is not loaded");
        return false;
    }

    auto gp = KernelBaseProxy::GetProcAddress_();
    g_ngxAllocateParams = reinterpret_cast<PFN_D3D12_AllocateParameters>(gp(mod, "NVSDK_NGX_D3D12_AllocateParameters"));
    g_ngxDestroyParams = reinterpret_cast<PFN_D3D12_DestroyParameters>(gp(mod, "NVSDK_NGX_D3D12_DestroyParameters"));
    g_ngxCreateFeature = reinterpret_cast<PFN_D3D12_CreateFeature>(gp(mod, "NVSDK_NGX_D3D12_CreateFeature"));
    g_ngxEvaluateFeature = reinterpret_cast<PFN_D3D12_EvaluateFeature>(gp(mod, "NVSDK_NGX_D3D12_EvaluateFeature"));
    g_ngxReleaseFeature = reinterpret_cast<PFN_D3D12_ReleaseFeature>(gp(mod, "NVSDK_NGX_D3D12_ReleaseFeature"));

    if (!g_ngxAllocateParams || !g_ngxCreateFeature || !g_ngxEvaluateFeature || !g_ngxReleaseFeature)
    {
        LOG_ERROR("Reflex2: missing required NVSDK_NGX_D3D12_* exports on _nvngx.dll");
        return false;
    }
    return true;
}

uint32_t ngxInitCb(void*, ID3D12Device*, const wchar_t*, const wchar_t*)
{
    if (NVNGXProxy::IsDx12Inited())
    {
        LOG_INFO("Reflex2: reusing existing NGX D3D12 context");
        return static_cast<uint32_t>(NVSDK_NGX_Result_Success);
    }

    LOG_WARN("Reflex2: waiting for OptiScaler NGX D3D12 session (refusing to open a second session)");
    return static_cast<uint32_t>(NVSDK_NGX_Result_Fail);
}

uint32_t ngxAllocateParamsCb(void*, reflex2::LatewarpParams** outParams)
{
    if (!g_ngxAllocateParams)
        return static_cast<uint32_t>(NVSDK_NGX_Result_Fail);
    NVSDK_NGX_Parameter* p = nullptr;
    const NVSDK_NGX_Result res = g_ngxAllocateParams(&p);
    *outParams = reinterpret_cast<reflex2::LatewarpParams*>(p);
    return static_cast<uint32_t>(res);
}

uint32_t ngxDestroyParamsCb(void*, reflex2::LatewarpParams* params)
{
    if (!g_ngxDestroyParams || !params)
        return static_cast<uint32_t>(NVSDK_NGX_Result_Success);
    return static_cast<uint32_t>(g_ngxDestroyParams(reinterpret_cast<NVSDK_NGX_Parameter*>(params)));
}

uint32_t ngxCreateFeatureCb(void*, ID3D12GraphicsCommandList* cmdList, uint32_t featureId,
                            reflex2::LatewarpParams* params, reflex2::LatewarpHandle** outHandle)
{
    if (!g_ngxCreateFeature)
        return static_cast<uint32_t>(NVSDK_NGX_Result_Fail);
    NVSDK_NGX_Handle* h = nullptr;
    const NVSDK_NGX_Result res = g_ngxCreateFeature(cmdList, static_cast<NVSDK_NGX_Feature>(featureId),
                                                    reinterpret_cast<NVSDK_NGX_Parameter*>(params), &h);
    *outHandle = reinterpret_cast<reflex2::LatewarpHandle*>(h);
    LOG_INFO("Reflex2: CreateFeature(15) result: 0x{:08X}, handle: {:p}", static_cast<uint32_t>(res),
             static_cast<void*>(h));
    return static_cast<uint32_t>(res);
}

uint32_t ngxEvaluateFeatureCb(void*, ID3D12GraphicsCommandList* cmdList, reflex2::LatewarpHandle* handle,
                              reflex2::LatewarpParams* params)
{
    if (!g_ngxEvaluateFeature)
        return static_cast<uint32_t>(NVSDK_NGX_Result_Fail);
    return static_cast<uint32_t>(g_ngxEvaluateFeature(cmdList, reinterpret_cast<const NVSDK_NGX_Handle*>(handle),
                                                      reinterpret_cast<const NVSDK_NGX_Parameter*>(params), nullptr));
}

uint32_t ngxReleaseFeatureCb(void*, reflex2::LatewarpHandle* handle)
{
    if (!g_ngxReleaseFeature || !handle)
        return static_cast<uint32_t>(NVSDK_NGX_Result_Success);
    return static_cast<uint32_t>(g_ngxReleaseFeature(reinterpret_cast<NVSDK_NGX_Handle*>(handle)));
}

void ngxSetUIntCb(void*, reflex2::LatewarpParams* params, const char* key, uint32_t value)
{
    if (params)
        reinterpret_cast<NVSDK_NGX_Parameter*>(params)->Set(key, value);
}

void ngxSetFloatCb(void*, reflex2::LatewarpParams* params, const char* key, float value)
{
    if (params)
        reinterpret_cast<NVSDK_NGX_Parameter*>(params)->Set(key, value);
}

void ngxSetVoidPtrCb(void*, reflex2::LatewarpParams* params, const char* key, void* value)
{
    if (params)
        reinterpret_cast<NVSDK_NGX_Parameter*>(params)->Set(key, value);
}

void ngxSetResourceCb(void*, reflex2::LatewarpParams* params, const char* key, ID3D12Resource* resource)
{
    if (params)
        reinterpret_cast<NVSDK_NGX_Parameter*>(params)->Set(key, resource);
}

void reflex2LogCb(void*, reflex2::LogLevel level, const char* message)
{
    if (!message || !*message)
        return;
    switch (level)
    {
    case reflex2::LogLevel::Error:
        LOG_ERROR("Reflex2: {}", message);
        break;
    case reflex2::LogLevel::Warn:
        LOG_WARN("Reflex2: {}", message);
        break;
    default:
        LOG_INFO("Reflex2: {}", message);
        break;
    }
}

bool probeLatewarpDll(std::wstring& outDir)
{
    std::error_code ec;
    const auto exeDir = Util::ExePath().parent_path();
    if (std::filesystem::is_regular_file(exeDir / L"nvngx_latewarp.dll", ec))
    {
        outDir = exeDir.wstring();
        return true;
    }

    const auto dllDir = Util::DllPath().parent_path();
    if (std::filesystem::is_regular_file(dllDir / L"nvngx_latewarp.dll", ec))
    {
        outDir = dllDir.wstring();
        return true;
    }

    outDir.clear();
    return false;
}

std::wstring findLatewarpDir()
{
    if (!g_cachedLatewarpDir.empty())
        return g_cachedLatewarpDir;

    std::wstring dir;
    if (probeLatewarpDll(dir))
        return dir;

    return Util::ExePath().parent_path().wstring();
}

void syncConfigToEngine()
{
    const auto* cfg = Config::Instance();
    reflex2::WarpConfig wc {};
    wc.enabled = cfg->Reflex2FrameWarp.value_or_default() && !MenuOverlayBase::IsVisible();
    wc.useHudless = cfg->Reflex2UseHudless.value_or_default();
    wc.autoStaticHud = cfg->Reflex2AutoStaticHud.value_or_default();
    wc.thirdPersonCharMask = cfg->Reflex2ThirdPersonCharMask.value_or_default();
    wc.thirdPersonPivotMeters = cfg->Reflex2ThirdPersonPivotMeters.value_or_default();
    wc.latencyReduction = cfg->Reflex2LatencyReduction.value_or_default();
    wc.inputDelayMs = cfg->Reflex2InputDelayMs.value_or_default();
    wc.maxAngleDeg = cfg->Reflex2MaxAngleDeg.value_or_default();
    wc.fovScaledMaxAngle = cfg->Reflex2FovScaledMaxAngle.value_or_default();
    wc.gunMaskDistanceMeters = cfg->Reflex2GunMaskDistanceMeters.value_or_default();
    wc.edgeBlur = cfg->Reflex2EdgeBlur.value_or_default();
    wc.edgeBlurStrength = cfg->Reflex2EdgeBlurStrength.value_or_default();
    wc.mirrorEdgePadPx = static_cast<uint32_t>(std::clamp(cfg->Reflex2MirrorEdgePadPx.value_or_default(), 0, 128));
    wc.overscanZoomIn = cfg->Reflex2OverscanZoomIn.value_or_default();
    wc.drawAhead = std::clamp(cfg->Reflex2DrawAhead.value_or_default(), 0.0f, 1.5f);
    wc.drawAheadVertical = cfg->Reflex2DrawAheadVertical.value_or_default();
    wc.debugZoomOut = g_debugZoomOut;
    const int timingVal = cfg->Reflex2FgTimingMode.value_or_default();
    wc.fgTimingMode = (timingVal == 1)   ? reflex2::FgTimingMode::Original
                      : (timingVal == 2) ? reflex2::FgTimingMode::Spaced
                                         : reflex2::FgTimingMode::Auto;
    const int camSrcVal = cfg->Reflex2CameraSource.value_or_default();
    wc.cameraSource = (camSrcVal == 1)   ? reflex2::CameraSourceMode::Streamline
                      : (camSrcVal == 2) ? reflex2::CameraSourceMode::Universal
                                         : reflex2::CameraSourceMode::Auto;
    wc.manualFovDeg = cfg->Reflex2ManualFovDeg.value_or_default();
    wc.sensitivityYawDegPerCount = cfg->Reflex2ManualSensYaw.value_or_default();
    wc.sensitivityPitchDegPerCount = cfg->Reflex2ManualSensPitch.value_or_default();
    wc.invertY = cfg->Reflex2InvertY.value_or_default();
    wc.autoSensitivity = cfg->Reflex2AutoSensitivity.value_or_default();
    wc.skipWhenCameraStill = cfg->Reflex2SkipWhenCameraStill.value_or_default();
    wc.pauseOnVisibleCursor = cfg->Reflex2PauseOnVisibleCursor.value_or_default();
    engine().setConfig(wc);
}

bool isFiniteVec3(const sl::float3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

struct ScopedReflex2StatusWrap
{
    explicit ScopedReflex2StatusWrap(float menuScale)
    {
        ImGui::PushTextWrapPos(
            MenuLayout::StatusWrapPosX(ImGui::GetCursorPosX(), ImGui::GetContentRegionAvail().x, menuScale));
    }
    ~ScopedReflex2StatusWrap() { ImGui::PopTextWrapPos(); }
    ScopedReflex2StatusWrap(const ScopedReflex2StatusWrap&) = delete;
    ScopedReflex2StatusWrap& operator=(const ScopedReflex2StatusWrap&) = delete;
};

void Reflex2StatusTextWrapped(float menuScale, const char* fmt, ...)
{
    ScopedReflex2StatusWrap wrap { menuScale };
    va_list args;
    va_start(args, fmt);
    ImGui::TextV(fmt, args);
    va_end(args);
}

void Reflex2StatusTextDisabledWrapped(float menuScale, const char* fmt, ...)
{
    ScopedReflex2StatusWrap wrap { menuScale };
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    va_list args;
    va_start(args, fmt);
    ImGui::TextV(fmt, args);
    va_end(args);
    ImGui::PopStyleColor();
}

bool checkboxWrapped(const char* label, bool* value, float width, bool disabled = false)
{
    ImGui::PushID(label);
    ImGui::BeginGroup();
    const float right = ImGui::GetCursorPosX() + width;
    bool changed = ImGui::Checkbox("##toggle", value);
    ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
    ImGui::PushTextWrapPos(right);
    ImGui::TextUnformatted(label);
    ImGui::PopTextWrapPos();
    if (!disabled && ImGui::IsItemClicked())
    {
        *value = !*value;
        changed = true;
    }
    ImGui::EndGroup();
    ImGui::PopID();
    return changed;
}

} // namespace

bool IsRuntimeAvailable()
{
    const int cached = g_runtimeAvailState.load(std::memory_order_acquire);
    if (cached >= 0)
        return cached == 1;

    std::scoped_lock lock(g_bridgeMutex);
    const int recheck = g_runtimeAvailState.load(std::memory_order_relaxed);
    if (recheck >= 0)
        return recheck == 1;

    const bool found = probeLatewarpDll(g_cachedLatewarpDir);
    g_runtimeAvailState.store(found ? 1 : 0, std::memory_order_release);

    if (!g_loggedRuntimeAvailability)
    {
        g_loggedRuntimeAvailability = true;
        if (found)
        {
            LOG_INFO("Reflex2: found nvngx_latewarp.dll in {}", wstring_to_string(g_cachedLatewarpDir));
        }
        else if (Config::Instance()->Reflex2FrameWarp.value_or_default())
        {
            LOG_WARN("Reflex2: nvngx_latewarp.dll not found next to the game EXE or OptiScaler DLL; "
                     "Frame Warp disabled");
        }
        else
        {
            LOG_DEBUG("Reflex2: nvngx_latewarp.dll not found (Frame Warp off)");
        }
    }
    return found;
}

void RefreshRuntimeAvailability()
{
    {
        std::scoped_lock lock(g_bridgeMutex);
        g_runtimeAvailState.store(-1, std::memory_order_release);
        g_loggedRuntimeAvailability = false;
        g_cachedLatewarpDir.clear();
    }
    const bool found = IsRuntimeAvailable();
    if (found)
    {
        std::scoped_lock lock(g_bridgeMutex);
        if (g_initAttempted.load(std::memory_order_acquire) && !engine().isInitialized())
        {
            g_initAttempted.store(false, std::memory_order_release);
            resetInitRetryState();
        }
    }
}

bool IsD3D12Ready() { return g_engineInitialized.load(std::memory_order_acquire); }

bool IsUsingDx11Bridge() { return g_usingDx11Bridge.load(std::memory_order_acquire); }

bool IsDx11BridgeFailed() { return IsUsingDx11Bridge() && Reflex2Dx11Bridge::IsPermanentlyFailed(); }

void SetStreamlineContext(bool slV2D3D12Seen, bool hooksAttached)
{
    g_slV2D3D12Seen.store(slV2D3D12Seen, std::memory_order_release);
    g_slHooksAttached.store(hooksAttached, std::memory_order_release);
}

void SetFrameWarpEnabledHint(bool enabled)
{
    const int prev = g_frameWarpEnabledState.exchange(enabled ? 1 : 0, std::memory_order_acq_rel);
    if (enabled && prev != 1)
    {
        if (Reflex2Dx11Bridge::IsPermanentlyFailed())
            Reflex2Dx11Bridge::ResetFailureState();
        if (g_nextInitRetryTickMs.load(std::memory_order_acquire) == UINT64_MAX)
            resetInitRetryState();
    }
}

void OnStreamlineConstants(const sl::Constants& values, uint32_t frameId)
{
    if (g_ngxShuttingDown.load(std::memory_order_acquire) || !g_engineInitialized.load(std::memory_order_acquire) ||
        !IsRuntimeAvailable() || !isFrameWarpEnabledFast())
        return;

    if (!isFiniteVec3(values.cameraRight) || !isFiniteVec3(values.cameraUp) || !isFiniteVec3(values.cameraFwd) ||
        !isFiniteVec3(values.cameraPos))
    {
        return;
    }

    reflex2::CameraConstants cam {};
    cam.right = { values.cameraRight.x, values.cameraRight.y, values.cameraRight.z };
    cam.up = { values.cameraUp.x, values.cameraUp.y, values.cameraUp.z };
    cam.fwd = { values.cameraFwd.x, values.cameraFwd.y, values.cameraFwd.z };
    cam.pos = { values.cameraPos.x, values.cameraPos.y, values.cameraPos.z };

    if (reflex2::math::vec3Length(cam.fwd) < 0.1f || reflex2::math::vec3Length(cam.right) < 0.1f ||
        reflex2::math::vec3Length(cam.up) < 0.1f)
    {
        return;
    }

    std::memcpy(cam.viewToClip.m, &values.cameraViewToClip[0].x, sizeof(float) * 16);
    std::memcpy(cam.clipToView.m, &values.clipToCameraView[0].x, sizeof(float) * 16);

    if (!std::isfinite(cam.viewToClip.m[0]) || !std::isfinite(cam.viewToClip.m[5]) ||
        std::fabs(cam.viewToClip.m[0]) < 1e-5f || std::fabs(cam.viewToClip.m[5]) < 1e-5f)
    {
        return;
    }

    cam.worldToView = reflex2::math::buildWorldToView(cam.pos, cam.right, cam.up, cam.fwd);
    cam.nearPlane = values.cameraNear;
    cam.farPlane = values.cameraFar;
    const float rawFov = values.cameraFOV;
    const bool convertedFovFromDeg = std::isfinite(rawFov) && rawFov > 3.15f && rawFov <= 179.0f;
    const float reportedFovRad = convertedFovFromDeg ? (rawFov * 0.017453292519943295f) : rawFov;
    const float absM5 = std::fabs(cam.viewToClip.m[5]);
    const float projFovYRad = (std::isfinite(absM5) && absM5 > 1e-4f) ? (2.0f * std::atan(1.0f / absM5)) : 0.0f;
    const bool projFovValid = std::isfinite(projFovYRad) && projFovYRad > 0.05f && projFovYRad < 3.0f;
    const bool fovMismatch =
        projFovValid && (!std::isfinite(reportedFovRad) || reportedFovRad <= 0.05f || reportedFovRad >= 3.0f ||
                         std::fabs(reportedFovRad - projFovYRad) > 0.15f);
    cam.fovYRad = projFovValid ? projFovYRad : reportedFovRad;
    cam.aspectRatio = values.cameraAspectRatio;
    cam.depthInverted =
        (values.depthInverted == sl::Boolean::eInvalid) ? true : (values.depthInverted == sl::Boolean::eTrue);
    cam.frameId = frameId;
    cam.valid = true;

    if (frameId != 0u)
    {
        const uint64_t nowMs = GetTickCount64();
        g_lastStreamlineFrameToken.store(frameId, std::memory_order_release);
        g_lastStreamlineTokenTickMs.store(nowMs, std::memory_order_release);
        g_lastStreamlineCameraTickMs.store(nowMs, std::memory_order_release);
    }

    ScopedEngineCall guard {};
    if (!guard)
        return;

    if (!g_loggedFirstCamera)
    {
        g_loggedFirstCamera = true;
        if (fovMismatch)
        {
            LOG_INFO("Reflex2: first Streamline camera received (frame={}, fov={:.2f} rad (from m[5]; raw={:.2f}), "
                     "depthInverted={}, near={:.3f}, far={:.1f}, m10={:.4f}, m11={:.2f}, m14={:.4f})",
                     frameId, cam.fovYRad, rawFov, cam.depthInverted, cam.nearPlane, cam.farPlane, cam.viewToClip.m[10],
                     cam.viewToClip.m[11], cam.viewToClip.m[14]);
        }
        else if (convertedFovFromDeg)
        {
            LOG_INFO("Reflex2: first Streamline camera received (frame={}, fov={:.2f} rad (from {:.1f} deg), "
                     "depthInverted={}, near={:.3f}, far={:.1f}, m10={:.4f}, m11={:.2f}, m14={:.4f})",
                     frameId, cam.fovYRad, rawFov, cam.depthInverted, cam.nearPlane, cam.farPlane, cam.viewToClip.m[10],
                     cam.viewToClip.m[11], cam.viewToClip.m[14]);
        }
        else
        {
            LOG_INFO("Reflex2: first Streamline camera received (frame={}, fov={:.2f} rad, depthInverted={}, "
                     "near={:.3f}, far={:.1f}, m10={:.4f}, m11={:.2f}, m14={:.4f})",
                     frameId, cam.fovYRad, cam.depthInverted, cam.nearPlane, cam.farPlane, cam.viewToClip.m[10],
                     cam.viewToClip.m[11], cam.viewToClip.m[14]);
        }
    }

    if (fovMismatch && !g_loggedFovMismatch)
    {
        g_loggedFovMismatch = true;
        LOG_WARN("Reflex2: Streamline cameraFOV ({:.2f} rad, raw={:.2f}) disagrees with projection m[5] "
                 "({:.2f} rad); using projection vertical FOV",
                 reportedFovRad, rawFov, projFovYRad);
    }

    engine().onStreamlineConstants(cam);
}

void OnGameMouseRead()
{
    if (!isFrameWarpEnabledFast())
        return;

    g_lastDirectInputTickMs.store(GetTickCount64(), std::memory_order_release);

    ScopedEngineCall guard {};
    if (!guard)
        return;

    engine().onGameMouseRead();
}

void OnRawMouseDelta(int32_t dx, int32_t dy)
{
    if ((dx == 0 && dy == 0) || !IsRuntimeAvailable() ||
        (!isFrameWarpEnabledFast() && !g_engineInitialized.load(std::memory_order_acquire)))
        return;

    if (!g_loggedFirstMouse)
    {
        g_loggedFirstMouse = true;
        LOG_INFO("Reflex2: first host raw mouse delta observed ({}, {})", dx, dy);
    }

    g_mouseEvents.fetch_add(1, std::memory_order_relaxed);
    ScopedEngineCall guard {};
    if (guard)
        engine().onRawMouseDelta(dx, dy);
}

uint64_t OnRawMouseArrived(int32_t dx, int32_t dy)
{
    if ((dx == 0 && dy == 0) || !IsRuntimeAvailable() ||
        (!isFrameWarpEnabledFast() && !g_engineInitialized.load(std::memory_order_acquire)))
    {
        ScopedEngineCall guard {};
        return guard ? engine().currentRawMouseSeq() : 0ull;
    }

    if (!g_loggedFirstMouse)
    {
        g_loggedFirstMouse = true;
        LOG_INFO("Reflex2: first live raw mouse arrival observed ({}, {})", dx, dy);
    }

    g_arrivedMouseEvents.fetch_add(1, std::memory_order_relaxed);
    ScopedEngineCall guard {};
    return guard ? engine().onRawMouseArrived(dx, dy) : 0ull;
}

void OnRawMouseConsumed(uint64_t seq, int64_t leadTotalX, int64_t leadTotalY)
{
    if (seq == 0)
        return;
    ScopedEngineCall guard {};
    if (guard)
        engine().onRawMouseConsumed(seq, leadTotalX, leadTotalY);
}

void ComputeDrawAheadForGamePacket(int32_t rawDx, int32_t rawDy, int32_t& outAddDx, int32_t& outAddDy,
                                   int64_t& outLeadTotalX, int64_t& outLeadTotalY)
{
    ScopedEngineCall guard {};
    if (!guard)
    {
        outAddDx = 0;
        outAddDy = 0;
        outLeadTotalX = 0;
        outLeadTotalY = 0;
        return;
    }
    engine().computeDrawAheadPacketDelta(rawDx, rawDy, outAddDx, outAddDy, outLeadTotalX, outLeadTotalY);
}

bool PollDrawAheadSettle(int32_t& outSettleDx, int32_t& outSettleDy, int64_t& outLeadTotalX, int64_t& outLeadTotalY)
{
    ScopedEngineCall guard {};
    if (!guard)
        return false;
    return engine().pollDrawAheadSettle(outSettleDx, outSettleDy, outLeadTotalX, outLeadTotalY);
}

void ResetDrawAheadLead()
{
    ScopedEngineCall guard {};
    if (guard)
        engine().resetDrawAheadLead();
}

uint64_t CurrentRawMouseSeq()
{
    ScopedEngineCall guard {};
    return guard ? engine().currentRawMouseSeq() : 0ull;
}

void OnStreamlineTags(const sl::ResourceTag* tags, uint32_t numTags, uint32_t frameId,
                      ID3D12GraphicsCommandList* cmdList)
{
    if (IsUsingDx11Bridge() || State::Instance().swapchainApi == API::DX11 ||
        State::Instance().swapchainApi == API::Vulkan)
        return;

    if (!tags || numTags == 0 || g_ngxShuttingDown.load(std::memory_order_acquire) || !IsRuntimeAvailable() ||
        !isFrameWarpEnabledFast() || !g_engineInitialized.load(std::memory_order_acquire))
        return;

    ID3D12Resource* depth = nullptr;
    bool hasPrimaryDepth = false;
    uint32_t depthW = 0;
    uint32_t depthH = 0;
    uint32_t depthState = reflex2::kUnknownResourceState;
    uint32_t depthLifecycle = 0;
    uint32_t depthFmt = 0;
    ID3D12Resource* hudless = nullptr;
    uint32_t hudlessW = 0;
    uint32_t hudlessH = 0;
    uint32_t hudlessState = reflex2::kUnknownResourceState;
    uint32_t hudlessLifecycle = 0;
    uint32_t hudlessFmt = 0;

    for (uint32_t i = 0; i < numTags; ++i)
    {
        if (!tags[i].resource || !tags[i].resource->native)
            continue;

        if (tags[i].type == sl::kBufferTypeDepth || (tags[i].type == sl::kBufferTypeHiResDepth && !hasPrimaryDepth))
        {
            if (tags[i].type == sl::kBufferTypeDepth)
                hasPrimaryDepth = true;
            depth = reinterpret_cast<ID3D12Resource*>(tags[i].resource->native);
            const auto desc = depth->GetDesc();
            depthFmt = static_cast<uint32_t>(desc.Format);
            depthW = tags[i].extent.width;
            depthH = tags[i].extent.height;
            if ((depthW == 0 || depthH == 0) && depth)
            {
                depthW = static_cast<uint32_t>(desc.Width);
                depthH = desc.Height;
            }
            depthState =
                (tags[i].resource->state != UINT_MAX) ? tags[i].resource->state : reflex2::kUnknownResourceState;
            depthLifecycle = static_cast<uint32_t>(tags[i].lifecycle);
        }
        else if (tags[i].type == sl::kBufferTypeHUDLessColor)
        {
            hudless = reinterpret_cast<ID3D12Resource*>(tags[i].resource->native);
            const auto desc = hudless->GetDesc();
            hudlessFmt = static_cast<uint32_t>(desc.Format);
            hudlessW = tags[i].extent.width;
            hudlessH = tags[i].extent.height;
            if ((hudlessW == 0 || hudlessH == 0) && hudless)
            {
                hudlessW = static_cast<uint32_t>(desc.Width);
                hudlessH = desc.Height;
            }
            hudlessState =
                (tags[i].resource->state != UINT_MAX) ? tags[i].resource->state : reflex2::kUnknownResourceState;
            hudlessLifecycle = static_cast<uint32_t>(tags[i].lifecycle);
        }
    }

    if (depth || hudless)
    {
        ScopedEngineCall guard {};
        if (!guard)
            return;

        if (depth && !g_loggedFirstDepth)
        {
            g_loggedFirstDepth = true;
            LOG_INFO(
                "Reflex2: first Streamline depth tag ({}x{}, format={}, state=0x{:X}, lifecycle={}, hasCmdList={})",
                depthW, depthH, depthFmt, depthState, depthLifecycle, cmdList != nullptr);
        }
        if (hudless && !g_loggedFirstHudless)
        {
            g_loggedFirstHudless = true;
            LOG_INFO(
                "Reflex2: first Streamline HUD-less tag ({}x{}, format={}, state=0x{:X}, lifecycle={}, hasCmdList={})",
                hudlessW, hudlessH, hudlessFmt, hudlessState, hudlessLifecycle, cmdList != nullptr);
        }
        engine().onStreamlineResources(depth, depthW, depthH, hudless, hudlessW, hudlessH, depthState, hudlessState,
                                       frameId, cmdList, depthLifecycle, hudlessLifecycle);
    }
}

void OnStreamlineEvaluate(uint32_t featureId, uint32_t frameId, ID3D12GraphicsCommandList* cmdList)
{
    if (IsUsingDx11Bridge() || State::Instance().swapchainApi == API::DX11 ||
        State::Instance().swapchainApi == API::Vulkan)
        return;

    if (g_ngxShuttingDown.load(std::memory_order_acquire) || !IsRuntimeAvailable() || !isFrameWarpEnabledFast() ||
        !g_engineInitialized.load(std::memory_order_acquire) || !cmdList)
        return;

    // 0 = kFeatureDLSS, 1001 = kFeatureDLSS_RR
    if (featureId == 0u || featureId == 1001u)
    {
        ScopedEngineCall guard {};
        if (guard)
            engine().onStreamlineEvaluate(frameId, cmdList);
    }
}

void OnStreamlineMarker(uint32_t marker, uint32_t frameId)
{
    if (g_ngxShuttingDown.load(std::memory_order_acquire) || !g_engineInitialized.load(std::memory_order_acquire) ||
        !IsRuntimeAvailable() || !isFrameWarpEnabledFast())
        return;

    g_lastStreamlineMarkerTickMs.store(GetTickCount64(), std::memory_order_release);
    if (frameId != 0u && (marker == 0u || marker == 1u || marker == 4u))
    {
        g_lastStreamlineFrameToken.store(frameId, std::memory_order_release);
        if (marker == 4u)
            g_lastStreamlinePresentToken.store(frameId, std::memory_order_release);
        g_lastStreamlineTokenTickMs.store(GetTickCount64(), std::memory_order_release);
    }

    ScopedEngineCall guard {};
    if (!guard)
        return;

    // 0 = eSimulationStart, 1 = eSimulationEnd, 4 = ePresentStart
    if (marker == 0u)
    {
        if (!g_loggedFirstSimStart)
        {
            g_loggedFirstSimStart = true;
            LOG_INFO("Reflex2: first eSimulationStart marker received (frame={})", frameId);
        }
        engine().onSimulationStart(frameId);
    }
    else if (marker == 1u)
    {
        if (!g_loggedFirstSimEnd)
        {
            g_loggedFirstSimEnd = true;
            LOG_INFO("Reflex2: first eSimulationEnd marker received (frame={})", frameId);
        }
        engine().onSimulationEnd(frameId);
    }
    else if (marker == 4u)
    {
        if (!g_loggedFirstPresentStart)
        {
            g_loggedFirstPresentStart = true;
            LOG_INFO("Reflex2: first ePresentStart marker received (frame={})", frameId);
        }
        engine().onPresentStart(frameId);
    }
}

void OnReflexMarker(uint32_t marker, uint32_t frameId)
{
    if (g_ngxShuttingDown.load(std::memory_order_acquire) || !g_engineInitialized.load(std::memory_order_acquire) ||
        !IsRuntimeAvailable() || !isFrameWarpEnabledFast())
        return;

    // Prefer Streamline markers when active so exact sl::FrameToken IDs stay untouched.
    const uint64_t lastSlMs = g_lastStreamlineMarkerTickMs.load(std::memory_order_acquire);
    if (lastSlMs != 0 && (GetTickCount64() - lastSlMs) < 1000ull)
        return;

    ScopedEngineCall guard {};
    if (!guard)
        return;

    // NVAPI: 0 = SIMULATION_START, 1 = SIMULATION_END, 4 = PRESENT_START
    if (marker == 0u)
    {
        if (!g_loggedFirstReflexMarker)
        {
            g_loggedFirstReflexMarker = true;
            LOG_INFO("Reflex2: first NVAPI SIMULATION_START marker received (frame={})", frameId);
        }
        engine().onSimulationStart(frameId);
    }
    else if (marker == 1u)
    {
        engine().onSimulationEnd(frameId);
    }
    else if (marker == 4u)
    {
        engine().onPresentStart(frameId);
    }
}

void extractUpscalerParamMetadata(NVSDK_NGX_Parameter* params, float& mvScaleX, float& mvScaleY, float& fovYRad,
                                  float& nearPlane, float& farPlane)
{
    mvScaleX = 1.0f;
    mvScaleY = 1.0f;
    fovYRad = 0.0f;
    nearPlane = Config::Instance()->FsrCameraNear.value_or_default();
    farPlane = Config::Instance()->FsrCameraFar.value_or_default();
    if (params)
    {
        float sx = 1.0f;
        float sy = 1.0f;
        if (params->Get(NVSDK_NGX_Parameter_MV_Scale_X, &sx) == NVSDK_NGX_Result_Success && std::isfinite(sx) &&
            std::fabs(sx) > 1e-6f)
            mvScaleX = sx;
        if (params->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &sy) == NVSDK_NGX_Result_Success && std::isfinite(sy) &&
            std::fabs(sy) > 1e-6f)
            mvScaleY = sy;

        float paramFov = 0.0f;
        if (params->Get(OptiKeys::FSR_CameraFovVertical, &paramFov) == NVSDK_NGX_Result_Success &&
            std::isfinite(paramFov) && paramFov > 0.15f && paramFov < 2.8f)
        {
            fovYRad = paramFov;
        }
        float paramNear = 0.0f;
        float paramFar = 0.0f;
        if (params->Get("DLSSG.CameraNear", &paramNear) == NVSDK_NGX_Result_Success &&
            params->Get("DLSSG.CameraFar", &paramFar) == NVSDK_NGX_Result_Success && paramNear > 0.0f &&
            paramFar > paramNear)
        {
            nearPlane = paramNear;
            farPlane = paramFar;
        }
    }

    if (fovYRad <= 0.15f && Config::Instance()->FsrVerticalFov.has_value())
    {
        const float deg = Config::Instance()->FsrVerticalFov.value();
        if (std::isfinite(deg) && deg >= 20.0f && deg <= 140.0f)
            fovYRad = reflex2::math::degToRad(deg);
    }
}

bool initEngineOnDx12DeviceLocked(ID3D12Device* device)
{
    if (!device || !loadNgxEntryPoints())
        return false;

    reflex2::NgxD3D12Callbacks cbs {};
    cbs.init = ngxInitCb;
    cbs.allocateParams = ngxAllocateParamsCb;
    cbs.destroyParams = ngxDestroyParamsCb;
    cbs.createFeature = ngxCreateFeatureCb;
    cbs.evaluateFeature = ngxEvaluateFeatureCb;
    cbs.releaseFeature = ngxReleaseFeatureCb;
    cbs.setUInt = ngxSetUIntCb;
    cbs.setFloat = ngxSetFloatCb;
    cbs.setVoidPtr = ngxSetVoidPtrCb;
    cbs.setResource = ngxSetResourceCb;

    const std::wstring dir = findLatewarpDir();
    const std::wstring logDir = (Util::ExePath().parent_path() / L"ngx_logs").wstring();
    engine().setLogCallback(reflex2LogCb);
    const bool ok = engine().initialize(device, cbs, dir, logDir, false);
    g_engineInitialized.store(ok, std::memory_order_release);
    if (ok)
    {
        syncConfigToEngine();
        engine().setHostFrameGenActive(g_hostFgActive.load(std::memory_order_acquire));
        LOG_INFO("Reflex2: FrameWarpEngine initialized (dir: {})", wstring_to_string(dir));
    }
    else
    {
        const auto st = engine().status();
        LOG_ERROR("Reflex2: FrameWarpEngine init failed: {} (dir: {})", st.statusText, wstring_to_string(dir));
    }
    return ok;
}

void logWarpStatsIfNeeded(bool warped, uint32_t bbFormat)
{
    const auto st = engine().status();
    const bool dx11Bridge = g_usingDx11Bridge.load(std::memory_order_relaxed);
    const char* srcLabel = dx11Bridge ? "DX11->DX12 MV" : (st.usingUniversalCamera ? "MV" : "SL");
    if (warped && !g_loggedFirstWarp)
    {
        g_loggedFirstWarp = true;
        LOG_INFO("Reflex2: first frame warped ({}x{}, format={}, cam={}, mv={}, hudless={}, autoHud={}, "
                 "gunMask={}, depthSnap={})",
                 st.outputWidth, st.outputHeight, bbFormat, srcLabel, st.hasMotionVectors, st.hudlessActive,
                 st.temporalHudActive, st.gunMaskActive, st.usingDepthSnapshot);
    }
    const ULONGLONG nowMs = GetTickCount64();
    if (nowMs - g_lastStatsLogTickMs >= 5000ull)
    {
        g_lastStatsLogTickMs = nowMs;
        LOG_INFO("Reflex2 stats: warped={}, skipped={} (dis={}, marker={}, depth={}, calib={}, mouse={}, still={}, "
                 "ov={}, cam={}, fence={}, other={}), paused={}, hasCam={}, hasDepth={}, hasMark={}, src={}, mv={}, "
                 "phase={} [{}] (r={:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}), fg={}x, fgSrc={}, isGen={}, phaseT={:.2f}, "
                 "fgTiming=(base={:.1f}ms, span={:.1f}ms, "
                 "earlier={:.1f}ms, age={:.1f}ms), turn={:.1f}ms (native={:.1f}ms), hudless={}, autoHud={}, "
                 "gunMask={}, charMask={}, pivot={:.2f}m, blur={}, pad={}, lead=({},{}), delay={:.0f}ms, "
                 "gun={:.2f}m, overscan={:.0f}%, liveMouse={}, sens=({:.4f} [{}], {:.4f} [{}]), "
                 "lastWarp=({:.2f}, {:.2f}) deg, latch=(m={},gain={:.2f}ms,p95={:.2f}ms,wait={:.2f}ms,ok={},miss={}), "
                 "arrivedEvents={}, mouseEvents={}",
                 st.warpedFrames, st.skippedFrames, st.disabledSkips, st.noMarkerSkips, st.noDepthSkips,
                 st.calibratingSkips, st.noLiveMouseSkips, st.stillSkips, st.overflowSkips, st.cameraSkips,
                 st.fenceSkips, st.otherSkips, reflex2::warpPauseReasonName(st.pausedReason), st.hasCamera, st.hasDepth,
                 st.hasPresentMarkers, srcLabel, st.hasMotionVectors,
                 reflex2::inputAnchorPhaseName(st.inputAnchorPhase), st.inputAnchorPhaseLocked ? "locked" : "probing",
                 st.inputPhaseCorrStart, st.inputPhaseCorrEnd, st.inputPhaseCorrPrevStart,
                 st.inputPhaseCorrPrevMidSimStart, st.inputPhaseCorrPrev2SimStart, st.detectedFgMultiplier,
                 reflex2::fgSourceModeName(st.fgSourceMode), st.fgIsGenerated, st.fgPhaseT, st.fgBaseMs, st.fgSpanMs,
                 st.lastEarlierMs, st.lastAnchorAgeMs, st.turnLatencyMs, st.nativeTurnLatencyMs, st.hudlessActive,
                 st.temporalHudActive, st.gunMaskActive, st.charMaskActive, st.detectedPivotMeters, st.edgeBlurActive,
                 st.mirrorEdgePadActive, st.drawAheadLeadX, st.drawAheadLeadY,
                 Config::Instance()->Reflex2InputDelayMs.value_or_default(),
                 Config::Instance()->Reflex2GunMaskDistanceMeters.value_or_default(),
                 Config::Instance()->Reflex2OverscanZoomIn.value_or_default() * 100.0f, st.liveMouseActive,
                 st.measuredYawDegPerCount, st.yawTrusted ? "locked" : "calibrating", st.measuredPitchDegPerCount,
                 st.pitchTrusted ? "locked" : "calibrating", st.lastYawDeltaDeg, st.lastPitchDeltaDeg,
                 st.lateLatchModeActive, st.lateLatchGainMs, st.lateLatchP95GainMs, st.preWarpQueueWaitMs,
                 st.lateLatchCount, st.lateLatchWatchdogMisses, g_arrivedMouseEvents.load(std::memory_order_relaxed),
                 g_mouseEvents.load(std::memory_order_relaxed));
    }
}

void OnDx12UpscalerEvaluate(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* params,
                            ID3D12Resource* depth, ID3D12Resource* motionVectors, uint32_t depthState, uint32_t mvState,
                            uint32_t renderW, uint32_t renderH, uint32_t outputW, uint32_t outputH, bool depthInverted,
                            bool lowResMv, uint32_t frameId)
{
    (void) device;
    if (!cmdList || !depth || g_ngxShuttingDown.load(std::memory_order_acquire) || !IsRuntimeAvailable() ||
        !isFrameWarpEnabledFast())
        return;

    g_sawUpscalerInputs.store(true, std::memory_order_release);
    if (!g_engineInitialized.load(std::memory_order_acquire))
        return;

    float mvScaleX = 1.0f;
    float mvScaleY = 1.0f;
    float fovYRad = 0.0f;
    float nearPlane = 0.0f;
    float farPlane = 0.0f;
    extractUpscalerParamMetadata(params, mvScaleX, mvScaleY, fovYRad, nearPlane, farPlane);

    const auto depthDesc = depth->GetDesc();
    const uint32_t dFullW = static_cast<uint32_t>(depthDesc.Width);
    const uint32_t dFullH = depthDesc.Height;
    const uint32_t dSubW = (renderW > 0u && renderW <= dFullW) ? renderW : dFullW;
    const uint32_t dSubH = (renderH > 0u && renderH <= dFullH) ? renderH : dFullH;

    uint32_t mvSubW = 0u;
    uint32_t mvSubH = 0u;
    uint32_t mvFmt = 0u;
    if (motionVectors)
    {
        const auto mvDesc = motionVectors->GetDesc();
        mvFmt = static_cast<uint32_t>(mvDesc.Format);
        const uint32_t mFullW = static_cast<uint32_t>(mvDesc.Width);
        const uint32_t mFullH = mvDesc.Height;
        mvSubW = lowResMv ? ((renderW > 0u && renderW <= mFullW) ? renderW : mFullW)
                          : ((outputW > 0u && outputW <= mFullW) ? outputW : mFullW);
        mvSubH = lowResMv ? ((renderH > 0u && renderH <= mFullH) ? renderH : mFullH)
                          : ((outputH > 0u && outputH <= mFullH) ? outputH : mFullH);
    }

    reflex2::UpscalerFrameInputs in {};
    in.depth = depth;
    in.depthW = dSubW;
    in.depthH = dSubH;
    in.depthState = depthState;
    in.mv = motionVectors;
    in.mvW = mvSubW;
    in.mvH = mvSubH;
    in.mvState = mvState;
    in.mvScaleX = mvScaleX;
    in.mvScaleY = mvScaleY;
    in.renderW = renderW;
    in.renderH = renderH;
    in.outputW = outputW;
    in.outputH = outputH;
    in.fovYRad = fovYRad;
    in.nearPlane = nearPlane;
    in.farPlane = farPlane;
    in.depthInverted = depthInverted;
    in.frameId = frameId;

    if (!g_loggedFirstUpscaler)
    {
        g_loggedFirstUpscaler = true;
        LOG_INFO(
            "Reflex2: first DX12 upscaler capture (depth={}x{} depthFmt={}, mv={}x{} mvFmt={}, scale=({:.2f},{:.2f}), "
            "fov={:.1f} deg, depthInv={})",
            dSubW, dSubH, static_cast<uint32_t>(depthDesc.Format), mvSubW, mvSubH, mvFmt, mvScaleX, mvScaleY,
            reflex2::math::radToDeg(fovYRad), depthInverted);
    }

    ScopedEngineCall guard {};
    if (!guard)
        return;

    engine().onUpscalerInputs(in, cmdList);
}

void OnDx11UpscalerEvaluate(ID3D11Device* dx11Device, ID3D11DeviceContext* dx11Ctx, NVSDK_NGX_Parameter* params,
                            IFeature_Dx11* feature, uint32_t frameId)
{
    if (!dx11Device || !dx11Ctx || !params || !feature || g_ngxShuttingDown.load(std::memory_order_acquire) ||
        !IsRuntimeAvailable() || !isFrameWarpEnabledFast())
        return;

    ID3D11Resource* depthRes = nullptr;
    params->Get(NVSDK_NGX_Parameter_Depth, &depthRes);
    if (!depthRes)
        return;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> depthTex;
    if (FAILED(depthRes->QueryInterface(IID_PPV_ARGS(&depthTex))) || !depthTex)
        return;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> mvTex;
    ID3D11Resource* mvRes = nullptr;
    if (params->Get(NVSDK_NGX_Parameter_MotionVectors, &mvRes) == NVSDK_NGX_Result_Success && mvRes)
        mvRes->QueryInterface(IID_PPV_ARGS(&mvTex));

    g_sawUpscalerInputs.store(true, std::memory_order_release);
    g_usingDx11Bridge.store(true, std::memory_order_release);

    if (!g_engineInitialized.load(std::memory_order_acquire))
        return;

    float mvScaleX = 1.0f;
    float mvScaleY = 1.0f;
    float fovYRad = 0.0f;
    float nearPlane = 0.0f;
    float farPlane = 0.0f;
    extractUpscalerParamMetadata(params, mvScaleX, mvScaleY, fovYRad, nearPlane, farPlane);

    const uint32_t renderW = feature->RenderWidth();
    const uint32_t renderH = feature->RenderHeight();
    const uint32_t outputW = feature->TargetWidth();
    const uint32_t outputH = feature->TargetHeight();
    const bool depthInverted = feature->DepthInverted();
    const bool lowResMv = feature->LowResMV();

    D3D11_TEXTURE2D_DESC depthDesc {};
    depthTex->GetDesc(&depthDesc);
    const uint32_t dSubW = (renderW > 0u && renderW <= depthDesc.Width) ? renderW : depthDesc.Width;
    const uint32_t dSubH = (renderH > 0u && renderH <= depthDesc.Height) ? renderH : depthDesc.Height;

    uint32_t mvSubW = 0u;
    uint32_t mvSubH = 0u;
    uint32_t mvFmt = 0u;
    if (mvTex)
    {
        D3D11_TEXTURE2D_DESC mvDesc {};
        mvTex->GetDesc(&mvDesc);
        mvFmt = static_cast<uint32_t>(mvDesc.Format);
        mvSubW = lowResMv ? ((renderW > 0u && renderW <= mvDesc.Width) ? renderW : mvDesc.Width)
                          : ((outputW > 0u && outputW <= mvDesc.Width) ? outputW : mvDesc.Width);
        mvSubH = lowResMv ? ((renderH > 0u && renderH <= mvDesc.Height) ? renderH : mvDesc.Height)
                          : ((outputH > 0u && outputH <= mvDesc.Height) ? outputH : mvDesc.Height);
    }

    reflex2::UpscalerFrameInputs in {};
    in.depthW = dSubW;
    in.depthH = dSubH;
    in.mvW = mvSubW;
    in.mvH = mvSubH;
    in.mvScaleX = mvScaleX;
    in.mvScaleY = mvScaleY;
    in.renderW = renderW;
    in.renderH = renderH;
    in.outputW = outputW;
    in.outputH = outputH;
    in.fovYRad = fovYRad;
    in.nearPlane = nearPlane;
    in.farPlane = farPlane;
    in.depthInverted = depthInverted;
    in.frameId = frameId;

    ScopedEngineCall guard {};
    if (!guard)
        return;

    const bool ok = Reflex2Dx11Bridge::CopyUpscalerInputsToDx12(
        dx11Device, dx11Ctx, depthTex.Get(), mvTex.Get(), in,
        [](const reflex2::UpscalerFrameInputs& filled, ID3D12GraphicsCommandList* cmdList)
        { engine().onUpscalerInputs(filled, cmdList); });

    if (ok)
    {
        g_lastDx11UpscalerCaptureTickMs.store(GetTickCount64(), std::memory_order_release);
        if (!g_loggedFirstUpscaler)
        {
            g_loggedFirstUpscaler = true;
            LOG_INFO("Reflex2: first DX11->DX12 upscaler capture (depth={}x{} depthFmt={}, mv={}x{} mvFmt={}, "
                     "scale=({:.2f},{:.2f}), fov={:.1f} deg, depthInv={})",
                     dSubW, dSubH, static_cast<uint32_t>(depthDesc.Format), mvSubW, mvSubH, mvFmt, mvScaleX, mvScaleY,
                     reflex2::math::radToDeg(fovYRad), depthInverted);
        }
    }
}

void SetHostFrameGenActive(bool active)
{
    g_hostFgActive.store(active, std::memory_order_release);
    ScopedEngineCall guard {};
    if (guard)
        engine().setHostFrameGenActive(active);
}

void OnBeforePresent(IDXGISwapChain* pSwapChain, ID3D12CommandQueue* cq, uint32_t frameId)
{
    if (!pSwapChain || !cq || g_ngxShuttingDown.load(std::memory_order_acquire) || !IsRuntimeAvailable())
        return;

    const bool enabled = Config::Instance()->Reflex2FrameWarp.value_or_default();
    g_frameWarpEnabledState.store(enabled ? 1 : 0, std::memory_order_release);

    if (!enabled)
    {
        OptiInput::RestoreReflex2OriginalMouseRegistration();
        ScopedEngineCall guard {};
        if (guard)
        {
            syncConfigToEngine();
            if (!MenuOverlayBase::IsVisible())
                engine().onBeforePresent(cq, nullptr, frameId);
        }
        return;
    }

    const auto& state = State::Instance();
    const bool slHooksMissing = areStreamlineHooksMissing(
        state.externalFrameGeneration, g_slV2D3D12Seen.load(std::memory_order_acquire),
        g_slHooksAttached.load(std::memory_order_acquire), g_sawUpscalerInputs.load(std::memory_order_acquire));
    if (slHooksMissing)
    {
        OptiInput::RestoreReflex2OriginalMouseRegistration();
        return;
    }

    syncUpscalerFgActive();

    Microsoft::WRL::ComPtr<ID3D12Device> curDevice;
    if (FAILED(cq->GetDevice(IID_PPV_ARGS(&curDevice))))
        curDevice.Reset();

    const bool deviceChanged = g_engineInitialized.load(std::memory_order_acquire) && curDevice &&
                               curDevice.Get() != g_initializedDevice.load(std::memory_order_acquire);
    const bool needInitOrRetry = !g_initAttempted.load(std::memory_order_acquire) || deviceChanged || canRetryInitNow();

    if (needInitOrRetry)
    {
        std::scoped_lock lock(g_bridgeMutex);
        if (g_ngxShuttingDown.load(std::memory_order_acquire))
            return;

        if (g_engineInitialized.load(std::memory_order_acquire) && curDevice &&
            curDevice.Get() != g_initializedDevice.load(std::memory_order_acquire))
        {
            LOG_INFO("Reflex2: D3D12 device changed; reinitializing FrameWarpEngine");
            g_engineInitialized.store(false, std::memory_order_seq_cst);
            waitForInFlightEngineCallsLocked();
            engine().shutdown();
            NVNGXProxy::ResetDx12IfDeviceChanged(curDevice.Get());
            g_initializedDevice.store(nullptr, std::memory_order_release);
            g_initAttempted.store(false, std::memory_order_release);
            g_waitingForNgx.store(false, std::memory_order_release);
            g_loggedWaitingForNgx = false;
            g_loggedFirstWarp = false;
            resetInitRetryState();
        }

        if (!g_engineInitialized.load(std::memory_order_acquire) &&
            (!g_initAttempted.load(std::memory_order_acquire) || canRetryInitNow()))
        {
            if (curDevice)
                NVNGXProxy::ResetDx12IfDeviceChanged(curDevice.Get());

            if (!NVNGXProxy::IsDx12Inited())
            {
                const bool canBootstrapNgx =
                    g_sawUpscalerInputs.load(std::memory_order_acquire) && curDevice &&
                    !state.externalFrameGeneration && !g_slV2D3D12Seen.load(std::memory_order_acquire) &&
                    state.activeFgInput != FGInput::DLSSG && state.activeFgOutput != FGOutput::DLSSG &&
                    state.activeFgInput != FGInput::NvngxFG;
                if (canBootstrapNgx)
                {
                    LOG_INFO("Reflex2: bootstrapping OptiScaler NGX D3D12 session for non-Streamline upscaler game");
                    NVNGXProxy::BootstrapDx12(curDevice.Get());
                }
                if (!NVNGXProxy::IsDx12Inited())
                {
                    g_waitingForNgx.store(true, std::memory_order_release);
                    if (!g_loggedWaitingForNgx)
                    {
                        g_loggedWaitingForNgx = true;
                        LOG_INFO("Reflex2: waiting for OptiScaler NGX D3D12 session");
                    }
                    return;
                }
            }

            g_waitingForNgx.store(false, std::memory_order_release);
            g_initAttempted.store(true, std::memory_order_release);
            if (curDevice && initEngineOnDx12DeviceLocked(curDevice.Get()))
            {
                g_initializedDevice.store(curDevice.Get(), std::memory_order_release);
                resetInitRetryState();
            }
            else
            {
                recordInitFailureLocked(curDevice ? "D3D12 engine init" : "D3D12 GetDevice");
            }
        }
    }

    if (MenuOverlayBase::IsVisible())
    {
        if (g_engineInitialized.load(std::memory_order_acquire))
        {
            ScopedEngineCall guard {};
            if (guard)
                engine().pauseDrawAhead();
        }
        return;
    }

    if (g_engineInitialized.load(std::memory_order_acquire))
    {
        OptiInput::EnsureReflex2LiveMouseTakeover();
        if (g_sawUpscalerInputs.load(std::memory_order_acquire))
            OptiInput::EnsureReflex2ObserveMouseFallback();
    }

    ScopedEngineCall guard {};
    if (!guard)
        return;

    syncConfigToEngine();

    IDXGISwapChain3* sc3 = nullptr;
    if (FAILED(pSwapChain->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3)
        return;

    ID3D12Resource* backbuffer = nullptr;
    const UINT bbIdx = sc3->GetCurrentBackBufferIndex();
    if (SUCCEEDED(sc3->GetBuffer(bbIdx, IID_PPV_ARGS(&backbuffer))) && backbuffer)
    {
        uint32_t presentFrameId = frameId;
        bool useStreamlineToken = false;
        const uint64_t nowMs = GetTickCount64();
        const uint64_t lastCamMs = g_lastStreamlineCameraTickMs.load(std::memory_order_acquire);
        const uint64_t lastTokenMs = g_lastStreamlineTokenTickMs.load(std::memory_order_acquire);
        // Only substitute sl::FrameToken when a recent sl::Constants camera confirms Streamline mode;
        // hybrid games sending Reflex markers without sl::Constants run Universal mode via _frameCounter.
        if (lastCamMs != 0 && nowMs >= lastCamMs && (nowMs - lastCamMs) < 1000ull && lastTokenMs != 0 &&
            nowMs >= lastTokenMs && (nowMs - lastTokenMs) < 1000ull)
        {
            const uint32_t slPresentToken = g_lastStreamlinePresentToken.load(std::memory_order_acquire);
            const uint32_t slFrameToken = g_lastStreamlineFrameToken.load(std::memory_order_acquire);
            if (slPresentToken != 0u)
            {
                presentFrameId = slPresentToken;
                useStreamlineToken = true;
            }
            else if (slFrameToken != 0u)
            {
                presentFrameId = slFrameToken;
                useStreamlineToken = true;
            }
        }
        uint32_t prevPresentFrameId = 0u;
        if (useStreamlineToken && presentFrameId != 0u)
        {
            const uint32_t lastObserved = g_lastObservedPresentFrameId.load(std::memory_order_acquire);
            if (lastObserved != 0u && presentFrameId != lastObserved)
                g_prevObservedPresentFrameId.store(lastObserved, std::memory_order_release);
            g_lastObservedPresentFrameId.store(presentFrameId, std::memory_order_release);
            const uint32_t trackedPrev = g_prevObservedPresentFrameId.load(std::memory_order_acquire);
            prevPresentFrameId = (trackedPrev != 0u && trackedPrev != presentFrameId)
                                     ? trackedPrev
                                     : ((presentFrameId > 0u) ? (presentFrameId - 1u) : 0u);
        }

        const XeFGPacing::PresentHint xefgHint = XeFGPacing::CurrentPresentHint();
        const bool xefgActive =
            state.activeFgOutput == FGOutput::XeFG && g_hostFgActive.load(std::memory_order_acquire);
        const bool useXefgHint = xefgActive && xefgHint.valid && xefgHint.multiplier >= 2u &&
                                 xefgHint.multiplier <= 6u && xefgHint.subIndex < xefgHint.multiplier &&
                                 xefgHint.isGenerated == (xefgHint.subIndex + 1u < xefgHint.multiplier);
        bool warped = false;
        if (useXefgHint)
        {
            g_xefgActiveFramesWithoutHint = 0u;
            const float phaseT =
                xefgHint.isGenerated
                    ? (static_cast<float>(xefgHint.subIndex + 1u) / static_cast<float>(xefgHint.multiplier))
                    : 1.0f;
            if (!g_loggedXefgHintSeen)
            {
                g_loggedXefgHintSeen = true;
                LOG_INFO("Reflex2: XeFGPacing explicit per-Present hint active on same thread "
                         "(mult={}, subIndex={}, isGen={}, phaseT={:.2f})",
                         xefgHint.multiplier, xefgHint.subIndex, xefgHint.isGenerated, phaseT);
            }
            reflex2::PresentFrameMeta meta {};
            meta.frameId = presentFrameId;
            meta.hasExplicitFg = true;
            meta.prevFrameId = useStreamlineToken ? prevPresentFrameId : 0u;
            meta.curFrameId = useStreamlineToken ? presentFrameId : 0u;
            if (useStreamlineToken)
            {
                if (xefgHint.isGenerated)
                {
                    g_xefgBurstCurFrameId.store(presentFrameId, std::memory_order_release);
                }
                else
                {
                    const uint32_t burstCur = g_xefgBurstCurFrameId.exchange(0u, std::memory_order_acq_rel);
                    // ePresentStart(N+1) can fire between f(M-1)/M and base(N); pin base(N) back to burstCur.
                    if (burstCur != 0u && presentFrameId == burstCur + 1u)
                    {
                        meta.frameId = burstCur;
                        meta.curFrameId = burstCur;
                        meta.prevFrameId = (burstCur > 0u) ? (burstCur - 1u) : 0u;
                    }
                }
            }
            else
            {
                g_xefgBurstCurFrameId.store(0u, std::memory_order_release);
            }
            meta.phaseT = phaseT;
            meta.isGenerated = xefgHint.isGenerated;
            meta.fgSourceMode = reflex2::kFgSourceModeExplicit;
            meta.fgMultiplier = xefgHint.multiplier;
            meta.fgSubIndex = xefgHint.subIndex;
            warped = engine().onBeforePresentEx(cq, backbuffer, meta);
        }
        else
        {
            g_xefgBurstCurFrameId.store(0u, std::memory_order_release);
            if (xefgActive && !g_loggedXefgHintSeen && !g_loggedXefgHintMissing &&
                ++g_xefgActiveFramesWithoutHint >= 120u)
            {
                g_loggedXefgHintMissing = true;
                LOG_WARN("Reflex2: XeFG active without XeFGPacing per-Present hint after {} frames "
                         "(non-1.3.1.78 libxess_fg.dll or off-thread Present); using fgCadence fallback",
                         g_xefgActiveFramesWithoutHint);
            }
            else if (!xefgActive)
            {
                g_xefgActiveFramesWithoutHint = 0u;
            }
            warped = engine().onBeforePresent(cq, backbuffer, presentFrameId);
        }
        logWarpStatsIfNeeded(warped, static_cast<uint32_t>(backbuffer->GetDesc().Format));
        backbuffer->Release();
    }
    sc3->Release();
}

void OnBeforePresentDx11(IDXGISwapChain* pSwapChain, ID3D11Device* dx11Device, uint32_t frameId)
{
    if (!pSwapChain || !dx11Device || g_ngxShuttingDown.load(std::memory_order_acquire) || !IsRuntimeAvailable())
        return;

    const bool enabled = Config::Instance()->Reflex2FrameWarp.value_or_default();
    g_frameWarpEnabledState.store(enabled ? 1 : 0, std::memory_order_release);

    if (!enabled)
    {
        OptiInput::RestoreReflex2OriginalMouseRegistration();
        ScopedEngineCall guard {};
        if (guard)
        {
            syncConfigToEngine();
            engine().onBeforePresent(WithDx12::GetD3D12CommandQueue(), nullptr, frameId);
        }
        return;
    }

    syncUpscalerFgActive();

    if (Reflex2Dx11Bridge::IsPermanentlyFailed())
    {
        OptiInput::RestoreReflex2OriginalMouseRegistration();
        return;
    }

    const bool deviceChanged = g_engineInitialized.load(std::memory_order_acquire) && WithDx12::IsInited() &&
                               WithDx12::GetD3D12Device() != g_initializedDevice.load(std::memory_order_acquire);
    const bool needInitOrRetry = !g_initAttempted.load(std::memory_order_acquire) || deviceChanged || canRetryInitNow();

    if (needInitOrRetry)
    {
        std::scoped_lock lock(g_bridgeMutex);
        if (g_ngxShuttingDown.load(std::memory_order_acquire))
            return;

        if (g_engineInitialized.load(std::memory_order_acquire) && WithDx12::IsInited() &&
            WithDx12::GetD3D12Device() != g_initializedDevice.load(std::memory_order_acquire))
        {
            LOG_INFO("Reflex2: DX11->DX12 device changed; reinitializing FrameWarpEngine");
            g_engineInitialized.store(false, std::memory_order_seq_cst);
            waitForInFlightEngineCallsLocked();
            engine().shutdown();
            NVNGXProxy::ResetDx12IfDeviceChanged(WithDx12::GetD3D12Device());
            g_initializedDevice.store(nullptr, std::memory_order_release);
            g_initAttempted.store(false, std::memory_order_release);
            g_waitingForNgx.store(false, std::memory_order_release);
            g_loggedWaitingForNgx = false;
            g_loggedFirstWarp = false;
            resetInitRetryState();
        }

        if (!g_engineInitialized.load(std::memory_order_acquire) &&
            (!g_initAttempted.load(std::memory_order_acquire) || canRetryInitNow()))
        {
            if (!g_sawUpscalerInputs.load(std::memory_order_acquire))
                return;

            ID3D12Device* dx12Device = nullptr;
            ID3D12CommandQueue* dx12Queue = nullptr;
            if (!Reflex2Dx11Bridge::EnsureDx12(dx11Device, dx12Device, dx12Queue))
            {
                g_waitingForNgx.store(true, std::memory_order_release);
                if (!g_loggedWaitingForNgx)
                {
                    g_loggedWaitingForNgx = true;
                    LOG_INFO("Reflex2: waiting for DX11->DX12 bridge and NGX D3D12 session");
                }
                return;
            }

            g_waitingForNgx.store(false, std::memory_order_release);
            g_initAttempted.store(true, std::memory_order_release);
            g_usingDx11Bridge.store(true, std::memory_order_release);
            if (initEngineOnDx12DeviceLocked(dx12Device))
            {
                g_initializedDevice.store(dx12Device, std::memory_order_release);
                resetInitRetryState();
            }
            else
            {
                recordInitFailureLocked("DX11->DX12 engine init");
            }
        }
    }

    if (MenuOverlayBase::IsVisible())
    {
        if (g_engineInitialized.load(std::memory_order_acquire))
        {
            ScopedEngineCall guard {};
            if (guard)
                engine().pauseDrawAhead();
        }
        return;
    }

    if (g_engineInitialized.load(std::memory_order_acquire))
    {
        OptiInput::EnsureReflex2LiveMouseTakeover();
        if (g_sawUpscalerInputs.load(std::memory_order_acquire))
            OptiInput::EnsureReflex2ObserveMouseFallback();
    }

    ScopedEngineCall guard {};
    if (!guard)
        return;

    syncConfigToEngine();

    // Avoid full-screen DX11->DX12->DX11 backbuffer copy and fence round-trip when
    // no recent DX11 upscaler depth/MV capture exists (e.g. loading screens or menus).
    const uint64_t lastCaptureMs = g_lastDx11UpscalerCaptureTickMs.load(std::memory_order_acquire);
    if (lastCaptureMs == 0 || (GetTickCount64() - lastCaptureMs) > 500ull)
    {
        engine().pauseDrawAhead();
        return;
    }

    const bool warped = Reflex2Dx11Bridge::RunPresentRoundTrip(
        pSwapChain, dx11Device, [frameId](ID3D12CommandQueue* q, ID3D12Resource* shared12)
        { return engine().onBeforePresent(q, shared12, frameId); });
    uint32_t bbFmt = 0;
    if (warped && !g_loggedFirstWarp)
    {
        DXGI_SWAP_CHAIN_DESC sd {};
        if (SUCCEEDED(pSwapChain->GetDesc(&sd)))
            bbFmt = static_cast<uint32_t>(sd.BufferDesc.Format);
    }
    logWarpStatsIfNeeded(warped, bbFmt);
}

reflex2::WarpStatus GetStatus()
{
    ScopedEngineCall guard {};
    return guard ? engine().status() : reflex2::WarpStatus {};
}

const char* GetInputPathLabel(reflex2::WarpPauseReason pausedReason)
{
    const auto mousePath = OptiInput::GetReflex2MousePath();
    if (mousePath == OptiInput::Reflex2MousePath::Buffered)
        return "Buffered";
    if (mousePath == OptiInput::Reflex2MousePath::LiveTakeover)
        return "Live";

    const uint64_t lastDiMs = g_lastDirectInputTickMs.load(std::memory_order_acquire);
    if (lastDiMs != 0 && (GetTickCount64() - lastDiMs) < 2000ull)
        return "DirectInput";

    if (mousePath == OptiInput::Reflex2MousePath::ObserveOnly)
        return "Observe";

    if (pausedReason != reflex2::WarpPauseReason::None)
        return "Paused";

    return "Inactive";
}

void RetryInit()
{
    if (g_ngxShuttingDown.load(std::memory_order_acquire))
        return;
    std::scoped_lock lock(g_bridgeMutex);
    g_engineInitialized.store(false, std::memory_order_seq_cst);
    waitForInFlightEngineCallsLocked();
    engine().shutdown();
    Reflex2Dx11Bridge::Shutdown();
    Reflex2Dx11Bridge::ResetFailureState();
    g_initializedDevice.store(nullptr, std::memory_order_release);
    g_usingDx11Bridge.store(false, std::memory_order_release);
    g_initAttempted.store(false, std::memory_order_release);
    g_waitingForNgx.store(false, std::memory_order_release);
    g_lastDx11UpscalerCaptureTickMs.store(0, std::memory_order_release);
    resetInitRetryState();
    g_loggedWaitingForNgx = false;
    g_loggedFirstWarp = false;
}

void RenderMenu(Config* config, float menuResScale)
{
    if (!config)
        return;

    const float menuScale = (menuResScale > 0.0f) ? menuResScale : 1.0f;
    const auto& state = State::Instance();

    ImGui::Spacing();
    if (auto header = ScopedCollapsingHeader("Reflex 2 Frame Warp"); header.IsHeaderOpen())
    {
        ScopedIndent indent {};

        const float sectionWidth = MenuLayout::StatusWrapWidth(menuScale);
        const float toggleGap = ImGui::GetStyle().ItemSpacing.x;
        const float toggleWidth = (sectionWidth - toggleGap) * 0.5f;
        const float toggleRight = ImGui::GetCursorPosX() + toggleWidth + toggleGap;
        const float sliderWidth = 220.0f * menuScale;

        bool enabled = config->Reflex2FrameWarp.value_or_default();
        const bool runtimeAvailable = IsRuntimeAvailable();
        const bool waitingForNgx = g_waitingForNgx.load(std::memory_order_acquire);
        const bool slV2D3D12Seen = g_slV2D3D12Seen.load(std::memory_order_acquire);
        const bool slHooksAttached = g_slHooksAttached.load(std::memory_order_acquire);
        const bool sawUpscalerInputs = g_sawUpscalerInputs.load(std::memory_order_acquire);
        const bool engineInit = g_engineInitialized.load(std::memory_order_acquire);
        const bool initAttempted = g_initAttempted.load(std::memory_order_acquire);
        reflex2::WarpStatus st {};
        if (ScopedEngineCall guard {}; guard)
            st = engine().status();
        else if (initAttempted)
        {
            std::scoped_lock lock(g_bridgeMutex);
            st = engine().status();
        }
        const auto drawAmber = [&](const char* fmt, ...)
        {
            const auto textColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(textColor.x, textColor.y * 0.8f, 0.0f, textColor.w));
            ScopedReflex2StatusWrap wrap { menuScale };
            va_list args;
            va_start(args, fmt);
            ImGui::TextV(fmt, args);
            va_end(args);
            ImGui::PopStyleColor();
        };
        const auto drawPauseReason = [&](const reflex2::WarpStatus& s)
        {
            switch (s.pausedReason)
            {
            case reflex2::WarpPauseReason::NoPresentMarkers:
                drawAmber("Waiting for Streamline present markers (ePresentStart).");
                break;
            case reflex2::WarpPauseReason::NoDepthBuffer:
                if (s.hasCamera && !s.hasDepth)
                    drawAmber("Camera received, but this game provides no Streamline depth buffer (enable DLSS-G or "
                              "wait for gameplay).");
                else
                    drawAmber("Waiting for depth buffer.");
                break;
            case reflex2::WarpPauseReason::CalibratingSensitivity:
                drawAmber("Calibrating mouse sensitivity (move the mouse horizontally and vertically).");
                break;
            case reflex2::WarpPauseReason::NoLiveMouse:
                drawAmber("Waiting for live raw mouse input (buffered input games are paused in FG mode).");
                break;
            case reflex2::WarpPauseReason::CameraStillDuringMouse:
                Reflex2StatusTextDisabledWrapped(menuScale, "Paused: camera still while mouse moved (menu/dialogue).");
                break;
            default:
                break;
            }
        };

        if (!runtimeAvailable)
        {
            drawAmber("nvngx_latewarp.dll not found next to the game EXE or OptiScaler DLL. "
                      "Place your own copy there and click Rescan (or restart).");
            if (ImGui::SmallButton("Rescan"))
                RefreshRuntimeAvailability();
        }
        else if (!enabled)
        {
            ImGui::TextDisabled("Frame Warp off.");
            if (st.nativeTurnLatencyMs > 0.1f)
                ImGui::TextDisabled("Turn-to-GPU: %.1f ms (native %.1f ms)", st.turnLatencyMs, st.nativeTurnLatencyMs);
        }
        else if (areStreamlineHooksMissing(state.externalFrameGeneration, slV2D3D12Seen, slHooksAttached,
                                           sawUpscalerInputs))
        {
            drawAmber("Restart the game to finish enabling Frame Warp.");
        }
        else if (IsDx11BridgeFailed())
        {
            drawAmber("DX11 interop failed (click Retry)");
            if (ImGui::SmallButton("Retry"))
                RetryInit();
        }
        else if (waitingForNgx)
        {
            drawAmber("Waiting for NGX D3D12 session...");
        }
        else if (!engineInit && !initAttempted)
        {
            if (state.swapchainApi == API::Vulkan)
                drawAmber("Unsupported on Vulkan (D3D12 / D3D11 with upscaler only).");
            else if (state.swapchainApi == API::DX11 && !sawUpscalerInputs)
                drawAmber("Waiting for DX11 upscaler inputs (enable an upscaler in-game)...");
            else
                drawAmber("Waiting for Present...");
        }
        else if (!st.ngxReady)
        {
            drawAmber("%s", st.statusText.empty() ? "Waiting for Present..." : st.statusText.c_str());
            if (ImGui::SmallButton("Retry"))
                RetryInit();
        }
        else if (st.warpedFrames > 0)
        {
            if (st.detectedFgMultiplier > 1)
            {
                Reflex2StatusTextWrapped(menuScale, "Active - %ux%u (FG %ux%s%s%s%s%s) | %llu warped / %llu skipped",
                                         st.outputWidth, st.outputHeight, st.detectedFgMultiplier,
                                         st.hudlessActive ? ", HUD-less" : "", st.gunMaskActive ? ", gun mask" : "",
                                         st.charMaskActive ? ", char mask" : "", st.mirrorEdgePadActive ? ", pad" : "",
                                         st.drawAheadActive ? ", lead" : "",
                                         static_cast<unsigned long long>(st.warpedFrames),
                                         static_cast<unsigned long long>(st.skippedFrames));
            }
            else
            {
                const char* camMode = g_usingDx11Bridge.load(std::memory_order_relaxed)
                                          ? "DX11->DX12, MV"
                                          : (st.usingUniversalCamera ? "MV" : "SL");
                const char* hudMode = st.hudlessActive ? "HUD-less" : (st.temporalHudActive ? "auto HUD" : "base");
                Reflex2StatusTextWrapped(menuScale, "Active - %ux%u (%s, %s%s%s%s%s) | %llu warped / %llu skipped",
                                         st.outputWidth, st.outputHeight, camMode, hudMode,
                                         st.gunMaskActive ? ", gun mask" : "", st.charMaskActive ? ", char mask" : "",
                                         st.mirrorEdgePadActive ? ", pad" : "", st.drawAheadActive ? ", lead" : "",
                                         static_cast<unsigned long long>(st.warpedFrames),
                                         static_cast<unsigned long long>(st.skippedFrames));
            }
            if (st.nativeTurnLatencyMs > 0.1f)
                ImGui::TextDisabled("Turn-to-GPU: %.1f ms (native %.1f ms)", st.turnLatencyMs, st.nativeTurnLatencyMs);
            Reflex2StatusTextDisabledWrapped(
                menuScale, "Sens: %.4f H (%s) / %.4f V (%s) deg/cnt | Last: %.2f, %.2f deg", st.measuredYawDegPerCount,
                st.yawTrusted ? "locked" : "calibrating", st.measuredPitchDegPerCount,
                st.pitchTrusted ? "locked" : "calibrating", st.lastYawDeltaDeg, st.lastPitchDeltaDeg);
            if (st.pausedReason == reflex2::WarpPauseReason::NoPresentMarkers ||
                st.pausedReason == reflex2::WarpPauseReason::NoDepthBuffer ||
                st.pausedReason == reflex2::WarpPauseReason::CalibratingSensitivity ||
                st.pausedReason == reflex2::WarpPauseReason::NoLiveMouse)
            {
                drawPauseReason(st);
            }
        }
        else if (st.pausedReason == reflex2::WarpPauseReason::NoPresentMarkers ||
                 st.pausedReason == reflex2::WarpPauseReason::NoDepthBuffer ||
                 st.pausedReason == reflex2::WarpPauseReason::CalibratingSensitivity ||
                 st.pausedReason == reflex2::WarpPauseReason::NoLiveMouse ||
                 st.pausedReason == reflex2::WarpPauseReason::CameraStillDuringMouse)
        {
            drawPauseReason(st);
            Reflex2StatusTextDisabledWrapped(menuScale, "Skipped: %llu",
                                             static_cast<unsigned long long>(st.skippedFrames));
        }
        else
        {
            Reflex2StatusTextWrapped(menuScale, "Waiting for camera and depth (skipped: %llu).",
                                     static_cast<unsigned long long>(st.skippedFrames));
        }

        if (runtimeAvailable)
        {
            const char* inputPathLabel = GetInputPathLabel(enabled ? st.pausedReason : reflex2::WarpPauseReason::None);
            Reflex2StatusTextDisabledWrapped(menuScale, "Input path: %s", inputPathLabel);
            if (ImGui::SmallButton("Reset Mouse Hook"))
                OptiInput::ResetReflex2MouseHook();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Restores the original raw mouse registration and clears the buffered-input latch "
                                  "so Reflex 2 can re-attach when gameplay resumes.");
        }

        const bool disableEnableToggle = !runtimeAvailable && !enabled;
        ImGui::BeginDisabled(disableEnableToggle);
        if (checkboxWrapped("Enable Frame Warp", &enabled, toggleWidth, disableEnableToggle))
        {
            config->Reflex2FrameWarp = enabled;
            SetFrameWarpEnabledHint(enabled);
            if (!enabled)
                OptiInput::RestoreReflex2OriginalMouseRegistration();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Runs NVIDIA Reflex 2 Frame Warp (nvngx_latewarp.dll) in-place before Present.\n"
                              "Enable in OptiScaler.ini ([Reflex2] FrameWarp=true) before launch if Streamline was "
                              "not hooked at startup.");

        const bool disableControls = !runtimeAvailable;
        ImGui::BeginDisabled(disableControls);

        bool autoSens = config->Reflex2AutoSensitivity.value_or_default();
        ImGui::SameLine(toggleRight);
        if (checkboxWrapped("Auto Sensitivity", &autoSens, toggleWidth, disableControls))
            config->Reflex2AutoSensitivity = autoSens;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Measure mouse degrees-per-count from camera motion.");

        bool pauseMenu = config->Reflex2SkipWhenCameraStill.value_or_default();
        if (checkboxWrapped("Pause in Menus", &pauseMenu, toggleWidth, disableControls))
            config->Reflex2SkipWhenCameraStill = pauseMenu;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Pause warping when mouse moves while camera stays still.");

        bool useHudless = config->Reflex2UseHudless.value_or_default();
        ImGui::SameLine(toggleRight);
        if (checkboxWrapped("Preserve HUD (HUD-less)", &useHudless, toggleWidth, disableControls))
            config->Reflex2UseHudless = useHudless;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Separate static HUD from Streamline HUD-less buffers so crosshairs and UI do not warp.");

        const bool nonDlssgFgOutput = state.activeFgOutput == FGOutput::XeFG || state.activeFgOutput == FGOutput::FSRFG;
        const bool optiInterceptsDlssg = state.activeFgInput == FGInput::DLSSG;
        const bool canSuppressFg = Reflex2ExternalPolicy::CanSuppressFgFor1xHudless(
            state.externalFrameGeneration, nonDlssgFgOutput, optiInterceptsDlssg);
        const bool disableSuppressFg = disableControls || !canSuppressFg;
        bool forceHudless1x = config->Reflex2ForceHudlessIn1x.value_or_default();
        ImGui::BeginDisabled(disableSuppressFg);
        if (checkboxWrapped("1x HUD-less (Suppress FG)", &forceHudless1x, toggleWidth, disableSuppressFg))
            config->Reflex2ForceHudlessIn1x = forceHudless1x;
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            if (state.externalFrameGeneration)
                ImGui::SetTooltip("Unavailable in External FG mode: OptiScaler does not rewrite DLSS-G options.");
            else if (nonDlssgFgOutput || optiInterceptsDlssg)
                ImGui::SetTooltip("Unavailable when OptiScaler routes DLSS-G to XeFG or FSR FG.");
            else
                ImGui::SetTooltip("Keep DLSS FG on in-game while suppressing frame generation so the game continues "
                                  "submitting HUD-less frames for locked HUD in 1x mode. Uncheck to use FG normally.");
        }

        bool edgeBlur = config->Reflex2EdgeBlur.value_or_default();
        ImGui::SameLine(toggleRight);
        if (checkboxWrapped("Edge Blur", &edgeBlur, toggleWidth, disableControls))
            config->Reflex2EdgeBlur = edgeBlur;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Soften exposed/inpainted strips at the screen edges during fast turns.");

        bool autoStaticHud = config->Reflex2AutoStaticHud.value_or_default();
        if (checkboxWrapped("Auto Static HUD (1x)", &autoStaticHud, toggleWidth, disableControls))
            config->Reflex2AutoStaticHud = autoStaticHud;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Temporally detect and lock screen-static HUD pixels via NoWarpMask in steady 1x "
                              "mode when Streamline HUD-less buffers are unavailable (such as External FG mode).");

        bool charMask = config->Reflex2ThirdPersonCharMask.value_or_default();
        ImGui::SameLine(toggleRight);
        if (checkboxWrapped("3rd-Person Char Mask", &charMask, toggleWidth, disableControls))
            config->Reflex2ThirdPersonCharMask = charMask;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Protects the foreground 3rd-person character around the camera pivot using depth "
                              "silhouette probing and motion-vector residuals via NoWarpMask.");
        if (charMask && st.detectedPivotMeters > 0.1f)
            Reflex2StatusTextDisabledWrapped(menuScale, "Detected orbit pivot: %.2f m", st.detectedPivotMeters);

        if (state.externalFrameGeneration && runtimeAvailable)
        {
            Reflex2StatusTextDisabledWrapped(
                menuScale, "Note: Only '1x HUD-less (Suppress FG)' is unavailable in External FG mode.");
        }

        ImGui::SetNextItemWidth(sliderWidth);
        if (float lr = config->Reflex2LatencyReduction.value_or_default();
            ImGui::SliderFloat("Latency Reduction", &lr, 0.0f, 1.0f, "%.2f"))
            config->Reflex2LatencyReduction = lr;

        ImGui::SetNextItemWidth(sliderWidth);
        float delayMs = config->Reflex2InputDelayMs.value_or_default();
        if (ImGui::SliderFloat("Input Delay", &delayMs, 0.0f, 30.0f, "%.0f ms"))
            config->Reflex2InputDelayMs = delayMs;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Add artificial mouse sample delay to reduce edge smearing and camera floatiness.");
        if (delayMs > 0.5f && st.lastAnchorAgeMs > 0.1f)
        {
            const float headroomMs = st.lastAnchorAgeMs - delayMs;
            if (headroomMs <= 0.5f)
            {
                const auto textColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(textColor.x, textColor.y * 0.8f, 0.0f, textColor.w));
                Reflex2StatusTextWrapped(menuScale, "Delay >= %.1f ms anchor age (warp idle)", st.lastAnchorAgeMs);
                ImGui::PopStyleColor();
            }
            else
            {
                Reflex2StatusTextDisabledWrapped(menuScale, "Warp headroom: %.1f ms (anchor age %.1f ms)", headroomMs,
                                                 st.lastAnchorAgeMs);
            }
        }

        ImGui::SetNextItemWidth(sliderWidth);
        if (float gunDist = config->Reflex2GunMaskDistanceMeters.value_or_default();
            ImGui::SliderFloat("Gun Mask Depth", &gunDist, 0.0f, 2.0f, "%.2f m"))
            config->Reflex2GunMaskDistanceMeters = gunDist;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Exclude first-person weapons/hands nearer than this distance (set 0.00 m for "
                              "3rd-person games). Increase for long rifle barrels.");

        ImGui::SetNextItemWidth(sliderWidth);
        if (int padPx = config->Reflex2MirrorEdgePadPx.value_or_default();
            ImGui::SliderInt("Mirrored Edge Pad", &padPx, 0, 128, "%d px"))
        {
            padPx = ((padPx + 4) / 8) * 8;
            config->Reflex2MirrorEdgePadPx = std::clamp(padPx, 0, 128);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Pads colour and depth with mirrored borders before Frame Warp so edges do not tear "
                              "or smear (~25 MB VRAM when enabled, no FOV crop). Overrides Edge Blur while active.");

        ImGui::SetNextItemWidth(sliderWidth);
        if (float overscanPct = config->Reflex2OverscanZoomIn.value_or_default() * 100.0f;
            ImGui::SliderFloat("Edge Overscan", &overscanPct, 0.0f, 15.0f, "%.0f%%"))
            config->Reflex2OverscanZoomIn = overscanPct * 0.01f;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Slightly zooms in the aimed view so Frame Warp pulls real rendered pixels from "
                              "the outer margin instead of smearing edges (0%% = off). With 1x HUD-less enabled, "
                              "the HUD stays un-zoomed. Bump in-game FOV slightly to compensate.");

        ImGui::SetNextItemWidth(sliderWidth);
        if (float maxAng = config->Reflex2MaxAngleDeg.value_or_default();
            ImGui::SliderFloat("Max Warp Angle", &maxAng, 1.0f, 30.0f, "%.1f deg"))
            config->Reflex2MaxAngleDeg = maxAng;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Caps the per-frame warp angle. 1.5-1.9 deg stays inside Latewarp's cleanest kernel "
                              "(recommended for 3rd-person games). 10-20 deg suits fast 1st-person flicks.");

        ImGui::SetNextItemWidth(sliderWidth);
        if (float drawAhead = config->Reflex2DrawAhead.value_or_default();
            ImGui::SliderFloat("Draw Ahead", &drawAhead, 0.0f, 1.5f, "%.2f"))
            config->Reflex2DrawAhead = drawAhead;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Experimental (offline single-player only). Predicts hand velocity and braking in "
                              "Raw Input so the game renders closer to your aim and Latewarp only performs small "
                              "corrective warps (0.00 = off).");

        if (ImGui::TreeNode("Advanced / Debug"))
        {
            bool fovScaled = config->Reflex2FovScaledMaxAngle.value_or_default();
            if (checkboxWrapped("FOV-Scaled Max Angle", &fovScaled, toggleWidth, disableControls))
                config->Reflex2FovScaledMaxAngle = fovScaled;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Scales Max Warp Angle by horizontal FOV relative to 90 deg so narrow-FOV "
                                  "games do not over-shift the screen.");

            bool daVert = config->Reflex2DrawAheadVertical.value_or_default();
            ImGui::SameLine(toggleRight);
            if (checkboxWrapped("Draw Ahead Vertical", &daVert, toggleWidth, disableControls))
                config->Reflex2DrawAheadVertical = daVert;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Enable vertical pitch prediction for Draw Ahead (off by default to avoid bounce "
                                  "at pitch clamps).");

            bool showTelemetry = config->Reflex2ShowOverlayTelemetry.value_or_default();
            if (checkboxWrapped("Overlay Telemetry Line", &showTelemetry, toggleWidth, disableControls))
                config->Reflex2ShowOverlayTelemetry = showTelemetry;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Show a compact Reflex 2 status, latency, warp/skip, and input-path line inside the "
                                  "FPS overlay when Frame Warp is active.");

            ImGui::SetNextItemWidth(sliderWidth);
            if (float pivot = config->Reflex2ThirdPersonPivotMeters.value_or_default();
                ImGui::SliderFloat("3rd-Person Pivot (Auto=0)", &pivot, 0.0f, 10.0f, "%.2f m"))
                config->Reflex2ThirdPersonPivotMeters = pivot;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Override orbit pivot distance in meters for 3rd-Person Char Mask (0 = auto).");
            static constexpr const char* kCameraSourceItems[] = { "Auto", "Streamline Only", "Universal (MV)" };
            int camSource = config->Reflex2CameraSource.value_or_default();
            if (camSource < 0 || camSource > 2)
                camSource = 0;
            ImGui::SetNextItemWidth(sliderWidth);
            if (ImGui::Combo("Camera Source", &camSource, kCameraSourceItems, IM_ARRAYSIZE(kCameraSourceItems)))
                config->Reflex2CameraSource = camSource;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Auto prefers Streamline constants when present and falls back to DX12 upscaler "
                                  "depth and motion vectors for non-Streamline games.");

            ImGui::SetNextItemWidth(sliderWidth);
            if (float manualFov = config->Reflex2ManualFovDeg.value_or_default();
                ImGui::SliderFloat("Vertical FOV (Auto=0)", &manualFov, 0.0f, 120.0f, "%.0f deg"))
                config->Reflex2ManualFovDeg = manualFov;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Override vertical FOV in Universal mode (0 = auto from game/upscaler or 60 deg).");

            if (!config->Reflex2AutoSensitivity.value_or_default())
            {
                ImGui::SetNextItemWidth(sliderWidth);
                if (float sy = config->Reflex2ManualSensYaw.value_or_default();
                    ImGui::SliderFloat("Manual Yaw Sens", &sy, 0.005f, 0.5f, "%.4f deg/cnt"))
                    config->Reflex2ManualSensYaw = sy;
                ImGui::SetNextItemWidth(sliderWidth);
                if (float sp = config->Reflex2ManualSensPitch.value_or_default();
                    ImGui::SliderFloat("Manual Pitch Sens", &sp, 0.005f, 0.5f, "%.4f deg/cnt"))
                    config->Reflex2ManualSensPitch = sp;
                bool invertY = config->Reflex2InvertY.value_or_default();
                if (checkboxWrapped("Invert Y", &invertY, toggleWidth, disableControls))
                    config->Reflex2InvertY = invertY;
            }

            static constexpr const char* kTimingItems[] = { "Auto", "Original (Burst)", "Spaced (Live)" };
            int timingMode = config->Reflex2FgTimingMode.value_or_default();
            if (timingMode < 0 || timingMode > 2)
                timingMode = 0;
            ImGui::SetNextItemWidth(sliderWidth);
            if (ImGui::Combo("FG Timing Mode", &timingMode, kTimingItems, IM_ARRAYSIZE(kTimingItems)))
                config->Reflex2FgTimingMode = timingMode;

            ImGui::SetNextItemWidth(sliderWidth);
            if (float blurStr = config->Reflex2EdgeBlurStrength.value_or_default();
                ImGui::SliderFloat("Edge Blur Strength", &blurStr, 0.1f, 1.5f, "%.2f"))
                config->Reflex2EdgeBlurStrength = blurStr;

            ImGui::SetNextItemWidth(sliderWidth);
            ImGui::SliderFloat("Zoom Out (Debug)", &g_debugZoomOut, 0.0f, 1.0f, "%.2f");
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Widens the aimed FOV inside Latewarp so warped frame edges are visible.\n"
                                  "For inspection only; resets to 0 on restart.");

            Reflex2StatusTextDisabledWrapped(menuScale,
                                             "Bind a quick toggle hotkey under Keybinds -> Reflex 2 Frame Warp.");
            ImGui::TreePop();
        }
        ImGui::EndDisabled();
    }
}

void BeginNgxShutdown()
{
    g_ngxShutdownDepth.fetch_add(1, std::memory_order_acq_rel);
    g_ngxShuttingDown.store(true, std::memory_order_release);
    Shutdown();
}

void EndNgxShutdown()
{
    if (g_ngxShutdownDepth.fetch_sub(1, std::memory_order_acq_rel) == 1)
        g_ngxShuttingDown.store(false, std::memory_order_release);
}

void Shutdown()
{
    OptiInput::RestoreReflex2OriginalMouseRegistration();
    std::scoped_lock lock(g_bridgeMutex);
    g_engineInitialized.store(false, std::memory_order_seq_cst);
    waitForInFlightEngineCallsLocked();
    engine().shutdown();
    Reflex2Dx11Bridge::Shutdown();
    g_ngxAllocateParams = nullptr;
    g_ngxDestroyParams = nullptr;
    g_ngxCreateFeature = nullptr;
    g_ngxEvaluateFeature = nullptr;
    g_ngxReleaseFeature = nullptr;
    g_initializedDevice.store(nullptr, std::memory_order_release);
    g_usingDx11Bridge.store(false, std::memory_order_release);
    g_initAttempted.store(false, std::memory_order_release);
    g_waitingForNgx.store(false, std::memory_order_release);
    g_lastDx11UpscalerCaptureTickMs.store(0, std::memory_order_release);
    resetInitRetryState();
    g_loggedWaitingForNgx = false;
    g_loggedFirstWarp = false;
    g_loggedFirstCamera = false;
    g_loggedFovMismatch = false;
    g_loggedFirstDepth = false;
    g_loggedFirstHudless = false;
    g_loggedFirstMouse = false;
    g_loggedFirstSimStart = false;
    g_loggedFirstSimEnd = false;
    g_loggedFirstPresentStart = false;
    g_loggedFirstUpscaler = false;
    g_loggedFirstReflexMarker = false;
    g_loggedXefgHintSeen = false;
    g_loggedXefgHintMissing = false;
    g_xefgActiveFramesWithoutHint = 0u;
    g_sawUpscalerInputs.store(false, std::memory_order_release);
    g_lastStreamlineMarkerTickMs.store(0, std::memory_order_release);
    g_lastStreamlineTokenTickMs.store(0, std::memory_order_release);
    g_lastStreamlineCameraTickMs.store(0, std::memory_order_release);
    g_lastStreamlineFrameToken.store(0, std::memory_order_release);
    g_lastStreamlinePresentToken.store(0, std::memory_order_release);
    g_lastObservedPresentFrameId.store(0, std::memory_order_release);
    g_prevObservedPresentFrameId.store(0, std::memory_order_release);
    g_xefgBurstCurFrameId.store(0, std::memory_order_release);
    g_lastDirectInputTickMs.store(0, std::memory_order_release);
    g_mouseEvents.store(0, std::memory_order_relaxed);
    g_arrivedMouseEvents.store(0, std::memory_order_relaxed);
    g_lastStatsLogTickMs = 0;
    g_debugZoomOut = 0.0f;
}

} // namespace Reflex2Bridge

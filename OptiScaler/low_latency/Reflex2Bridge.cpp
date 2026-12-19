#include <pch.h>

#include "Reflex2Bridge.h"

#include <Config.h>
#include <Logger.h>
#include <Util.h>
#include <menu/input/input_system.h>
#include <menu/menu_common.h>
#include <proxies/KernelBase_Proxy.h>
#include <proxies/NVNGX_Proxy.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_params.h>
#include <reflex2/framewarp_engine.h>
#include <reflex2/math.h>
#include <sl.h>

#include <dxgi1_4.h>
#include <imgui/imgui.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>

namespace Reflex2Bridge
{

namespace
{

constexpr unsigned long long kLatewarpAppId = 231313132ull;

std::mutex g_bridgeMutex;
reflex2::FrameWarpEngine g_engine;
bool g_initAttempted = false;
bool g_loggedFirstWarp = false;
bool g_loggedFirstCamera = false;
bool g_loggedFirstDepth = false;
bool g_loggedFirstHudless = false;
bool g_loggedFirstMouse = false;
bool g_loggedFirstSimStart = false;
bool g_loggedFirstPresentStart = false;
std::atomic<uint64_t> g_mouseEvents { 0 };
std::atomic<uint64_t> g_arrivedMouseEvents { 0 };
ULONGLONG g_lastStatsLogTickMs = 0;

PFN_D3D12_Init_Ext g_ngxInitExt = nullptr;
PFN_D3D12_AllocateParameters g_ngxAllocateParams = nullptr;
PFN_D3D12_DestroyParameters g_ngxDestroyParams = nullptr;
PFN_D3D12_CreateFeature g_ngxCreateFeature = nullptr;
PFN_D3D12_EvaluateFeature g_ngxEvaluateFeature = nullptr;
PFN_D3D12_ReleaseFeature g_ngxReleaseFeature = nullptr;

bool loadNgxEntryPoints()
{
    NVNGXProxy::InitNVNGX();
    HMODULE mod = NVNGXProxy::NVNGXModule();
    if (!mod)
    {
        LOG_ERROR("Reflex2: NVNGX module (_nvngx.dll) is not loaded");
        return false;
    }

    auto gp = KernelBaseProxy::GetProcAddress_();
    g_ngxInitExt = reinterpret_cast<PFN_D3D12_Init_Ext>(gp(mod, "NVSDK_NGX_D3D12_Init_Ext"));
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

uint32_t ngxInitCb(void*, ID3D12Device* device, const wchar_t* featureDir, const wchar_t* logDir)
{
    if (NVNGXProxy::IsDx12Inited())
    {
        LOG_INFO("Reflex2: reusing existing NGX D3D12 context");
        return static_cast<uint32_t>(NVSDK_NGX_Result_Success);
    }

    if (!g_ngxInitExt)
        return static_cast<uint32_t>(NVSDK_NGX_Result_Fail);

    std::vector<const wchar_t*> paths;
    const std::wstring exeDir = Util::ExePath().parent_path().wstring();
    const std::wstring dllDir = Util::DllPath().parent_path().wstring();
    if (featureDir && featureDir[0] != L'\0')
        paths.push_back(featureDir);
    if (!exeDir.empty() && (!featureDir || exeDir != featureDir))
        paths.push_back(exeDir.c_str());
    if (!dllDir.empty() && dllDir != exeDir && (!featureDir || dllDir != featureDir))
        paths.push_back(dllDir.c_str());

    NVSDK_NGX_FeatureCommonInfo common {};
    common.PathListInfo.Path = paths.empty() ? nullptr : paths.data();
    common.PathListInfo.Length = static_cast<unsigned int>(paths.size());
    common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;

    const wchar_t* safeLogDir = (logDir && logDir[0] != L'\0') ? logDir : exeDir.c_str();
    const NVSDK_NGX_Result res = g_ngxInitExt(kLatewarpAppId, safeLogDir, device, NVSDK_NGX_Version_API, &common);
    LOG_INFO("Reflex2: NVSDK_NGX_D3D12_Init_Ext result: 0x{:08X}", static_cast<uint32_t>(res));
    return static_cast<uint32_t>(res);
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

std::wstring findLatewarpDir()
{
    std::error_code ec;
    const auto exeDir = Util::ExePath().parent_path();
    if (std::filesystem::is_regular_file(exeDir / L"nvngx_latewarp.dll", ec))
        return exeDir.wstring();

    const auto dllDir = Util::DllPath().parent_path();
    if (std::filesystem::is_regular_file(dllDir / L"nvngx_latewarp.dll", ec))
        return dllDir.wstring();

    return exeDir.wstring();
}

void syncConfigToEngine()
{
    const auto* cfg = Config::Instance();
    reflex2::WarpConfig wc {};
    wc.enabled = cfg->Reflex2FrameWarp.value_or_default();
    wc.useHudless = cfg->Reflex2UseHudless.value_or_default();
    wc.latencyReduction = cfg->Reflex2LatencyReduction.value_or_default();
    wc.maxAngleDeg = cfg->Reflex2MaxAngleDeg.value_or_default();
    wc.autoSensitivity = cfg->Reflex2AutoSensitivity.value_or_default();
    wc.skipWhenCameraStill = cfg->Reflex2SkipWhenCameraStill.value_or_default();
    g_engine.setConfig(wc);
}

bool isFiniteVec3(const sl::float3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

bool checkboxWrapped(const char* label, bool* value, float width)
{
    ImGui::PushID(label);
    ImGui::BeginGroup();
    const float right = ImGui::GetCursorPosX() + width;
    bool changed = ImGui::Checkbox("##toggle", value);
    ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
    ImGui::PushTextWrapPos(right);
    ImGui::TextUnformatted(label);
    ImGui::PopTextWrapPos();
    if (ImGui::IsItemClicked())
    {
        *value = !*value;
        changed = true;
    }
    ImGui::EndGroup();
    ImGui::PopID();
    return changed;
}

} // namespace

bool IsD3D12Ready() { return g_engine.isInitialized(); }

void OnStreamlineConstants(const sl::Constants& values, uint32_t frameId)
{
    if (!Config::Instance()->Reflex2FrameWarp.value_or_default())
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
    cam.fovYRad = values.cameraFOV;
    cam.aspectRatio = values.cameraAspectRatio;
    cam.depthInverted =
        (values.depthInverted == sl::Boolean::eInvalid) ? true : (values.depthInverted == sl::Boolean::eTrue);
    cam.frameId = frameId;
    cam.valid = true;

    if (!g_loggedFirstCamera)
    {
        g_loggedFirstCamera = true;
        LOG_INFO("Reflex2: first Streamline camera received (frame={}, fov={:.2f} rad, depthInverted={})", frameId,
                 cam.fovYRad, cam.depthInverted);
    }

    g_engine.onStreamlineConstants(cam);
}

void OnRawMouseDelta(int32_t dx, int32_t dy)
{
    if ((dx == 0 && dy == 0) || !Config::Instance()->Reflex2FrameWarp.value_or_default())
        return;

    if (!g_loggedFirstMouse)
    {
        g_loggedFirstMouse = true;
        LOG_INFO("Reflex2: first host raw mouse delta observed ({}, {})", dx, dy);
    }

    g_mouseEvents.fetch_add(1, std::memory_order_relaxed);
    g_engine.onRawMouseDelta(dx, dy);
}

uint64_t OnRawMouseArrived(int32_t dx, int32_t dy)
{
    if ((dx == 0 && dy == 0) || !Config::Instance()->Reflex2FrameWarp.value_or_default())
        return g_engine.currentRawMouseSeq();

    if (!g_loggedFirstMouse)
    {
        g_loggedFirstMouse = true;
        LOG_INFO("Reflex2: first live raw mouse arrival observed ({}, {})", dx, dy);
    }

    g_arrivedMouseEvents.fetch_add(1, std::memory_order_relaxed);
    return g_engine.onRawMouseArrived(dx, dy);
}

void OnRawMouseConsumed(uint64_t seq)
{
    if (seq != 0)
        g_engine.onRawMouseConsumed(seq);
}

uint64_t CurrentRawMouseSeq() { return g_engine.currentRawMouseSeq(); }

void OnStreamlineTags(const sl::ResourceTag* tags, uint32_t numTags, uint32_t frameId,
                      ID3D12GraphicsCommandList* cmdList)
{
    if (!tags || numTags == 0 || !Config::Instance()->Reflex2FrameWarp.value_or_default())
        return;

    ID3D12Resource* depth = nullptr;
    uint32_t depthW = 0;
    uint32_t depthH = 0;
    uint32_t depthState = 0;
    uint32_t depthLifecycle = 0;
    uint32_t depthFmt = 0;
    ID3D12Resource* hudless = nullptr;
    uint32_t hudlessW = 0;
    uint32_t hudlessH = 0;
    uint32_t hudlessState = 0;
    uint32_t hudlessLifecycle = 0;
    uint32_t hudlessFmt = 0;

    for (uint32_t i = 0; i < numTags; ++i)
    {
        if (!tags[i].resource || !tags[i].resource->native)
            continue;

        if (tags[i].type == sl::kBufferTypeDepth)
        {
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
            depthState = (tags[i].resource->state != UINT_MAX) ? tags[i].resource->state : 0u;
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
            hudlessState = (tags[i].resource->state != UINT_MAX) ? tags[i].resource->state : 0u;
            hudlessLifecycle = static_cast<uint32_t>(tags[i].lifecycle);
        }
    }

    if (depth || hudless)
    {
        ID3D12GraphicsCommandList* safeCmdList = g_engine.isInitialized() ? cmdList : nullptr;
        if (depth && !g_loggedFirstDepth)
        {
            g_loggedFirstDepth = true;
            LOG_INFO(
                "Reflex2: first Streamline depth tag ({}x{}, format={}, state=0x{:X}, lifecycle={}, hasCmdList={})",
                depthW, depthH, depthFmt, depthState, depthLifecycle, safeCmdList != nullptr);
        }
        if (hudless && !g_loggedFirstHudless)
        {
            g_loggedFirstHudless = true;
            LOG_INFO(
                "Reflex2: first Streamline HUD-less tag ({}x{}, format={}, state=0x{:X}, lifecycle={}, hasCmdList={})",
                hudlessW, hudlessH, hudlessFmt, hudlessState, hudlessLifecycle, safeCmdList != nullptr);
        }
        g_engine.onStreamlineResources(depth, depthW, depthH, hudless, hudlessW, hudlessH, depthState, hudlessState,
                                       frameId, safeCmdList, depthLifecycle, hudlessLifecycle);
    }
}

void OnStreamlineEvaluate(uint32_t featureId, uint32_t frameId, ID3D12GraphicsCommandList* cmdList)
{
    if (!Config::Instance()->Reflex2FrameWarp.value_or_default() || !g_engine.isInitialized() || !cmdList)
        return;

    // 0 = kFeatureDLSS, 1001 = kFeatureDLSS_RR
    if (featureId == 0u || featureId == 1001u)
        g_engine.onStreamlineEvaluate(frameId, cmdList);
}

void OnStreamlineMarker(uint32_t marker, uint32_t frameId)
{
    if (!Config::Instance()->Reflex2FrameWarp.value_or_default())
        return;

    // 0 = eSimulationStart, 4 = ePresentStart
    if (marker == 0u)
    {
        if (!g_loggedFirstSimStart)
        {
            g_loggedFirstSimStart = true;
            LOG_INFO("Reflex2: first eSimulationStart marker received (frame={})", frameId);
        }
        g_engine.onSimulationStart(frameId);
    }
    else if (marker == 4u)
    {
        if (!g_loggedFirstPresentStart)
        {
            g_loggedFirstPresentStart = true;
            LOG_INFO("Reflex2: first ePresentStart marker received (frame={})", frameId);
        }
        g_engine.onPresentStart(frameId);
    }
}

void OnBeforePresent(IDXGISwapChain* pSwapChain, ID3D12CommandQueue* cq, uint32_t frameId)
{
    if (!Config::Instance()->Reflex2FrameWarp.value_or_default() || !pSwapChain || !cq)
        return;

    syncConfigToEngine();

    std::unique_lock lock(g_bridgeMutex);
    if (!g_initAttempted)
    {
        g_initAttempted = true;
        ID3D12Device* device = nullptr;
        if (SUCCEEDED(cq->GetDevice(IID_PPV_ARGS(&device))) && device)
        {
            if (loadNgxEntryPoints())
            {
                reflex2::NgxD3D12Callbacks cbs {};
                cbs.init = ngxInitCb;
                cbs.allocateParams = ngxAllocateParamsCb;
                cbs.destroyParams = ngxDestroyParamsCb;
                cbs.createFeature = ngxCreateFeatureCb;
                cbs.evaluateFeature = ngxEvaluateFeatureCb;
                cbs.releaseFeature = ngxReleaseFeatureCb;
                cbs.setUInt = ngxSetUIntCb;
                cbs.setVoidPtr = ngxSetVoidPtrCb;
                cbs.setResource = ngxSetResourceCb;

                const std::wstring dir = findLatewarpDir();
                const std::wstring logDir = (Util::ExePath().parent_path() / L"ngx_logs").wstring();
                const bool ok = g_engine.initialize(device, cbs, dir, logDir, false);
                const auto st = g_engine.status();
                if (ok)
                    LOG_INFO("Reflex2: FrameWarpEngine initialized (dir: {})", wstring_to_string(dir));
                else
                    LOG_ERROR("Reflex2: FrameWarpEngine init failed: {} (dir: {})", st.statusText,
                              wstring_to_string(dir));
            }
            device->Release();
        }
    }
    lock.unlock();

    if (g_engine.isInitialized())
        OptiInput::EnsureReflex2LiveMouseTakeover();

    IDXGISwapChain3* sc3 = nullptr;
    if (FAILED(pSwapChain->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3)
        return;

    ID3D12Resource* backbuffer = nullptr;
    const UINT bbIdx = sc3->GetCurrentBackBufferIndex();
    if (SUCCEEDED(sc3->GetBuffer(bbIdx, IID_PPV_ARGS(&backbuffer))) && backbuffer)
    {
        const bool warped = g_engine.onBeforePresent(cq, backbuffer, frameId);
        if (warped)
        {
            const auto st = g_engine.status();
            if (!g_loggedFirstWarp)
            {
                g_loggedFirstWarp = true;
                const auto bbDesc = backbuffer->GetDesc();
                LOG_INFO("Reflex2: first frame warped ({}x{}, format={}, hudless={}, gunMask={}, depthSnap={})",
                         st.outputWidth, st.outputHeight, static_cast<uint32_t>(bbDesc.Format), st.hudlessActive,
                         st.gunMaskActive, st.usingDepthSnapshot);
            }
            const ULONGLONG nowMs = GetTickCount64();
            if (nowMs - g_lastStatsLogTickMs >= 5000ull)
            {
                g_lastStatsLogTickMs = nowMs;
                LOG_INFO("Reflex2 stats: warped={}, skipped={} (ov={}, cam={}), fg={}x, fgTiming=(base={:.1f}ms, "
                         "span={:.1f}ms, earlier={:.1f}ms, age={:.1f}ms), hudless={}, gunMask={}, liveMouse={}, "
                         "sens=({:.4f} [{}], {:.4f} [{}]), lastWarp=({:.2f}, {:.2f}) deg, arrivedEvents={}, "
                         "mouseEvents={}",
                         st.warpedFrames, st.skippedFrames, st.overflowSkips, st.cameraSkips, st.detectedFgMultiplier,
                         st.fgBaseMs, st.fgSpanMs, st.lastEarlierMs, st.lastAnchorAgeMs, st.hudlessActive,
                         st.gunMaskActive, st.liveMouseActive, st.measuredYawDegPerCount,
                         st.yawTrusted ? "locked" : "calibrating", st.measuredPitchDegPerCount,
                         st.pitchTrusted ? "locked" : "calibrating", st.lastYawDeltaDeg, st.lastPitchDeltaDeg,
                         g_arrivedMouseEvents.load(std::memory_order_relaxed),
                         g_mouseEvents.load(std::memory_order_relaxed));
            }
        }
        backbuffer->Release();
    }
    sc3->Release();
}

reflex2::WarpStatus GetStatus() { return g_engine.status(); }

void RetryInit()
{
    std::scoped_lock lock(g_bridgeMutex);
    g_engine.shutdown();
    g_initAttempted = false;
    g_loggedFirstWarp = false;
}

void RenderMenu(Config* config, float)
{
    if (!config)
        return;

    ImGui::Spacing();
    if (auto header = ScopedCollapsingHeader("Reflex 2 Frame Warp"); header.IsHeaderOpen())
    {
        ScopedIndent indent {};

        const float toggleGap = ImGui::GetStyle().ItemSpacing.x;
        const float toggleWidth = (ImGui::GetContentRegionAvail().x - toggleGap) * 0.5f;
        const float toggleRight = ImGui::GetCursorPosX() + toggleWidth + toggleGap;

        bool enabled = config->Reflex2FrameWarp.value_or_default();
        const auto st = g_engine.status();

        if (!enabled)
        {
            ImGui::TextDisabled("Frame Warp off.");
        }
        else if (!st.ngxReady)
        {
            const auto textColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(textColor.x, textColor.y * 0.8f, 0.0f, textColor.w));
            ImGui::TextWrapped("%s", st.statusText.empty() ? "Waiting for D3D12 Present..." : st.statusText.c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine();
            if (ImGui::SmallButton("Retry"))
                RetryInit();
        }
        else if (st.warpedFrames > 0)
        {
            if (st.detectedFgMultiplier > 1)
            {
                ImGui::TextWrapped("Active - %ux%u (FG %ux%s%s) | %llu warped / %llu skipped", st.outputWidth,
                                   st.outputHeight, st.detectedFgMultiplier, st.hudlessActive ? ", HUD-less" : "",
                                   st.gunMaskActive ? ", gun mask" : "",
                                   static_cast<unsigned long long>(st.warpedFrames),
                                   static_cast<unsigned long long>(st.skippedFrames));
            }
            else
            {
                ImGui::TextWrapped("Active - %ux%u (%s%s) | %llu warped / %llu skipped", st.outputWidth,
                                   st.outputHeight, st.hudlessActive ? "HUD-less" : "base",
                                   st.gunMaskActive ? ", gun mask" : "",
                                   static_cast<unsigned long long>(st.warpedFrames),
                                   static_cast<unsigned long long>(st.skippedFrames));
            }
            ImGui::TextDisabled("Sens: %.4f H (%s) / %.4f V (%s) deg/cnt | Last: %.2f, %.2f deg",
                                st.measuredYawDegPerCount, st.yawTrusted ? "locked" : "calibrating",
                                st.measuredPitchDegPerCount, st.pitchTrusted ? "locked" : "calibrating",
                                st.lastYawDeltaDeg, st.lastPitchDeltaDeg);
        }
        else
        {
            ImGui::TextWrapped("Waiting for Streamline camera and depth (skipped: %llu).",
                               static_cast<unsigned long long>(st.skippedFrames));
        }

        if (checkboxWrapped("Enable Frame Warp", &enabled, toggleWidth))
            config->Reflex2FrameWarp = enabled;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Runs NVIDIA Reflex 2 Frame Warp (nvngx_latewarp.dll) in-place before Present.\n"
                              "Enable in OptiScaler.ini ([Reflex2] FrameWarp=true) before launch if Streamline was "
                              "not hooked at startup.");

        bool autoSens = config->Reflex2AutoSensitivity.value_or_default();
        ImGui::SameLine(toggleRight);
        if (checkboxWrapped("Auto Sensitivity", &autoSens, toggleWidth))
            config->Reflex2AutoSensitivity = autoSens;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Measure mouse degrees-per-count from camera motion.");

        bool pauseMenu = config->Reflex2SkipWhenCameraStill.value_or_default();
        if (checkboxWrapped("Pause in Menus", &pauseMenu, toggleWidth))
            config->Reflex2SkipWhenCameraStill = pauseMenu;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Pause warping when mouse moves while camera stays still.");

        bool useHudless = config->Reflex2UseHudless.value_or_default();
        ImGui::SameLine(toggleRight);
        if (checkboxWrapped("Preserve HUD (HUD-less)", &useHudless, toggleWidth))
            config->Reflex2UseHudless = useHudless;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Separate static HUD from Streamline HUD-less buffers so crosshairs and UI do not warp.");

        bool forceHudless1x = config->Reflex2ForceHudlessIn1x.value_or_default();
        if (checkboxWrapped("1x HUD-less (Suppress FG)", &forceHudless1x, toggleWidth))
            config->Reflex2ForceHudlessIn1x = forceHudless1x;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Keep DLSS FG on in-game while suppressing frame generation so the game continues "
                              "submitting HUD-less frames for locked HUD in 1x mode. Uncheck to use FG normally.");

        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.65f);
        if (float lr = config->Reflex2LatencyReduction.value_or_default();
            ImGui::SliderFloat("Latency Reduction", &lr, 0.0f, 1.0f, "%.2f"))
            config->Reflex2LatencyReduction = lr;

        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.65f);
        if (float maxAng = config->Reflex2MaxAngleDeg.value_or_default();
            ImGui::SliderFloat("Max Warp Angle", &maxAng, 2.0f, 30.0f, "%.1f deg"))
            config->Reflex2MaxAngleDeg = maxAng;
    }
}

void Shutdown()
{
    std::scoped_lock lock(g_bridgeMutex);
    g_engine.shutdown();
    g_initAttempted = false;
    g_loggedFirstWarp = false;
    g_loggedFirstCamera = false;
    g_loggedFirstDepth = false;
    g_loggedFirstHudless = false;
    g_loggedFirstMouse = false;
    g_loggedFirstSimStart = false;
    g_loggedFirstPresentStart = false;
    g_mouseEvents.store(0, std::memory_order_relaxed);
    g_arrivedMouseEvents.store(0, std::memory_order_relaxed);
    g_lastStatsLogTickMs = 0;
}

} // namespace Reflex2Bridge

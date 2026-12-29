#include "../OptiScaler/low_latency/Reflex2ExternalPolicy.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

// Verifies PR #71 review guarantees for Reflex 2 Frame Warp:
// 1. Reflex2ExternalPolicy truth table (observe-only External FG gate & 1x HUD-less FG suppression gate).
// 2. Streamline_Hooks.cpp:
//    - hookInterposerLogOnly attaches only slInit (no tag/constants/evaluate/feature hooks before slInit).
//    - hkslInit_logOnly records pref.renderAPI read-only and gates observe-only hooks via ShouldObserveExternalApi.
//    - All 5 *_reflex2Only hooks check renderApi == eD3D12 and forward caller arguments unchanged to o_*_reflex2Only.
//    - unhookInterposerLogOnly detaches *_reflex2Only (never o_slSetTag / o_slSetConstants / o_slSetTagForFrame).
//    - hkslDLSSGSetOptions gates Reflex2ForceHudlessIn1x via CanSuppressFgFor1xHudless (never XeFG / External FG).
// 3. Reflex2Bridge.cpp:
//    - No NVSDK_NGX_D3D12_Init_Ext or hardcoded 231313132 app ID; waits for NVNGXProxy::IsDx12Inited().
//    - Bounded menu widths via MenuLayout::StatusWrapWidth / StatusWrapPosX; no ImGui::TextWrapped or
//      GetContentRegionAvail-based toggle/slider widths.
// 4. input_system_raw.cpp:
//    - hkRegisterRawInputDevices and EnsureReflex2LiveMouseTakeover gated on Reflex2Bridge::IsD3D12Ready().
//    - hkGetRawInputBuffer returns early on empty polls and latches/restores only when result > 0 carries
//      RIM_TYPEMOUSE packets (for both takeover and observe-only registrations).
//
// Run from repository root:
//   g++ -std=c++20 -Wall -Wextra -Werror -o /tmp/reflex2_external_fg_unit tests/reflex2_external_fg_unit.cpp
//   /tmp/reflex2_external_fg_unit

static int g_failures = 0;

static void Check(bool condition, const std::string& label)
{
    std::printf("%s: %s\n", condition ? "PASS" : "FAIL", label.c_str());
    if (!condition)
        ++g_failures;
}

static std::string ReadSource(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static std::string FunctionBody(const std::string& source, const std::string& signature)
{
    const auto start = source.find(signature);
    if (start == std::string::npos)
        return {};
    const auto open = source.find('{', start);
    if (open == std::string::npos)
        return {};
    int depth = 0;
    for (size_t i = open; i < source.size(); ++i)
    {
        if (source[i] == '{')
            ++depth;
        else if (source[i] == '}' && --depth == 0)
            return source.substr(open, i - open + 1);
    }
    return {};
}

int main()
{
    using Reflex2ExternalPolicy::CanSuppressFgFor1xHudless;
    using Reflex2ExternalPolicy::ShouldObserveExternalApi;

    // 1. Policy truth table
    static_assert(ShouldObserveExternalApi(true, true, true));
    static_assert(!ShouldObserveExternalApi(false, true, true)); // D3D11 / Vulkan
    static_assert(!ShouldObserveExternalApi(true, false, true)); // DLL missing
    static_assert(!ShouldObserveExternalApi(true, true, false)); // Frame Warp off
    static_assert(!ShouldObserveExternalApi(false, false, false));

    static_assert(CanSuppressFgFor1xHudless(false, false, false)); // native DLSS-G / internal DLSS-G
    static_assert(!CanSuppressFgFor1xHudless(true, false, false)); // External FG
    static_assert(!CanSuppressFgFor1xHudless(false, true, false)); // XeFG / FSR FG output
    static_assert(!CanSuppressFgFor1xHudless(false, false, true)); // OptiScaler intercepts DLSS-G input

    Check(ShouldObserveExternalApi(true, true, true), "External observe gate allows D3D12 + DLL + enabled");
    Check(!ShouldObserveExternalApi(false, true, true), "External observe gate blocks D3D11/Vulkan");
    Check(!ShouldObserveExternalApi(true, false, true), "External observe gate blocks missing DLL");
    Check(!ShouldObserveExternalApi(true, true, false), "External observe gate blocks Frame Warp off");
    Check(CanSuppressFgFor1xHudless(false, false, false), "Suppress FG gate allows native/internal DLSS-G");
    Check(!CanSuppressFgFor1xHudless(true, false, false), "Suppress FG gate blocks External FG");
    Check(!CanSuppressFgFor1xHudless(false, true, false), "Suppress FG gate blocks XeFG/FSR FG output");
    Check(!CanSuppressFgFor1xHudless(false, false, true), "Suppress FG gate blocks OptiScaler DLSS-G input intercept");

    const auto root = std::filesystem::path(__FILE__).parent_path().parent_path();
    const std::string slHooks = ReadSource(root / "OptiScaler" / "hooks" / "Streamline_Hooks.cpp");
    const std::string bridge = ReadSource(root / "OptiScaler" / "low_latency" / "Reflex2Bridge.cpp");
    const std::string rawIn = ReadSource(root / "OptiScaler" / "menu" / "input" / "input_system_raw.cpp");
    const std::string ngxDx12 = ReadSource(root / "OptiScaler" / "inputs" / "NVNGX_DLSS_Dx12.cpp");
    const std::string pkgPs1 = ReadSource(root / "package_release.ps1");
    const std::string configH = ReadSource(root / "OptiScaler" / "Config.h");
    const std::string configCpp = ReadSource(root / "OptiScaler" / "Config.cpp");
    const std::string menuCommon = ReadSource(root / "OptiScaler" / "menu" / "menu_common.cpp");
    Check(!slHooks.empty() && !bridge.empty() && !rawIn.empty() && !ngxDx12.empty() && !pkgPs1.empty() &&
              !configH.empty() && !configCpp.empty() && !menuCommon.empty(),
          "source files loaded");

    // 2. Streamline_Hooks.cpp checks
    const std::string hookLogOnly = FunctionBody(slHooks, "void StreamlineHooks::hookInterposerLogOnly(");
    Check(!hookLogOnly.empty(), "hookInterposerLogOnly found");
    Check(hookLogOnly.find("hkslSetTag") == std::string::npos &&
              hookLogOnly.find("hkslSetConstants") == std::string::npos &&
              hookLogOnly.find("hkslEvaluateFeature") == std::string::npos &&
              hookLogOnly.find("hkslGetFeatureFunction") == std::string::npos,
          "hookInterposerLogOnly attaches only slInit (no extra hooks before slInit)");

    const std::string initLogOnly = FunctionBody(slHooks, "sl::Result StreamlineHooks::hkslInit_logOnly(");
    Check(!initLogOnly.empty(), "hkslInit_logOnly found");
    Check(initLogOnly.find("renderApi = pref.renderAPI;") != std::string::npos,
          "hkslInit_logOnly records pref.renderAPI read-only");
    Check(initLogOnly.find("Reflex2ExternalPolicy::ShouldObserveExternalApi(") != std::string::npos &&
              initLogOnly.find("renderApi == sl::RenderAPI::eD3D12") != std::string::npos &&
              initLogOnly.find("attachExternalReflex2ObserveHooks();") != std::string::npos,
          "hkslInit_logOnly attaches observe-only hooks only via ShouldObserveExternalApi for D3D12");

    const std::string setTagR2 = FunctionBody(slHooks, "sl::Result hkslSetTag_reflex2Only(");
    const std::string setTagFrameR2 = FunctionBody(slHooks, "sl::Result hkslSetTagForFrame_reflex2Only(");
    const std::string setConstR2 = FunctionBody(slHooks, "sl::Result hkslSetConstants_reflex2Only(");
    const std::string evalR2 = FunctionBody(slHooks, "sl::Result hkslEvaluateFeature_reflex2Only(");
    const std::string getFnR2 = FunctionBody(slHooks, "sl::Result hkslGetFeatureFunction_reflex2Only(");

    Check(!setTagR2.empty() && setTagR2.find("sl::RenderAPI::eD3D12") != std::string::npos &&
              setTagR2.find("loadReflex2OnlyFn(o_slSetTag_reflex2Only)") != std::string::npos &&
              setTagR2.find("return orig ? orig(viewport, tags, numTags, cmdBuffer) : sl::Result::eOk;") !=
                  std::string::npos,
          "hkslSetTag_reflex2Only atomically loads original, checks D3D12, and forwards args unchanged");
    Check(!setTagFrameR2.empty() && setTagFrameR2.find("sl::RenderAPI::eD3D12") != std::string::npos &&
              setTagFrameR2.find("loadReflex2OnlyFn(o_slSetTagForFrame_reflex2Only)") != std::string::npos &&
              setTagFrameR2.find("return orig ? orig(frame, viewport, resources, numResources, cmdBuffer) : "
                                 "sl::Result::eOk;") != std::string::npos,
          "hkslSetTagForFrame_reflex2Only atomically loads original, checks D3D12, and forwards args unchanged");
    Check(!setConstR2.empty() && setConstR2.find("sl::RenderAPI::eD3D12") != std::string::npos &&
              setConstR2.find("loadReflex2OnlyFn(o_slSetConstants_reflex2Only)") != std::string::npos &&
              setConstR2.find("return orig ? orig(values, frame, viewport) : sl::Result::eOk;") != std::string::npos,
          "hkslSetConstants_reflex2Only atomically loads original, checks D3D12, and forwards args unchanged");
    Check(!evalR2.empty() && evalR2.find("sl::RenderAPI::eD3D12") != std::string::npos &&
              evalR2.find("loadReflex2OnlyFn(o_slEvaluateFeature_reflex2Only)") != std::string::npos &&
              evalR2.find("return orig ? orig(feature, frame, inputs, numInputs, cmdBuffer) : sl::Result::eOk;") !=
                  std::string::npos,
          "hkslEvaluateFeature_reflex2Only atomically loads original, checks D3D12, and forwards args unchanged");
    Check(!getFnR2.empty() && getFnR2.find("sl::RenderAPI::eD3D12") != std::string::npos &&
              getFnR2.find("loadReflex2OnlyFn(o_slGetFeatureFunction_reflex2Only)") != std::string::npos &&
              getFnR2.find("orig(feature, functionName, function);") != std::string::npos,
          "hkslGetFeatureFunction_reflex2Only atomically loads original, checks D3D12, and forwards args unchanged");

    const std::string unhookLogOnly = FunctionBody(slHooks, "void StreamlineHooks::unhookInterposerLogOnly(");
    Check(!unhookLogOnly.empty() && unhookLogOnly.find("o_slSetTag_reflex2Only") != std::string::npos &&
              unhookLogOnly.find("DetourDetach(&(PVOID&) o_slSetTag,") == std::string::npos &&
              unhookLogOnly.find("DetourDetach(&(PVOID&) o_slSetConstants,") == std::string::npos &&
              unhookLogOnly.find("DetourDetach(&(PVOID&) o_slSetTagForFrame,") == std::string::npos &&
              unhookLogOnly.find("g_oReflex2_slPCLSetMarker.store(nullptr") == std::string::npos &&
              unhookLogOnly.find("g_oReflex2_slReflexSetMarker.store(nullptr") == std::string::npos,
          "unhookInterposerLogOnly detaches only *_reflex2Only hooks and preserves cached marker trampolines");

    const std::string dlssgOpts = FunctionBody(slHooks, "sl::Result StreamlineHooks::hkslDLSSGSetOptions(");
    Check(!dlssgOpts.empty() && dlssgOpts.find("o_slDLSSGSetOptions != nullptr") != std::string::npos &&
              dlssgOpts.find("Reflex2ExternalPolicy::CanSuppressFgFor1xHudless(") != std::string::npos &&
              dlssgOpts.find("FGOutput::XeFG") != std::string::npos &&
              dlssgOpts.find("FGOutput::FSRFG") != std::string::npos &&
              dlssgOpts.find("FGInput::DLSSG") != std::string::npos,
          "hkslDLSSGSetOptions gates ForceHudlessIn1x for native/internal DLSS-G only");

    // 3. Reflex2Bridge.cpp checks
    Check(bridge.find("NVSDK_NGX_D3D12_Init_Ext") == std::string::npos && bridge.find("231313132") == std::string::npos,
          "Reflex2Bridge does not call NVSDK_NGX_D3D12_Init_Ext or hardcode 231313132");
    Check(bridge.find("NVNGXProxy::IsDx12Inited()") != std::string::npos &&
              bridge.find("Waiting for NGX D3D12 session") != std::string::npos,
          "Reflex2Bridge waits for OptiScaler NGX D3D12 session");

    const std::string renderMenu = FunctionBody(bridge, "void RenderMenu(");
    Check(!renderMenu.empty() && renderMenu.find("ImGui::TextWrapped(") == std::string::npos &&
              renderMenu.find("GetContentRegionAvail") == std::string::npos &&
              renderMenu.find("MenuLayout::StatusWrapWidth(menuScale)") != std::string::npos,
          "Reflex2Bridge RenderMenu uses bounded MenuLayout widths (no TextWrapped/GetContentRegionAvail sizing)");
    Check(renderMenu.find("Reflex2ExternalPolicy::CanSuppressFgFor1xHudless(") != std::string::npos &&
              renderMenu.find("OptiInput::RestoreReflex2OriginalMouseRegistration()") != std::string::npos &&
              renderMenu.find("ImGui::SameLine();\n            if (ImGui::SmallButton(\"Retry\"))") ==
                  std::string::npos,
          "Reflex2Bridge RenderMenu gates ForceHudlessIn1x, restores mouse on toggle-off, and wraps Retry cleanly");

    const std::string shutdownFn = FunctionBody(bridge, "void Shutdown()");
    Check(!shutdownFn.empty() &&
              shutdownFn.find("OptiInput::RestoreReflex2OriginalMouseRegistration()") != std::string::npos,
          "Reflex2Bridge Shutdown restores original raw mouse registration");

    // 4. input_system_raw.cpp checks
    const std::string regRaw = FunctionBody(rawIn, "BOOL WINAPI hkRegisterRawInputDevices(");
    const std::string getBuf = FunctionBody(rawIn, "UINT WINAPI hkGetRawInputBuffer(");
    const std::string ensureTakeover = FunctionBody(rawIn, "void EnsureReflex2LiveMouseTakeover(");
    Check(!regRaw.empty() && regRaw.find("Reflex2Bridge::IsD3D12Ready()") != std::string::npos,
          "hkRegisterRawInputDevices gated on Reflex2Bridge::IsD3D12Ready()");
    Check(!ensureTakeover.empty() && ensureTakeover.find("Reflex2Bridge::IsD3D12Ready()") != std::string::npos,
          "EnsureReflex2LiveMouseTakeover gated on Reflex2Bridge::IsD3D12Ready()");
    const auto restorePos = getBuf.find("RestoreReflex2OriginalMouseRegistration()");
    const auto zeroReturnPos = getBuf.find("result == 0)");
    const auto mousePacketPos = getBuf.find("sawMousePacket = true;");
    const auto latchPos = getBuf.find("g_reflex2UsesBufferedInput.exchange(true");
    Check(!getBuf.empty() && zeroReturnPos != std::string::npos && mousePacketPos != std::string::npos &&
              latchPos != std::string::npos && restorePos != std::string::npos && zeroReturnPos < latchPos &&
              mousePacketPos < latchPos && latchPos < restorePos &&
              getBuf.find("if (current->header.dwType == RIM_TYPEMOUSE)") != std::string::npos &&
              getBuf.find("if (sawMousePacket)") != std::string::npos &&
              getBuf.find("g_reflex2ObserveOnly.load(std::memory_order_acquire)") != std::string::npos,
          "hkGetRawInputBuffer latches buffered input and restores registration (takeover + observe-only) only "
          "after a non-empty poll containing RIM_TYPEMOUSE packets");

    // 5. PR #71 round-2 review checks (NGX shutdown, leaked singleton, tag init guard, MIT license)
    const std::string shutdownDx12 = FunctionBody(ngxDx12, "static NVSDK_NGX_Result ShutdownDx12(");
    const auto r2GuardPos = shutdownDx12.find("Reflex2Bridge::ScopedNgxShutdown");
    const auto nvStopPos = shutdownDx12.find("NVNGXProxy::D3D12_Shutdown()");
    const auto setInitedFalsePos = shutdownDx12.find("NVNGXProxy::SetDx12Inited(false)");
    Check(!shutdownDx12.empty() && r2GuardPos != std::string::npos && nvStopPos != std::string::npos &&
              setInitedFalsePos != std::string::npos && r2GuardPos < nvStopPos && r2GuardPos < setInitedFalsePos,
          "ShutdownDx12 tears down Reflex 2 via ScopedNgxShutdown before stopping NGX");

    Check(bridge.find("new reflex2::FrameWarpEngine()") != std::string::npos &&
              bridge.find("reflex2::FrameWarpEngine g_engine;") == std::string::npos,
          "Reflex2Bridge uses a deliberately leaked heap FrameWarpEngine singleton");

    const std::string beginNgxShutdown = FunctionBody(bridge, "void BeginNgxShutdown()");
    const std::string onBeforePresent = FunctionBody(bridge, "void OnBeforePresent(");
    const std::string onStreamlineTags = FunctionBody(bridge, "void OnStreamlineTags(");
    Check(!beginNgxShutdown.empty() && beginNgxShutdown.find("g_ngxShuttingDown") != std::string::npos &&
              beginNgxShutdown.find("Shutdown();") != std::string::npos &&
              onBeforePresent.find("g_ngxShuttingDown") != std::string::npos,
          "Reflex2Bridge gates OnBeforePresent with g_ngxShuttingDown during NGX shutdown");
    Check(!onStreamlineTags.empty() && onStreamlineTags.find("g_engineInitialized.load") != std::string::npos,
          "Reflex2Bridge OnStreamlineTags gates on lock-free g_engineInitialized");

    Check(pkgPs1.find("'external/optiscaler-reflex2/LICENSE' = 'Licenses/optiscaler-reflex2_LICENSE.txt'") !=
              std::string::npos,
          "package_release.ps1 bundles optiscaler-reflex2 MIT LICENSE");

    // 6. Round-3 review checks (markers, non-External hook attachment, D3D11/VK guards,
    //    lock-free init, stats outside if(warped), restart/no-depth/no-marker/calibrating menu strings)
    const std::string hkslInit = FunctionBody(slHooks, "sl::Result StreamlineHooks::hkslInit(");
    const std::string hookInterposer = FunctionBody(slHooks, "void StreamlineHooks::hookInterposer(");
    const std::string getFeatureFn = FunctionBody(slHooks, "sl::Result StreamlineHooks::hkslGetFeatureFunction(");
    const std::string wrapMarker = FunctionBody(slHooks, "void wrapReflex2MarkerFunction(");
    const std::string reflexGetPlugin = FunctionBody(slHooks, "void* StreamlineHooks::hkreflex_slGetPluginFunction(");
    const std::string pclGetPlugin = FunctionBody(slHooks, "void* StreamlineHooks::hkpcl_slGetPluginFunction(");
    const std::string unhookInterposer = FunctionBody(slHooks, "void StreamlineHooks::unhookInterposer()");
    const std::string setConstants = FunctionBody(slHooks, "sl::Result StreamlineHooks::hkslSetConstants(");
    const std::string evalFeature = FunctionBody(slHooks, "sl::Result StreamlineHooks::hkslEvaluateFeature(");
    const std::string reflexSetMarker = FunctionBody(slHooks, "sl::Result StreamlineHooks::hkslReflexSetMarker(");
    const std::string pclSetMarker = FunctionBody(slHooks, "sl::Result StreamlineHooks::hkslPCLSetMarker(");
    const std::string loadMarkerFn = FunctionBody(slHooks, "PFnSlPCLSetMarkerReflex2 loadMarkerTarget(");
    const std::string storeMarkerFn = FunctionBody(slHooks, "bool tryStoreMarkerTarget(");

    Check(!hkslInit.empty() &&
              hkslInit.find("const bool isD3D12Compat = renderApi != sl::RenderAPI::eD3D11 && renderApi != "
                            "sl::RenderAPI::eVulkan;") != std::string::npos &&
              hkslInit.find("isD3D12Compat && g_reflex2NonExternalHooksAttached.load(std::memory_order_acquire)") !=
                  std::string::npos,
          "hkslInit gates hooksAttached on isD3D12Compat");
    Check(!hookInterposer.empty() && hookInterposer.find("reflex2RuntimePresent") != std::string::npos &&
              hookInterposer.find("Reflex2Bridge::SetStreamlineContext(true, reflex2Attached)") != std::string::npos &&
              hookInterposer.find("attachTagHooks") != std::string::npos &&
              hookInterposer.find("attachGetFeatureFn = attachFeatureMeta || reflex2RuntimePresent") !=
                  std::string::npos &&
              hookInterposer.find("attachTagHooks && attachGetFeatureFn") != std::string::npos &&
              hookInterposer.find("attachedSetTag = DetourAttach(&(PVOID&) o_slSetTag, hkslSetTag) == NO_ERROR") !=
                  std::string::npos &&
              hookInterposer.find("attachedSetTagForFrame =") != std::string::npos &&
              hookInterposer.find("DetourAttach(&(PVOID&) o_slSetTagForFrame, hkslSetTagForFrame) == NO_ERROR") !=
                  std::string::npos &&
              hookInterposer.find("attachedSetConstants = DetourAttach(&(PVOID&) o_slSetConstants, hkslSetConstants) "
                                  "== NO_ERROR") != std::string::npos &&
              hookInterposer.find("g_slSetTagAttached.store(attachedSetTag") != std::string::npos &&
              hookInterposer.find("g_slSetTagForFrameAttached.store(attachedSetTagForFrame") != std::string::npos &&
              hookInterposer.find("g_slSetConstantsAttached.store(attachedSetConstants") != std::string::npos &&
              hookInterposer.find("g_slGetFeatureFunctionAttached.store(attachedGetFeatureFn") != std::string::npos &&
              hookInterposer.find("(attachedSetTag || attachedSetTagForFrame) && attachedSetConstants &&") !=
                  std::string::npos &&
              hookInterposer.find("attachedGetFeatureFn;") != std::string::npos,
          "hookInterposer tracks DetourAttach flags and computes reflex2Attached from them");
    Check(!getFeatureFn.empty() &&
              getFeatureFn.find("if (hijackDlssg && !State::Instance().externalFrameGeneration") != std::string::npos &&
              getFeatureFn.find("if (hijackDlssg && feature == sl::kFeatureDLSS_G") != std::string::npos,
          "hkslGetFeatureFunction gates both DLSS-G hijack blocks on hijackDlssg");
    Check(!wrapMarker.empty() && wrapMarker.find("Reflex2FrameWarp.value_or_default()") == std::string::npos &&
              wrapMarker.find("StreamlineHooks::hkslPCLSetMarker") != std::string::npos &&
              wrapMarker.find("StreamlineHooks::hkslReflexSetMarker") != std::string::npos &&
              wrapMarker.find("compare_exchange_strong") != std::string::npos &&
              wrapMarker.find("expected == candidate") != std::string::npos &&
              slHooks.find("std::atomic<PFnSlPCLSetMarkerReflex2> g_oReflex2_slPCLSetMarker { nullptr };") !=
                  std::string::npos &&
              slHooks.find("std::atomic<PFnSlPCLSetMarkerReflex2> g_oReflex2_slReflexSetMarker { nullptr };") !=
                  std::string::npos,
          "wrapReflex2MarkerFunction uses atomic CAS and preserves existing target on conflict");
    Check(!reflexGetPlugin.empty() && reflexGetPlugin.find("o_slReflexSetMarker") != std::string::npos &&
              reflexGetPlugin.find("&hkslReflexSetMarker") != std::string::npos && !pclGetPlugin.empty() &&
              pclGetPlugin.find("Reflex2Bridge::IsRuntimeAvailable()") != std::string::npos,
          "hkreflex_slGetPluginFunction separates o_slReflexSetMarker and both plugin hooks check runtime");
    const auto unhookElsePos = unhookInterposer.find("else\n    {");
    const std::string unhookElse =
        unhookElsePos == std::string::npos ? std::string {} : unhookInterposer.substr(unhookElsePos);
    Check(
        !unhookInterposer.empty() && !unhookElse.empty() &&
            unhookInterposer.find("o_slSetTag && g_slSetTagAttached.load(std::memory_order_acquire)") !=
                std::string::npos &&
            unhookInterposer.find("o_slSetTagForFrame && "
                                  "g_slSetTagForFrameAttached.load(std::memory_order_acquire)") != std::string::npos &&
            unhookInterposer.find("o_slSetConstants && "
                                  "g_slSetConstantsAttached.load(std::memory_order_acquire)") != std::string::npos &&
            unhookInterposer.find("o_slGetFeatureFunction && "
                                  "g_slGetFeatureFunctionAttached.load(std::memory_order_acquire)") !=
                std::string::npos &&
            unhookInterposer.find("DetourDetach(&(PVOID&) o_slGetFeatureFunction, hkslGetFeatureFunction)") !=
                std::string::npos &&
            unhookElse.find("g_slSetTagAttached.store(false, std::memory_order_release)") != std::string::npos &&
            unhookElse.find("g_slSetTagForFrameAttached.store(false, std::memory_order_release)") !=
                std::string::npos &&
            unhookElse.find("g_slSetConstantsAttached.store(false, std::memory_order_release)") != std::string::npos &&
            unhookElse.find("g_slGetFeatureFunctionAttached.store(false, std::memory_order_release)") !=
                std::string::npos &&
            unhookElse.find("g_oReflex2_slPCLSetMarker.store(nullptr") == std::string::npos &&
            unhookElse.find("g_oReflex2_slReflexSetMarker.store(nullptr") == std::string::npos &&
            unhookElse.find("Reflex2Bridge::SetStreamlineContext(false, false)") != std::string::npos,
        "unhookInterposer guards tag/feature detaches, resets flags in else branch, and preserves marker trampolines");
    Check(!setConstants.empty() &&
              setConstants.find("State::Instance().activeFgInput == FGInput::NvngxFG ||") != std::string::npos &&
              setConstants.find("renderApi != sl::RenderAPI::eD3D11 && renderApi != sl::RenderAPI::eVulkan") !=
                  std::string::npos,
          "hkslSetConstants gates slFGInputs and Reflex2Bridge against non-D3D12 / non-FG calls");
    Check(!evalFeature.empty() &&
              evalFeature.find("renderApi != sl::RenderAPI::eD3D11 && renderApi != sl::RenderAPI::eVulkan && "
                               "Reflex2Bridge::IsD3D12Ready()") != std::string::npos,
          "hkslEvaluateFeature guards Reflex2Bridge::OnStreamlineEvaluate against D3D11/Vulkan");
    Check(!loadMarkerFn.empty() &&
              loadMarkerFn.find("std::atomic_ref<PFnSlPCLSetMarkerReflex2>(slot).load(std::memory_order_acquire)") !=
                  std::string::npos &&
              !storeMarkerFn.empty() &&
              storeMarkerFn.find("std::atomic_ref<PFnSlPCLSetMarkerReflex2>") != std::string::npos &&
              storeMarkerFn.find("compare_exchange_strong") != std::string::npos &&
              storeMarkerFn.find("expected == candidate") != std::string::npos &&
              storeMarkerFn.find("loggedConflict.exchange(true, std::memory_order_acq_rel)") != std::string::npos &&
              storeMarkerFn.find("LOG_WARN(") != std::string::npos,
          "loadMarkerTarget/tryStoreMarkerTarget use atomic_ref CAS and warn once on conflict");
    Check(!reflexGetPlugin.empty() && reflexGetPlugin.find("rawFn == nullptr") != std::string::npos &&
              reflexGetPlugin.find("rawFn == reinterpret_cast<void*>(&hkslReflexSetMarker)") != std::string::npos &&
              reflexGetPlugin.find("tryStoreMarkerTarget(o_slReflexSetMarker") != std::string::npos &&
              reflexGetPlugin.find("return rawFn;") != std::string::npos && !pclGetPlugin.empty() &&
              pclGetPlugin.find("rawFn == nullptr") != std::string::npos &&
              pclGetPlugin.find("rawFn == reinterpret_cast<void*>(&hkslPCLSetMarker)") != std::string::npos &&
              pclGetPlugin.find("tryStoreMarkerTarget(o_slPCLSetMarker") != std::string::npos &&
              pclGetPlugin.find("return rawFn;") != std::string::npos,
          "plugin marker hooks guard null/self pointers, use CAS updates, and leave conflicts unwrapped");
    Check(!reflexSetMarker.empty() &&
              reflexSetMarker.find("const auto orig = loadMarkerTarget(o_slReflexSetMarker);") != std::string::npos &&
              reflexSetMarker.find("return orig ? orig(marker, *newFramePointer) : sl::Result::eOk;") !=
                  std::string::npos &&
              reflexSetMarker.find("return orig ? orig(marker, frame) : sl::Result::eOk;") != std::string::npos,
          "hkslReflexSetMarker atomically loads and null-checks o_slReflexSetMarker in all call paths");
    Check(!pclSetMarker.empty() &&
              pclSetMarker.find("const auto orig = loadMarkerTarget(o_slPCLSetMarker);") != std::string::npos &&
              pclSetMarker.find("return orig ? orig(marker, *newFramePointer) : sl::Result::eOk;") !=
                  std::string::npos &&
              pclSetMarker.find("return orig ? orig(marker, frame) : sl::Result::eOk;") != std::string::npos &&
              pclSetMarker.find("o_slPCLSetMarker(") == std::string::npos,
          "hkslPCLSetMarker atomically loads and null-checks o_slPCLSetMarker in all call paths");

    Check(bridge.find("g_engineInitialized") != std::string::npos &&
              FunctionBody(bridge, "bool IsD3D12Ready()").find("g_engineInitialized.load") != std::string::npos,
          "Reflex2Bridge IsD3D12Ready uses lock-free g_engineInitialized atomic");
    Check(onBeforePresent.find("logWarpStatsIfNeeded(warped,") != std::string::npos &&
              bridge.find("if (warped && !g_loggedFirstWarp)") != std::string::npos &&
              bridge.find("Reflex2 stats: warped={}, skipped={} (dis={}, marker={}, depth={}, calib={}") !=
                  std::string::npos,
          "logWarpStatsIfNeeded runs outside if(warped) with all skip buckets");
    Check(renderMenu.find("Restart the game to finish enabling Frame Warp.") != std::string::npos &&
              renderMenu.find("Camera received, but this game provides no Streamline depth buffer") !=
                  std::string::npos &&
              renderMenu.find("Waiting for Streamline present markers (ePresentStart).") != std::string::npos &&
              renderMenu.find("Calibrating mouse sensitivity (move the mouse horizontally and vertically).") !=
                  std::string::npos &&
              renderMenu.find("Note: Only '1x HUD-less (Suppress FG)' is unavailable in External FG mode.") !=
                  std::string::npos,
          "RenderMenu exposes restart, no-depth, no-marker, calibrating, and External-note strings");

    const std::string onBeforePresentDx11 = FunctionBody(bridge, "void OnBeforePresentDx11(");
    auto overlayPausesDrawAheadSafely = [](const std::string& body)
    {
        const auto pos = body.find("if (MenuOverlayBase::IsVisible())");
        if (pos == std::string::npos)
            return false;
        const auto retPos = body.find("return;", pos);
        if (retPos == std::string::npos)
            return false;
        const std::string block = body.substr(pos, retPos - pos);
        return block.find("engine().onBeforePresent(") == std::string::npos &&
               block.find("g_engineInitialized.load(") != std::string::npos &&
               block.find("ScopedEngineCall guard {};") != std::string::npos &&
               block.find("engine().pauseDrawAhead();") != std::string::npos;
    };
    Check(!onBeforePresent.empty() && overlayPausesDrawAheadSafely(onBeforePresent) && !onBeforePresentDx11.empty() &&
              overlayPausesDrawAheadSafely(onBeforePresentDx11),
          "OnBeforePresent and OnBeforePresentDx11 call pauseDrawAhead safely and return when overlay is visible");

    // 7. PR B5 UX & telemetry checks
    const std::string resetHookFn = FunctionBody(rawIn, "void ResetReflex2MouseHook()");
    const std::string getPathFn = FunctionBody(rawIn, "Reflex2MousePath GetReflex2MousePath()");
    const std::string getInputLabel = FunctionBody(bridge, "const char* GetInputPathLabel(");
    Check(!resetHookFn.empty() && resetHookFn.find("g_reflex2UsesBufferedInput.store(false") != std::string::npos &&
              resetHookFn.find("RestoreReflex2OriginalMouseRegistration();") != std::string::npos &&
              !getPathFn.empty() && getPathFn.find("Reflex2MousePath::Buffered") != std::string::npos &&
              getPathFn.find("Reflex2MousePath::LiveTakeover") != std::string::npos &&
              getPathFn.find("Reflex2MousePath::ObserveOnly") != std::string::npos,
          "input_system_raw exposes GetReflex2MousePath and ResetReflex2MouseHook clearing buffered latch");
    Check(!getInputLabel.empty() && getInputLabel.find("\"Live\"") != std::string::npos &&
              getInputLabel.find("\"Observe\"") != std::string::npos &&
              getInputLabel.find("\"Buffered\"") != std::string::npos &&
              getInputLabel.find("\"DirectInput\"") != std::string::npos &&
              getInputLabel.find("\"Paused\"") != std::string::npos &&
              renderMenu.find("\"Input path: %s\"") != std::string::npos &&
              renderMenu.find("ImGui::SmallButton(\"Reset Mouse Hook\")") != std::string::npos &&
              renderMenu.find("OptiInput::ResetReflex2MouseHook();") != std::string::npos,
          "RenderMenu displays live input path status and Reset Mouse Hook button");
    Check(configH.find("CustomOptional<bool> Reflex2ShowOverlayTelemetry { false };") != std::string::npos &&
              configCpp.find("readBool(\"Reflex2\", \"ShowOverlayTelemetry\")") != std::string::npos &&
              configCpp.find("ini.SetValue(\"Reflex2\", \"ShowOverlayTelemetry\"") != std::string::npos &&
              configCpp.find("Reflex2Bridge::SetFrameWarpEnabledHint(Reflex2FrameWarp.value_or_default());") !=
                  std::string::npos,
          "Config adds opt-in Reflex2ShowOverlayTelemetry (default false) and syncs enabled hint on Reload");
    Check(menuCommon.find("config->Reflex2ShowOverlayTelemetry.value_or_default()") != std::string::npos &&
              menuCommon.find("Reflex2Bridge::GetInputPathLabel(r2Status.pausedReason)") != std::string::npos,
          "menu_common FPS overlay gates compact Reflex 2 telemetry line behind Reflex2ShowOverlayTelemetry");

    // 8. v0.7 Streamline sync, evaluate inputs[] tags, SetHostFrameGenActive paths, unhook/reload hardening, INI
    const std::string forwardEvalTags = FunctionBody(slHooks, "void forwardReflex2EvaluateInputTags(");
    const auto evalFwdPos = evalFeature.find("forwardReflex2EvaluateInputTags(");
    const auto evalCallPos = evalFeature.find("Reflex2Bridge::OnStreamlineEvaluate(");
    const auto evalR2FwdPos = evalR2.find("forwardReflex2EvaluateInputTags(");
    const auto evalR2CallPos = evalR2.find("Reflex2Bridge::OnStreamlineEvaluate(");
    Check(!forwardEvalTags.empty() &&
              forwardEvalTags.find("inputs[i]->structType != sl::ResourceTag::s_structType") != std::string::npos &&
              forwardEvalTags.find("sl::kBufferTypeDepth") != std::string::npos &&
              forwardEvalTags.find("sl::kBufferTypeHiResDepth") != std::string::npos &&
              forwardEvalTags.find("sl::kBufferTypeHUDLessColor") != std::string::npos &&
              forwardEvalTags.find("Reflex2Bridge::OnStreamlineTags(") != std::string::npos,
          "forwardReflex2EvaluateInputTags extracts Depth, HiResDepth, and HUDLessColor ResourceTags from inputs[]");
    Check(evalFwdPos != std::string::npos && evalCallPos != std::string::npos && evalFwdPos < evalCallPos &&
              evalFeature.find("!Reflex2Bridge::IsUsingDx11Bridge()") != std::string::npos &&
              evalR2FwdPos != std::string::npos && evalR2CallPos != std::string::npos && evalR2FwdPos < evalR2CallPos &&
              evalR2.find("!Reflex2Bridge::IsUsingDx11Bridge()") != std::string::npos &&
              evalR2.find("Reflex2Bridge::IsD3D12Ready()") != std::string::npos,
          "hkslEvaluateFeature and hkslEvaluateFeature_reflex2Only forward inputs[] ResourceTags before "
          "OnStreamlineEvaluate under D3D12 guards");

    const std::string syncOptiFg = FunctionBody(slHooks, "static void SyncOptiScalerHostFgActive(");
    Check(!dlssgOpts.empty() &&
              dlssgOpts.find("MayCallGameDlssg(o_slDLSSGSetOptions != nullptr)") != std::string::npos &&
              dlssgOpts.find("reflexFrameCount > 0") != std::string::npos &&
              dlssgOpts.find("sl::DLSSGMode::eDynamic") != std::string::npos &&
              dlssgOpts.find("SyncOptiScalerHostFgActive();") != std::string::npos && !syncOptiFg.empty() &&
              syncOptiFg.find("GameDlssgHasNoSay()") != std::string::npos &&
              syncOptiFg.find("FGInput::Upscaler") != std::string::npos &&
              syncOptiFg.find("Reflex2Bridge::SetHostFrameGenActive(active)") != std::string::npos &&
              setConstants.find("SyncOptiScalerHostFgActive();") != std::string::npos &&
              evalFeature.find("SyncOptiScalerHostFgActive();") != std::string::npos &&
              evalR2.find("feature == sl::kFeatureDLSS_G") != std::string::npos &&
              evalR2.find("Reflex2Bridge::SetHostFrameGenActive(true);") != std::string::npos &&
              evalR2.find("decayExternalDlssgHostFgIfStale();") != std::string::npos,
          "SetHostFrameGenActive covers eDynamic, XeMFG reflexFrameCount, GameDlssgHasNoSay/Upscaler, and External "
          "DLSS-G evaluate");

    const std::string unhookDlssg = FunctionBody(slHooks, "void StreamlineHooks::unhookDlssg(");
    const auto dlssgElsePos = unhookDlssg.find("else");
    const auto dlssgResetPos = unhookDlssg.find("o_dlssg_slGetPluginFunction = nullptr;");
    const std::string hookPcl = FunctionBody(slHooks, "void StreamlineHooks::hookPcl(");
    const std::string hookReflex = FunctionBody(slHooks, "void StreamlineHooks::hookReflex(");
    Check(!unhookDlssg.empty() && dlssgElsePos != std::string::npos && dlssgResetPos != std::string::npos &&
              dlssgElsePos < dlssgResetPos,
          "unhookDlssg clears o_dlssg_slGetPluginFunction only in else (success) branch");
    Check(hkslInit.find("clearReflex2InterposerMarkerTargets();") != std::string::npos &&
              hkslInit.find("clearMarkerSlot(o_slPCLSetMarker);") != std::string::npos &&
              hkslInit.find("clearMarkerSlot(o_slReflexSetMarker);") != std::string::npos &&
              initLogOnly.find("clearReflex2InterposerMarkerTargets();") != std::string::npos &&
              hookPcl.find("clearMarkerSlot(o_slPCLSetMarker);") != std::string::npos &&
              hookReflex.find("clearMarkerSlot(o_slReflexSetMarker);") != std::string::npos &&
              wrapMarker.find("isLoadedModuleAddress(") != std::string::npos &&
              storeMarkerFn.find("isLoadedModuleAddress(") != std::string::npos,
          "marker trampolines clear on SL re-init and plugin reload and recover from unloaded modules");
    Check(slHooks.find("std::atomic_ref<Fn>(slot).load(std::memory_order_acquire)") != std::string::npos &&
              slHooks.find("std::atomic_ref<Fn>(slot).store(value, std::memory_order_release)") != std::string::npos &&
              unhookLogOnly.find("storeReflex2OnlyFn<PFnSlSetTag>(o_slSetTag_reflex2Only, nullptr)") !=
                  std::string::npos,
          "o_sl*_reflex2Only function pointers use atomic load/store helpers");

    const std::string ini = ReadSource(root / "OptiScaler.ini");
    const auto r2IniPos = ini.find("[Reflex2]");
    const auto smIniPos = ini.find("[SmoothMotion]");
    Check(!ini.empty() && r2IniPos != std::string::npos && smIniPos != std::string::npos && r2IniPos < smIniPos &&
              ini.find("ShowOverlayTelemetry=auto") != std::string::npos &&
              ini.find("(D3D12 & DX11).") != std::string::npos &&
              ini.find("(D3D12 Streamline games only)") == std::string::npos,
          "OptiScaler.ini places [Reflex2] before [SmoothMotion], includes ShowOverlayTelemetry, and documents "
          "D3D12 & DX11");

    // 9. v0.7 Reflex2Bridge, Reflex2Dx11Bridge, and NVNGX_Proxy fixes
    const std::string dx11BridgeH = ReadSource(root / "OptiScaler" / "low_latency" / "Reflex2Dx11Bridge.h");
    const std::string dx11Bridge = ReadSource(root / "OptiScaler" / "low_latency" / "Reflex2Dx11Bridge.cpp");
    const std::string bridgeH = ReadSource(root / "OptiScaler" / "low_latency" / "Reflex2Bridge.h");
    const std::string ngxProxy = ReadSource(root / "OptiScaler" / "proxies" / "NVNGX_Proxy.h");
    Check(!dx11BridgeH.empty() && !dx11Bridge.empty() && !bridgeH.empty() && !ngxProxy.empty(),
          "v0.7 bridge/proxy source files loaded");

    const std::string onStreamlineEvaluate = FunctionBody(bridge, "void OnStreamlineEvaluate(");
    const auto tagsDx11GuardPos = onStreamlineTags.find("IsUsingDx11Bridge()");
    const auto tagsCastPos = onStreamlineTags.find("reinterpret_cast<ID3D12Resource*>");
    const auto evalDx11GuardPos = onStreamlineEvaluate.find("IsUsingDx11Bridge()");
    const auto evalCallEnginePos = onStreamlineEvaluate.find("engine().onStreamlineEvaluate(");
    Check(!onStreamlineTags.empty() && tagsDx11GuardPos != std::string::npos && tagsCastPos != std::string::npos &&
              tagsDx11GuardPos < tagsCastPos &&
              onStreamlineTags.find("State::Instance().swapchainApi == API::DX11") != std::string::npos &&
              onStreamlineTags.find("sl::kBufferTypeHiResDepth") != std::string::npos &&
              !onStreamlineEvaluate.empty() && evalDx11GuardPos != std::string::npos &&
              evalCallEnginePos != std::string::npos && evalDx11GuardPos < evalCallEnginePos &&
              onStreamlineEvaluate.find("State::Instance().swapchainApi == API::DX11") != std::string::npos,
          "OnStreamlineTags and OnStreamlineEvaluate guard against DX11/Vulkan before D3D12 casts and accept "
          "kBufferTypeHiResDepth fallback");

    const std::string syncUpscalerFg = FunctionBody(bridge, "void syncUpscalerFgActive()");
    Check(!syncUpscalerFg.empty() && syncUpscalerFg.find("FGInput::Upscaler") != std::string::npos &&
              syncUpscalerFg.find("FGOutput::NoFG") != std::string::npos &&
              syncUpscalerFg.find("fg->IsActive()") != std::string::npos &&
              syncUpscalerFg.find("!fg->IsPaused()") != std::string::npos &&
              syncUpscalerFg.find("!fg->IsPassthrough()") != std::string::npos &&
              syncUpscalerFg.find("SetHostFrameGenActive(active)") != std::string::npos &&
              onBeforePresent.find("syncUpscalerFgActive();") != std::string::npos,
          "OnBeforePresent syncs OptiScaler-owned FGInput::Upscaler active state to SetHostFrameGenActive");

    const std::string isSupportedInput = FunctionBody(dx11Bridge, "bool isSupportedSharedInputDesc(");
    const std::string toSharedFmt = FunctionBody(dx11Bridge, "DXGI_FORMAT toSharedInputFormat(");
    const std::string ensureSharedInput = FunctionBody(dx11Bridge, "bool ensureSharedInputTextureLocked(");
    Check(!isSupportedInput.empty() && isSupportedInput.find("desc.MipLevels >= 1") != std::string::npos &&
              isSupportedInput.find("desc.ArraySize >= 1") != std::string::npos && !toSharedFmt.empty() &&
              toSharedFmt.find("DXGI_FORMAT_D32_FLOAT") != std::string::npos &&
              toSharedFmt.find("DXGI_FORMAT_R32_TYPELESS") != std::string::npos &&
              toSharedFmt.find("DXGI_FORMAT_D16_UNORM") != std::string::npos &&
              toSharedFmt.find("DXGI_FORMAT_R16_TYPELESS") != std::string::npos && !ensureSharedInput.empty() &&
              ensureSharedInput.find("toSharedInputFormat(srcDesc.Format, isDepth)") != std::string::npos,
          "Reflex2Dx11Bridge maps D32_FLOAT/D16_UNORM to R32_TYPELESS/R16_TYPELESS and allows mipmapped/arrayed "
          "inputs");

    const std::string setEnabledHint = FunctionBody(bridge, "void SetFrameWarpEnabledHint(");
    const std::string retryInit = FunctionBody(bridge, "void RetryInit()");
    const std::string resetFailure = FunctionBody(dx11Bridge, "void ResetFailureState()");
    Check(dx11BridgeH.find("bool IsPermanentlyFailed();") != std::string::npos &&
              dx11BridgeH.find("void ResetFailureState();") != std::string::npos &&
              bridgeH.find("bool IsDx11BridgeFailed();") != std::string::npos && !resetFailure.empty() &&
              renderMenu.find("IsDx11BridgeFailed()") != std::string::npos &&
              renderMenu.find("DX11 interop failed (click Retry)") != std::string::npos &&
              menuCommon.find("Reflex2Bridge::IsDx11BridgeFailed()") != std::string::npos &&
              menuCommon.find("R2: DX11 interop failed (click Retry)") != std::string::npos &&
              retryInit.find("Reflex2Dx11Bridge::ResetFailureState();") != std::string::npos &&
              setEnabledHint.find("Reflex2Dx11Bridge::ResetFailureState();") != std::string::npos,
          "DX11 permanentlyFailed surfaces failure + Retry in menu/overlay and resets on Retry or Off->On toggle");

    const std::string getFeatureCommon = FunctionBody(ngxProxy, "static void GetFeatureCommonInfo(");
    const std::string resetDx12Device = FunctionBody(ngxProxy, "static bool ResetDx12IfDeviceChanged(");
    const std::string bootstrapDx12 = FunctionBody(ngxProxy, "static bool BootstrapDx12(");
    Check(ngxProxy.find("std::atomic<bool> _dx12Inited") != std::string::npos &&
              ngxProxy.find("std::atomic<ID3D12Device*> _dx12InitedDevice") != std::string::npos &&
              !getFeatureCommon.empty() &&
              getFeatureCommon.find("std::scoped_lock lock(_featurePathsMutex)") != std::string::npos &&
              !resetDx12Device.empty() && !bootstrapDx12.empty() &&
              bootstrapDx12.find("std::scoped_lock lock(_initMutex)") != std::string::npos &&
              onBeforePresent.find("!state.externalFrameGeneration") != std::string::npos &&
              onBeforePresent.find("!g_slV2D3D12Seen.load(std::memory_order_acquire)") != std::string::npos &&
              onBeforePresent.find("state.activeFgInput != FGInput::DLSSG") != std::string::npos &&
              onBeforePresent.find("state.activeFgOutput != FGOutput::DLSSG") != std::string::npos &&
              onBeforePresent.find("NVNGXProxy::BootstrapDx12(curDevice.Get())") != std::string::npos &&
              onBeforePresent.find("NVNGXProxy::ResetDx12IfDeviceChanged(curDevice.Get())") != std::string::npos,
          "NVNGX_Proxy uses atomic _dx12Inited, mutex-guarded paths, device-change reset, and blocks bootstrap under "
          "External FG / Streamline");

    Check(bridge.find("g_initializedQueue") == std::string::npos &&
              onBeforePresent.find("curDevice.Get() != g_initializedDevice.load(std::memory_order_acquire)") !=
                  std::string::npos,
          "OnBeforePresent tracks ID3D12Device changes only (no secondary command-queue thrashing)");

    const std::string hooksMissingFn = FunctionBody(bridge, "bool areStreamlineHooksMissing(");
    Check(!hooksMissingFn.empty() &&
              hooksMissingFn.find("return externalFg || !sawUpscalerInputs;") != std::string::npos &&
              onBeforePresent.find("areStreamlineHooksMissing(") != std::string::npos &&
              renderMenu.find("areStreamlineHooksMissing(") != std::string::npos,
          "External FG runtime toggle-on requires restart even when upscaler inputs are present");

    const std::string dx11ShutdownLocked = FunctionBody(dx11Bridge, "void shutdownLocked()");
    const auto diLabelPos = getInputLabel.find("\"DirectInput\"");
    const auto obsLabelPos = getInputLabel.find("Reflex2MousePath::ObserveOnly");
    Check(!dx11ShutdownLocked.empty() &&
              dx11ShutdownLocked.find("g_state.evalCopyFence11.Get()") != std::string::npos &&
              dx11ShutdownLocked.find("g_state.evalCopySignaledValue") != std::string::npos &&
              dx11ShutdownLocked.find("g_state.presentLastSignaledValue") != std::string::npos &&
              onBeforePresentDx11.find("Reflex2Dx11Bridge::IsPermanentlyFailed()") != std::string::npos &&
              onBeforePresentDx11.find("g_lastDx11UpscalerCaptureTickMs.load(std::memory_order_acquire)") !=
                  std::string::npos &&
              diLabelPos != std::string::npos && obsLabelPos != std::string::npos && diLabelPos < obsLabelPos &&
              renderMenu.find("state.swapchainApi == API::Vulkan") != std::string::npos &&
              renderMenu.find("Unsupported on Vulkan") != std::string::npos &&
              renderMenu.find("state.swapchainApi == API::DX11 && !sawUpscalerInputs") != std::string::npos &&
              renderMenu.find("Waiting for DX11 upscaler inputs") != std::string::npos,
          "DX11 shutdown drains evalCopy/present fences, skips stale/failed round-trips, orders DirectInput before "
          "ObserveOnly, and reports Vulkan/DX11 status");

    if (g_failures == 0)
        std::puts("All Reflex 2 External FG / review unit tests passed.");
    else
        std::printf("%d check(s) failed.\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}

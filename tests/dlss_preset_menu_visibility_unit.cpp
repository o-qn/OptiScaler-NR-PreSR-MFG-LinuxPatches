#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

// Regression tests for compact 2-tab DLSS SR / RR preset overrides + SM86 menu organization.
//
// 1. SR and RR maintain independent combo state synced on menu open.
// 2. Both DLSS SR and DLSS RR tabs render inside a compact BeginTabBar("DlssSrRrTabs##opti") on
//    NVIDIA GPUs (with auto-focus on active upscaler, live status, and colocated RTX 20/30 INT8 tiers).
// 3. Apply Live triggers MARK_ALL_BACKENDS_CHANGED() only when the matching feature is active.
// 4. Advanced DLSS RR per-tier presets guard on DLSSDRenderPresetOverride (not RenderPresetOverride).
// 5. Everyday SM86 FG controls (Optimized Kernels, DLSS-G Mode, UI Recomposition Preset) sit above
//    the collapsed "Advanced SM86 Settings" header; secondary/debug knobs stay inside it.
// 6. Top live pipeline status strip + SM86 FP16 A/B hotkey & Debug HUD controls are wired.

static std::string ReadFile(const char* path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        std::fprintf(stderr, "cannot open %s\n", path);
        std::exit(1);
    }

    std::stringstream ss;
    ss << file.rdbuf();
    return ss.str();
}

static std::string Between(const std::string& text, const std::string& from, const std::string& to)
{
    const size_t start = text.find(from);
    assert(start != std::string::npos);
    const size_t end = text.find(to, start + from.size());
    assert(end != std::string::npos);
    return text.substr(start, end - start);
}

int main()
{
    std::printf("DLSS SR / DLSSD RR compact tab & SM86 menu organization tests\n");

    const std::string menu = ReadFile("OptiScaler/menu/menu_common.cpp");

    // Test 1: Independent combo preset state for SR and RR (synced on menu open).
    {
        assert(menu.find("static CustomOptional<uint32_t> comboSrPreset") != std::string::npos);
        assert(menu.find("static CustomOptional<uint32_t> comboRrPreset") != std::string::npos);
        assert(menu.find("comboSrPreset = config->RenderPresetForAll.value_or_default();") != std::string::npos);
        assert(menu.find("comboRrPreset = config->DLSSDRenderPresetForAll.value_or_default();") != std::string::npos);
        std::printf("  [PASS] Test 1: SR and RR use independent combo state synced on menu open.\n");
    }

    // Test 2: Both SR and RR render inside the compact 2-tab bar on NVIDIA GPUs.
    {
        const std::string block =
            Between(menu, "if (config->DLSSEnabled.value_or_default() && primaryGpu.vendorId == VendorId::Nvidia)",
                    "\nnamespace\n");

        assert(block.find("ImGui::BeginTabBar(\"DlssSrRrTabs##opti\")") != std::string::npos);
        assert(block.find("###dlss_sr_tab") != std::string::npos);
        assert(block.find("###dlss_rr_tab") != std::string::npos);
        assert(
            block.find("const bool activeFeatureReady = (currentFeature != nullptr && !currentFeature->IsFrozen());") !=
            std::string::npos);
        assert(block.find("Active now - Preset applies live") != std::string::npos);
        assert(block.find("Precision Tier (Restart)##sm86_sr") != std::string::npos);
        assert(block.find("Precision Tier (Restart)##sm86_rr") != std::string::npos);
        std::printf("  [PASS] Test 2: Both SR and RR render in a compact 2-tab bar with live status and SM86 tiers.\n");
    }

    // Test 3: Apply Live triggers MARK_ALL_BACKENDS_CHANGED() only when the matching feature is active.
    {
        const std::string srSection = Between(menu, "###dlss_sr_tab", "###dlss_rr_tab");
        const std::string rrSection = Between(menu, "###dlss_rr_tab", "\nnamespace\n");

        assert(srSection.find("ImGui::Button(\"Apply Live##dlss_sr\")") != std::string::npos);
        assert(srSection.find("if (activeIsDlssSr)") != std::string::npos);
        assert(srSection.find("MARK_ALL_BACKENDS_CHANGED();") != std::string::npos);

        assert(rrSection.find("ImGui::Button(\"Apply Live##dlss_rr\")") != std::string::npos);
        assert(rrSection.find("if (activeIsDlssd)") != std::string::npos);
        assert(rrSection.find("state.newBackend = Upscaler::DLSSD;") != std::string::npos);
        assert(rrSection.find("MARK_ALL_BACKENDS_CHANGED();") != std::string::npos);
        std::printf("  [PASS] Test 3: Apply Live guards backend reload on matching active feature.\n");
    }

    // Test 4: Advanced DLSS RR per-tier presets are disabled by DLSSDRenderPresetOverride (not RenderPresetOverride).
    {
        const std::string advRr =
            Between(menu, "ScopedCollapsingHeader(\"Advanced DLSS RR Settings\")", "\nnamespace\n");
        assert(advRr.find(
                   "ImGui::BeginDisabled(!config->DLSSDRenderPresetOverride.value_or_default() || rrOverridden);") !=
               std::string::npos);
        assert(advRr.find("config->RenderPresetOverride") == std::string::npos);
        std::printf("  [PASS] Test 4: Advanced DLSS RR controls check DLSSDRenderPresetOverride.\n");
    }

    // Test 5: Core FG knobs (Optimized Kernels, DLSS-G Mode, UI Recomposition Preset) stay above Advanced SM86
    // Settings.
    {
        const std::string fgSection =
            Between(menu, "Optimized Kernels##sm86", "MarkMenuSection(\"FG: DLSS MFG unlocker\");");
        const size_t advPos = fgSection.find("ScopedCollapsingHeader(\"Advanced SM86 Settings\")");
        assert(advPos != std::string::npos);
        assert(fgSection.find("DLSS-G Mode (Restart)##sm86") < advPos);
        assert(fgSection.find("UI Recomposition Preset##sm86") < advPos);
        assert(fgSection.find("Live FP16 A/B Hotkey (Restart)##sm86") > advPos);
        assert(fgSection.find("SM86 Debug HUD - GPU ms & Cadence (Restart)##sm86") > advPos);
        assert(fgSection.find("SR Preset Lock (SM86)##sm86") > advPos);
        assert(fgSection.find("Kernel Image##sm86") > advPos);
        assert(fgSection.find("Router Architecture##sm86") > advPos);
        assert(fgSection.find("Mod Logging Level##sm86") > advPos);
        std::printf(
            "  [PASS] Test 5: Core SM86 FG knobs (incl. Optimized Kernels) sit above Advanced SM86 Settings.\n");
    }

    // Test 6: Top live pipeline status strip + SM86 Live FP16 A/B Hotkey & Debug HUD controls exist.
    {
        const std::string header = Between(menu, "void MenuCommon::RenderMainMenuHeaderMessages(",
                                           "void MenuCommon::RenderActiveUpscalerSettings(");
        assert(header.find("std::string summary = \"Pipeline: \";") != std::string::npos);
        assert(header.find("ImGui::PushTextWrapPos(") != std::string::npos);
        assert(header.find("NvApiCuModuleBridge::GetActiveDlssgGeneratedFrames()") != std::string::npos);
        assert(header.find("NvApiCuModuleBridge::GetLinuxSwapchainStatus(") != std::string::npos);

        assert(menu.find("Live FP16 A/B Hotkey (Restart)##sm86") != std::string::npos);
        assert(menu.find("SM86 Debug HUD - GPU ms & Cadence (Restart)##sm86") != std::string::npos);
        std::printf("  [PASS] Test 6: Top live pipeline strip and SM86 FP16 A/B hotkey / Debug HUD controls wired.\n");
    }

    std::printf("ALL DLSS PRESET & SM86 MENU ORGANIZATION TESTS PASSED!\n");
    return 0;
}

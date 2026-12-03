#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

// Regression tests for always-visible DLSS SR & DLSSD RR preset override sections on NVIDIA GPUs.
//
// Previously, DLSS Settings (SR) and DLSSD Settings (RR) were gated on an active, unfrozen
// currentFeature of the matching upscaler type, hiding both panels in main menus and hiding SR
// presets whenever Ray Reconstruction was enabled (and vice versa). Both sections must stay
// visible whenever DLSS is enabled on an NVIDIA GPU, maintain independent combo state, guard
// MARK_ALL_BACKENDS_CHANGED() on the matching active feature, and guard Advanced DLSSD RR
// controls on DLSSDRenderPresetOverride (not RenderPresetOverride).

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
    std::printf("DLSS SR / DLSSD RR always-visible preset menu tests\n");

    const std::string menu = ReadFile("OptiScaler/menu/menu_common.cpp");

    // Test 1: Independent combo preset state for SR and RR (synced on menu open).
    {
        assert(menu.find("static CustomOptional<uint32_t> comboSrPreset") != std::string::npos);
        assert(menu.find("static CustomOptional<uint32_t> comboRrPreset") != std::string::npos);
        assert(menu.find("comboSrPreset = config->RenderPresetForAll.value_or_default();") != std::string::npos);
        assert(menu.find("comboRrPreset = config->DLSSDRenderPresetForAll.value_or_default();") != std::string::npos);
        std::printf("  [PASS] Test 1: SR and RR use independent combo state synced on menu open.\n");
    }

    // Test 2: Both sections live under the NVIDIA + DLSSEnabled block outside currentFeature != nullptr.
    {
        const std::string block =
            Between(menu, "if (config->DLSSEnabled.value_or_default() && primaryGpu.vendorId == VendorId::Nvidia)",
                    "\nnamespace\n");

        assert(block.find("ImGui::SeparatorText(\"DLSS Settings (SR)\");") != std::string::npos);
        assert(block.find("ImGui::SeparatorText(\"DLSSD Settings (RR)\");") != std::string::npos);
        assert(
            block.find("const bool activeFeatureReady = (currentFeature != nullptr && !currentFeature->IsFrozen());") !=
            std::string::npos);
        std::printf("  [PASS] Test 2: Both SR and RR preset sections always render on NVIDIA GPUs.\n");
    }

    // Test 3: Apply Changes triggers MARK_ALL_BACKENDS_CHANGED() only when the matching feature is active.
    {
        const std::string srSection = Between(menu, "ImGui::SeparatorText(\"DLSS Settings (SR)\");",
                                              "ImGui::SeparatorText(\"DLSSD Settings (RR)\");");
        const std::string rrSection = Between(menu, "ImGui::SeparatorText(\"DLSSD Settings (RR)\");", "\nnamespace\n");

        assert(srSection.find("ImGui::Button(\"Apply Changes##dlss_sr\")") != std::string::npos);
        assert(srSection.find("if (activeIsDlssSr)") != std::string::npos);
        assert(srSection.find("MARK_ALL_BACKENDS_CHANGED();") != std::string::npos);

        assert(rrSection.find("ImGui::Button(\"Apply Changes##dlss_rr\")") != std::string::npos);
        assert(rrSection.find("if (activeIsDlssd)") != std::string::npos);
        assert(rrSection.find("state.newBackend = Upscaler::DLSSD;") != std::string::npos);
        assert(rrSection.find("MARK_ALL_BACKENDS_CHANGED();") != std::string::npos);
        std::printf("  [PASS] Test 3: Apply Changes guards live backend reload on matching active feature.\n");
    }

    // Test 4: Advanced DLSSD RR per-tier presets are disabled by DLSSDRenderPresetOverride (not RenderPresetOverride).
    {
        const std::string advRr =
            Between(menu, "ScopedCollapsingHeader(\"Advanced DLSSD RR Settings\")", "\nnamespace\n");
        assert(advRr.find(
                   "ImGui::BeginDisabled(!config->DLSSDRenderPresetOverride.value_or_default() || rrOverridden);") !=
               std::string::npos);
        assert(advRr.find("config->RenderPresetOverride") == std::string::npos);
        std::printf("  [PASS] Test 4: Advanced DLSSD RR controls check DLSSDRenderPresetOverride.\n");
    }

    std::printf("ALL DLSS PRESET MENU VISIBILITY TESTS PASSED!\n");
    return 0;
}

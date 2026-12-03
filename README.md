# OptiScaler-NR-PreSR-MFG-LinuxPatches

[![Build (No Signing)](https://img.shields.io/github/actions/workflow/status/o-qn/OptiScaler-NR-PreSR-MFG-LinuxPatches/just_build_no_signature.yml?style=flat-square&label=Windows%20Build)](https://github.com/o-qn/OptiScaler-NR-PreSR-MFG-LinuxPatches/actions)
[![License: GPL-3.0](https://img.shields.io/badge/License-GPL--3.0-green.svg?style=flat-square)](LICENSE)
[![C++20](https://img.shields.io/badge/Standard-C%2B%2B20-darkblue.svg?style=flat-square)](https://en.cppreference.com/w/cpp/20)
[![Linux / Proton](https://img.shields.io/badge/Platform-Linux%20%2F%20Proton%20(vkd3d--proton)-informational?style=flat-square)](https://github.com/o-qn/OptiScaler-NR-PreSR-MFG-LinuxPatches)

A Linux-focused fork of **[ShyVortex/OptiScaler-NR-PreSR-MFG](https://github.com/ShyVortex/OptiScaler-NR-PreSR-MFG)** (built to pair with **[DLSS Unlocked](https://github.com/ShyVortex/DLSS-Unlocked)**) that embeds the **NVAPI D3D12 CUDA-module (`CuModule`) bridge + CUDA PTX/cubin SM retargeting** directly into OptiScaler — so NVIDIA RTX 20/30 DLSS Frame Generation and Multi-Frame Generation (`dlssg_sm86`) work out of the box on Linux/Proton **without patching Proton's `nvapi64.dll`**.

---

## 🐧 Linux / Proton Patches (What This Fork Adds)

Stock `dxvk-nvapi` (`nvapi64.dll`) does not implement NVIDIA's D3D12 `CuModule` functions (`NvAPI_D3D12_CreateCuModule`, `CreateCuFunction`, `LaunchCuKernelChain`), causing `dlssg_sm86` / DLSS-G 310.9 to fall back to unhooked `CreateCubinComputeShaderExV2` and fail with `0xBAD00002` under `vkd3d-proton`.

This fork embeds a self-contained bridge directly inside `NvApiHooks::hkNvAPI_QueryInterface`:

- **Built-in `CuModule` -> `vkd3d-proton` COM Bridge** (`OptiScaler/nvapi/NvApiCuModuleBridge.{h,cpp}`):
  - Implements `NvAPI_D3D12_CreateCuModule`, `CreateCuFunction`, `LaunchCuKernelChain`, `LaunchCuKernelChainEx`, `DestroyCuModule`, and `DestroyCuFunction` on top of `vkd3d-proton`'s `ID3D12DeviceExt` / `ID3D12GraphicsCommandListExt1` (`VK_NVX_binary_import`).
  - Handles DLSS-G 310.9 null-pointer capability probes (`NVAPI_INVALID_POINTER`) so the runtime stays on the `CuModule` path.
- **Automatic CUDA Fatbin PTX SM Retargeting & ELF Cubin Twin Substitution** (`OptiScaler/nvapi/NvApiCuModulePolicy.h`):
  - Auto-targets `sm_86` on Ampere (RTX 30) and `sm_75` on Turing (RTX 20), with an optional `DXVK_NVAPI_CUBIN_RETARGET_SM` env override (`0`/`off` to disable, `10..99` to force).
  - Rewrites `.target sm_NN` + entry arch headers in CUDA fatbins and substitutes matching `EM_CUDA` ELF cubin twins from loaded `nvngx_dlssg.dll` / `nvngx_dlss.dll`.
- **Safe Pass-Through**: Remains completely dormant on Windows, on non-NVIDIA GPUs, or whenever `dxvk-nvapi` already provides native `CuModule` implementations.
- **Automatic 2X–6X MFG Vulkan Swapchain Headroom** (`OptiScaler/hooks/Vulkan_Hooks.cpp`):
  - Automatically scales `vkCreateSwapchainKHR`'s `minImageCount` from `vkd3d-proton`'s default `3` up to `4–7` (`maxGeneratedFrames + 2`, clamped to surface `maxImageCount` and `<= 7`) with `VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR` on Wayland, preventing swapchain-acquire stalls under 3X–6X MFG and keeping GPU utilization at 99%. Toggleable in the overlay (**MFG Swapchain Boost (2X-6X)** → **Save INI** + restart) or via `[DLSSG] LinuxMfgSwapchainBoost` in `OptiScaler.ini` (and overrideable via `OPTISCALER_VK_IMAGE_COUNT=0|3..8`).
- **Native Linux Reflex FPS Cap** (`NvAPI_D3D_SetSleepMode` / `VK_NV_low_latency2`):
  - Exposes a live `0–300 FPS` Reflex limiter in the OptiScaler overlay (and `OPTISCALER_REFLEX_FPS`) for External FG mode on Linux without stalling `vkQueuePresentKHR`.
- **Streamline Linux RSYNC Log Throttle** (`OptiScaler/hooks/Streamline_Hooks.cpp`):
  - Suppresses repetitive Linux `RSYNC: setDynamicMFGParams/setReflexTiming failed` error spam after 5 entries so `LogToFile=true` never causes synchronous disk-flush stalls.
- **`dlssg_sm86 v0.4.3` Acceleration Tier Controls** (`OptiScaler/framegen/dlssg/AmpereMfgLoader.{h,cpp}`):
  - Exposes `DLSS-G Mode` (`Quality` / `Performance`), `DLSS SR Accel Tier` (`Off` / `Precision` / `Performance`), `DLSS SR Preset (SM86)` (`Auto` / `M` / `L`), and `DLSS RR Accel Tier` (`Off` / `Precision` / `Performance`) directly in the overlay and `OptiScaler.ini` (`[DLSSG] AmpereMfg*`, applied after **Save INI** + restart).
- **Always-Visible DLSS SR & DLSSD RR Preset Overrides** (`OptiScaler/menu/menu_common.cpp`):
  - Keeps both `DLSS Settings (SR)` (Presets A–M) and `DLSSD Settings (RR)` (Presets A–F) visible on NVIDIA GPUs even in main menus or when the other upscaler is currently active, with live **Apply Changes** reloads when active.
- **Proton Compatibility**:
  - **Wineland**: Verified plug-and-play (ships `nvcuda.dll.so`; no `nvapi64.dll` patching required).
  - **CachyOS Proton / GE-Proton**: Also ship `nvcuda.dll.so`, though some builds hit an early startup crash in Cyberpunk 2077 (see caveats below).
  - **Stock Valve Proton**: Still requires a `nvcuda.dll` (such as `nvcuda-lite` from [dniminenn/dlssg-open](https://github.com/dniminenn/dlssg-open)) alongside the game `.exe` with `nvcuda=n,b`.

### 📊 Linux / Proton Results & Known Caveats

Tested on **CachyOS Linux** (Wayland, `1440p @ 200 Hz` VRR), **Ryzen 5 9600X**, **NVIDIA RTX 3080 Ti** (`sm_86`, 12 GB VRAM, driver `620.73.04`), and stock unpatched **Wineland (`wineland-11.0`)**:

| Game | Status | Observed Results |
| :--- | :---: | :--- |
| **The Witcher 3: Wild Hunt** (DX12) | ✅ Verified | Plug-and-play 4X MFG with unpatched Proton (3,985+ frames, zero `0xBAD00002` / `vr -3` errors). Native in-game V-Sync (`FIFO`) tracks Wayland VRR smoothly (~45–50 base FPS × 4X ≈ 180–200 Hz). |
| **Cyberpunk 2077** (DX12) | ✅ Verified | Plug-and-play 2X–6X MFG with zero `0xBAD00002` / `vr -3` errors. **MFG Swapchain Boost** (`minImageCount` 3 → 5–7 + `OPAQUE` alpha) restored **~99% GPU utilization** and noticeably smoother feel. **Linux Reflex FPS Cap** cleanly capped output FG FPS (e.g. 120 / 140 FPS) without GPU utilization drops. RSYNC log throttling cut `OptiScaler.log` from 6.3 MB (~28k disk flushes) to <1 MB. |

#### ⚠️ Where Some Games (Like Cyberpunk 2077) May Run Worse & How to Avoid It

- **Never use present-thread FPS limiters or software pacers (`MangoHud` FPS cap, `volt` frame limiter/pacer):**
  - Any sleep inside `vkQueuePresentKHR` stalls `vkd3d-proton`'s single present worker and causes GPU utilization to collapse (e.g., 200 FPS uncapped → setting a 160 FPS MangoHud/software cap can drop actual output to ~130 FPS at ~80% GPU util).
  - **Fix:** Leave external FPS limiters off and use OptiScaler's built-in **Linux Reflex FPS Cap** (`VK_NV_low_latency2`, 0–300 FPS slider in the overlay or `OPTISCALER_REFLEX_FPS`) or run uncapped.
- **Stock 3-image swapchain starvation under 4X–6X MFG:**
  - `vkd3d-proton` defaults to `3` swapchain images (`KHR_present_wait`), which starves 4X–6X MFG (4–6 frames/cycle) and causes inconsistent GPU utilization.
  - **Fix:** Keep **MFG Swapchain Boost (2X-6X)** enabled (default `true`; scales to 4–7 images up front for ~30–60 MB extra VRAM at 1440p with no latency penalty). If a specific game behaves better with stock swapchains, uncheck it in the overlay → **Save INI** → restart (or set `[DLSSG] LinuxMfgSwapchainBoost = false`).
- **Wayland VRR quirks in `SyncInterval=0` titles (Cyberpunk 2077 vs. Witcher 3):**
  - Cyberpunk presents with `SyncInterval=0` and uses `VK_EXT_swapchain_maintenance1` to switch dynamically to `MAILBOX`, which keeps Wayland VRR pinned at max refresh (e.g. 200 Hz).
  - Forcing `FIFO` (such as `MANGOHUD_CONFIG=vsync=3`) on low base-FPS MFG workloads (~30–35 base FPS × 4X) can cause severe VRR oscillation (e.g. 70 Hz ↔ 200 Hz) and lower GPU utilization because bursty render/generated frame intervals don't match steady VBlank pacing. Games with native V-Sync + higher base FPS (like The Witcher 3) track VRR much more cleanly.
- **Avoid stacking external Vulkan swapchain layers (e.g., `volt`):**
  - External layers that clamp `image_count` (like `volt` with `image_count = "5"`) override OptiScaler's automatic 2X–6X scaling. Remove `volt <profile> --` from Steam launch options when using OptiScaler's built-in **MFG Swapchain Boost**.
- **Single-thread CPU saturation in heavy DX12 games:**
  - Cyberpunk 2077 heavily loads one render/present CPU thread under RT + MFG. Once testing is done, setting `LogToFile = false` in `OptiScaler.ini` avoids any remaining logging overhead.
- **GE-Proton / CachyOS Proton early crash in Cyberpunk 2077:**
  - Some GE-Proton / CachyOS Proton builds have hit an `0x80000003` startup breakpoint in `Cyberpunk2077.exe` before DLSS-G feature creation. If you encounter this, use **Wineland** for now.

---

## Upstream Overview (`ShyVortex/OptiScaler-NR-PreSR-MFG`)

Upstream (**ShyVortex/OptiScaler-NR-PreSR-MFG**) is an evolutionary fork of [OptiScaler](https://github.com/optiscaler/OptiScaler) and [wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass) that unifies **DLSS 5 Neural Rendering (DLSS-NR) Pre-SR Multipass**, hardware **Multi-Frame Generation** across Turing/Ampere/Ada/Blackwell, vendor-agnostic **Intel XeMFG**, and driver-level **Smooth Motion** for RTX 30 series GPUs.

**[GitHub Actions Builds](https://github.com/o-qn/OptiScaler-NR-PreSR-MFG-LinuxPatches/actions)** · **[Installation Guide](INSTALL-DLSSNR.md)** · **[Configuration Guide](Config.md)** · **[Report an Issue](https://github.com/o-qn/OptiScaler-NR-PreSR-MFG-LinuxPatches/issues)**

---

## 🌟 What Sets This Fork Apart?

While upstream forks focused narrowly on experimental post-upscaling Neural Rendering passes and omitted or deprecated hardware Multi-Frame Generation mods, the **ShyVortex** fork bridges cutting-edge AI neural enhancement and ultra-smooth frame generation into a unified, hardened runtime:

```mermaid
graph TD
    Game["Game Render Pipeline (DirectX 12 / DirectX 11 / Vulkan)"] --> Intercept["OptiScaler Interception Layer"]
    
    subgraph NR["DLSS 5 Neural Rendering (Pre-SR Multipass)"]
        PreSR["Pre-SR Stage (Input Resolution)"]
        Preset["Model Preset: Quality vs Performance FP8 (+40% FPS)"]
        Multipass["Multi-Pass Stacking (Up to 10 Passes)"]
        Cache["altSurfaces O(1) Format Bouncing Cache"]
        PreSR --> Preset --> Multipass --> Cache
    end
    
    subgraph Upscaler["Super Resolution Backend"]
        SR["DLSS / XeSS / FSR 2.x / FSR 3.x / FSR 4.x"]
    end
    
    subgraph FG["Multi-Frame Generation Engines (Up to 6X FG / 5 Generated Frames)"]
        SM86["RTX 20/30: sdli1995 v0.4.3 Modular Runtime (DLSS-G / SR / RR Tiers)"]
        Ada["RTX 40/50: Transactional Arch Gate Rewriter (MfgUnlock)"]
        XeMFG["Vendor-Agnostic: Intel XeMFG (Dual Source Selection)"]
        Pacing["XeFGPacing Engine: Anti-Clump & Resonant Lock Protection"]
        NVSmooth["RTX 30: NVSmooth30 Driver-Level Smooth Motion"]
        XeMFG --> Pacing
    end
    
    Intercept --> NR
    NR --> Upscaler
    Upscaler --> FG
    FG --> Display["High-Refresh Display Output"]
```

---

## 📊 Feature Comparison Matrix

| Feature | **ShyVortex Fork** (This Repo) | **Upstream wilsjo2** | **Stock OptiScaler** |
| :--- | :---: | :---: | :---: |
| **DLSS 5 Neural Rendering (DLSS-NR)** | **Pre-SR Default & Multipass** | Post-SR Default (Experimental) | ❌ None |
| **Lightweight FP8 Model ("Crazy Cuckoo", +40% FPS)** | ✅ **Yes (Preset 2 FP8 Tensor Core)** | ❌ None | ❌ None |
| **Model Preset Selector & Multi-Pass Inheritance** | ✅ **Yes (In-game UI, up to 10 passes)** | ❌ Limited / Manual INI | ❌ None |
| **Cutscene Camera-Cut Format Bouncing Stability** | ✅ **Yes (`altSurfaces` Zero-Alloc Cache)** | ❌ Stutter / Crash (#33) | ❌ None |
| **Self-Healing Pipeline Diagnostics & One-Click Pre-SR** | ✅ **Yes (In-game error reporting & action)** | ❌ Infinite "Waiting" Loop | ❌ None |
| **RTX 20 / 30 (SM75/SM86) Multi-Frame Generation** | ✅ **Yes (sdli1995 v0.4.3 modular runtime)** | ❌ Removed / Omitted | ❌ None |
| **UI Recomposition Presets (Auto / A / B / C FG Lite)** | ✅ **Yes (Preset C saves 30–50% GPU time)** | ❌ None | ❌ None |
| **RTX 40 / 50 (Ada/Blackwell) Transactional MFG Unlock** | ✅ **Yes (Built-in `OPTISCALER_RTX40_MFG`)** | ❌ Excluded / Disabled | ❌ None |
| **Vendor-Agnostic Intel XeMFG (Up to 6X Multi-Frame Gen)**| ✅ **Yes (5 Transactional Binary Patches)** | ❌ None | ⚠️ 2X Only (Stock XeFG) |
| **Dual Source XeMFG Routing (`Game` vs `OptiScaler`)** | ✅ **Yes (Injects into DLSS-G or DLSS-SR)** | ❌ None | ❌ None |
| **Native Presentation Thunk Pacing Engine (`XeFGPacing.h`)** | ✅ **Yes (Anti-clump floor, zero-wait intermediate)** | ❌ None | ❌ None (Stutter / Bursting) |
| **RTX 30 Smooth Motion Unlocker (`nvsmooth30.dll`)** | ✅ **Yes (Auto-DRS sync & ImGui toggle)** | ❌ None | ❌ None |
| **Linux / Proton 2X FG FSR Fallback** | ✅ **Yes (Automatic fallback)** | ❌ None | ❌ None |
| **Linux DLSS-G on RTX 20/30 (D3D12 CuModule bridge)** | ✅ **Yes (vkd3d-proton, kernels retargeted to sm_75/sm_86)** | ❌ None | ❌ None |
| **Automated Modular Release Packaging & Bloat Pruning** | ✅ **Yes (Prunes ~185 MB `sr/` & `xefg/`)** | ❌ Manual | ⚠️ Stock packaging |

---

## 🚀 The 5 Core Architectural Pillars

### 1. 🧠 DLSS 5 Neural Rendering (DLSS-NR) Pre-SR Multipass
Transforms game visuals using neural reconstruction models to enhance lighting, material detail, specular reflections, and color grading.
- **Default Pre-SR Placement**: Resolves driver memory blowups and context initialization crashes at 1440p and 4K display resolutions by processing frames at native render resolution *before* upscaling.
- **Dual-Model Inference & Lightweight FP8 Preset**:
  - **Quality Preset (`1`)**: NVIDIA's full-precision teacher model (*"Honest Tench"*).
  - **Performance Preset (`2`)**: NVIDIA's breakthrough lightweight FP8 Tensor Core model (*"Crazy Cuckoo Small FP8"*), delivering up to **+40% faster inference** with virtually imperceptible visual difference.
  - **In-Game ImGui Selector**: Dynamically select models on Pass 1 and configure automatic layer inheritance across passes 2 through 10.
- **Format Bouncing Stability (`altSurfaces`)**: Eliminates the notorious cutscene camera-cut crashes and hitching (e.g. *Final Fantasy VII Rebirth*, Unreal Engine titles) via a zero-allocation $O(1)$ pointer-swap surface caching architecture.
- **Self-Healing Diagnostics**: If an unsupported resolution or missing guide buffer is encountered, the in-game overlay reports the exact cause and provides a one-click *"Switch to Pre-SR"* repair button.

### 2. ⚡ Turing & Ampere (SM75/SM86) Multi-Frame Generation
Unlocks Multi-Frame Generation on GeForce RTX 20 series, GTX 16 series, and RTX 30 series GPUs.
- **Powered by `sdli1995` v0.4.0 Modular Architecture**: Integrates `backend/sm86_backend.dll`, `kernels/fg_kernels.dll`, `runtime/nvngx_dlssg.dll`, and `version.dll`.
- **Up to 6X Frame Generation (5 Generated Frames)**: Generates up to 5 interpolated frames per real render frame for ultra-high refresh rate monitors.
- **UI Recomposition Presets**:
  - `Auto`: Automatic heuristic selection.
  - `Preset A` / `Preset B`: Standard recomposition algorithms.
  - **`Preset C` (FG Lite)**: Newly integrated lightweight recomposition pipeline, reducing GPU presentation overhead by **30% to 50%**.
- **Turing Router Safety & Dual Runtime**: Protects Turing cards (`0x160`) from backend crashes by dynamically prioritizing SM75 kernels or emitting `Router=Auto`.
- **Linux / Proton DLSS-G**: dxvk-nvapi lacks the D3D12 CUDA module calls DLSS-G needs, so OptiScaler provides them on top of vkd3d-proton and retargets the kernels to the GPU (by o-qn, adapted from dlssg-open). Known to work: GE-Proton10 with `WINEDLLOVERRIDES="nvml=d"`, and Wineland / Salkim 11. Proton-CachyOS 11.0 can hang in Wine's Vulkan layer. To rule the bridge out, set `[DLSSG] LinuxCuModuleBridge=false` ([details](docs/issues/FG/FG-LINUX-DLSSG-CUMODULE-BRIDGE.md)).
- **Linux / Proton FG Fallback**: With the multiplier ceiling at 2X (`AmpereMfgMaxFrames` ≤ 1), OptiScaler's own XeFG (or FSR FG) runs instead of the unlocker.

### 3. 🛡️ Ada Lovelace & Blackwell (RTX 40/50) Multi-Frame Generation
Native Multi-Frame Generation unlocker built directly into the core binary (`OPTISCALER_RTX40_MFG`).
- **Transactional Architecture Gate Rewriter (`MfgUnlock::PatchArchGates`)**: Validates unique, known signature families before applying in-memory patches, featuring atomic rollbacks upon failure.
- **Streamline Option Clamping Guard & Pacing**: Prevents game-engine crashes and timing violations by promoting Streamline options safely through game-owned query channels.
- **Blackwell Kernel Optimization**: Configurable execution for next-gen RTX 50 Tensor cores (`FGDLSSGAdaBlackwellKernels`).

### 4. 🌐 Universal Intel Xe Multi-Frame Generation (XeMFG) with Dual Source Selection
Vendor-agnostic Multi-Frame Generation (up to 6X FG) running on **any** DirectX 12 GPU (Intel Arc, AMD Radeon, NVIDIA GeForce) via 5 transactional binary patches on `libxess_fg.dll`.
- **Dual Source Selection**:
  - `Source = Game`: Intercepts native DLSS-G / Streamline calls from the game and routes them through XeFG.
  - `Source = OptiScaler`: Injects multi-frame generation directly into games that only feature DLSS-SR or native upscalers—bringing MFG to titles without native frame generation!
- **Mandatory Native Thunk Pacing Engine (`XeFGPacing.h`)**:
  - Replaces Intel's unmetered burst presentation loop (<1 ms frame dumps) with microsecond-accurate wall-clock deadline pacing.
  - Perfectly spaces 2X generation to the 50% halfway point ($T_{\text{base}} + T_{\text{interval}}$).
  - Isolates pure engine render time before median filtering, completely eliminating the **51.4 ms cycle resonant lock**.
  - Enforces an anti-clump floor ($\ge 1.5\text{ ms}$) to ensure butter-smooth frame pacing without thread stalling.
- **Engine Hardening**: Includes HDR RGBA16F format detection, dimension mismatch decoupling for HUD-less textures, and model history reset debounce.

### 5. 🎯 RTX 30 Series Smooth Motion Unlocker (NVSmooth30)
Integrates `ItsAdeline`'s `NVSmooth30` driver-level frame generation unlocker for Ampere GPUs.
- Seamlessly configures NVIDIA Driver Smooth Motion via automated NVAPI DRS profile synchronization.
- Fully controllable through the in-game ImGui overlay under `[Smooth Motion]`.
- Enforces strict mutual exclusion against other Frame Generation engines to prevent driver deadlocks.

---

## 🎮 Supported Hardware & Graphics APIs

### Hardware Matrix
| Architecture / GPU Series | DLSS-NR Multipass | Multi-Frame Generation (MFG) | Smooth Motion | Super Resolution |
| :--- | :---: | :---: | :---: | :---: |
| **GeForce RTX 50 Series** (Blackwell) | ✅ Native FP8 / Quality | ✅ Up to 6X (Native / Ada Unlock) | ✅ Native | ✅ DLSS / XeSS / FSR |
| **GeForce RTX 40 Series** (Ada Lovelace) | ✅ Native FP8 / Quality | ✅ Up to 6X (Built-in Ada MFG Unlock) | ✅ Native | ✅ DLSS / XeSS / FSR |
| **GeForce RTX 30 Series** (Ampere) | ✅ Native FP8 / Quality | ✅ Up to 6X (SM86 Mod or XeMFG) | ✅ NVSmooth30 | ✅ DLSS / XeSS / FSR |
| **GeForce RTX 20 / GTX 16** (Turing) | ✅ Supported (Quality/FP8) | ✅ Up to 6X (SM75 Mod or XeMFG) | ❌ Not Supported | ✅ DLSS / XeSS / FSR |
| **AMD Radeon RX 5000–7000 / 9000** | ❌ Requires Tensor Cores | ✅ Up to 6X (Universal XeMFG) | ❌ Not Supported | ✅ FSR / XeSS |
| **Intel Arc A-Series & B-Series** | ❌ Requires Tensor Cores | ✅ Up to 6X (Universal XeMFG) | ❌ Not Supported | ✅ XeSS / FSR |

### Graphics APIs
- **DirectX 12**: Full support for Super Resolution, DLSS-NR Pre-SR Multipass, and all Multi-Frame Generation backends.
- **DirectX 11**: Supported via native hooks and high-performance `D3D11on12` interop pipelines.
- **Vulkan**: Supported via native Vulkan hooks and DX12 interop.

---

## 📥 Installation & Quick Start

> [!CAUTION]
> **Anti-Cheat Warning**: Do **not** use this mod in online multiplayer games with active anti-cheat solutions (e.g. Easy Anti-Cheat, BattlEye, Ricochet). You may risk an account ban.

### Windows (Automated Setup)
1. Download the latest release archive (`OptiScaler-NR-PreSR-MFG-vX.X.X.zip`) from [Releases](https://github.com/ShyVortex/OptiScaler-NR-PreSR-MFG/releases/latest).
2. Extract all contents directly beside the main game executable (in the folder containing the game's `.exe`).
3. Ensure runtime model binaries are present:
   - For **Neural Rendering**: place `nvngx_dlssnr.dll` beside the game executable (see [INSTALL-DLSSNR.md](INSTALL-DLSSNR.md)).
   - For **RTX 20/30 Multi-Frame Gen**: verify the `dlssg_sm86/` folder is present.
   - For **Intel XeMFG**: verify `libxess_fg.dll` is present.
   - For **Smooth Motion**: verify `OptiScaler/nvsmooth30.dll` is present.
4. Run `setup_windows.bat` and select your target GPU vendor when prompted.
5. Launch the game!

### Linux / Steam Deck / Proton
1. Start from the standalone **DLSS Unlocked** pack (which includes `OptiScaler/`, `dlssg_sm86/`, and `OptiScaler.ini`) and extract it beside the game's main `.exe` (e.g. `The Witcher 3/bin/x64_dx12/`).
2. Replace `dxgi.dll` (or `winmm.dll` / `version.dll`) with the `OptiScaler.dll` built from this fork's **Actions → Build (No Signing)** artifact.
3. In Steam, right-click the game → **Properties** → **Launch Options**:
   - **Wineland / CachyOS Proton / GE-Proton** (no `nvapi64.dll` patching needed):
     ```bash
     WINEDLLOVERRIDES="dxgi=n,b" PROTON_ENABLE_NVAPI=1 %command%
     ```
   - **Stock Valve Proton** (also place `nvcuda.dll` from `dlssg-open`'s `nvcuda-lite` beside the game `.exe`):
     ```bash
     WINEDLLOVERRIDES="dxgi,nvcuda=n,b" PROTON_ENABLE_NVAPI=1 %command%
     ```
   *(If you renamed `OptiScaler.dll` to `winmm.dll` or `version.dll`, replace `dxgi` in `WINEDLLOVERRIDES` accordingly.)*
4. Launch the game and verify in `OptiScaler.log` that the bridge activated:
   ```text
   NvApiCuModuleBridge: providing Linux/vkd3d-proton D3D12 CuModule bridge (target sm_86)
   ```
5. For additional Linux/Proton tips, see [setup_linux.sh](setup_linux.sh) and [INSTALL-DLSSNR.md](INSTALL-DLSSNR.md).

---

## ⌨️ In-Game Controls & Hotkeys

| Hotkey | Action | Notes |
| :--- | :--- | :--- |
| **`Insert`** | **Toggle In-Game OptiScaler Overlay** | Configure DLSS-NR passes, MFG multipliers, presets, and scaling live. |
| **`Page Up`** | **Toggle Performance Telemetry Overlay** | Displays real-time FPS, frame render time ($T_{\text{render}}$), and pacing stats. |
| **`Page Down`**| **Cycle Telemetry Display Modes** | Cycle between compact, full, and detailed presentation graphs. |
| **`Alt + Insert`** | **Alternative Overlay Toggle** | Workaround for compact 60%/65% or international keyboards. |

> [!TIP]
> Keybindings can be customized at any time in the overlay under **Keybinds** or in `OptiScaler.ini` (`ShortcutKey=`).

---

## ⚙️ Configuration Reference (`OptiScaler.ini`)

OptiScaler can be fully customized by editing `OptiScaler.ini` directly or using the in-game overlay:

```ini
[DLSSNR]
; Enable DLSS 5 Neural Rendering (true/false)
Enabled = true
; Placement: auto resolves to Pre-SR (recommended to prevent VRAM crashes)
RunBeforeSR = auto
; Model Preset: 0 = Auto, 1 = Quality (Honest Tench), 2 = Performance (Crazy Cuckoo FP8, +40% FPS)
Preset = 2
; Number of active NR passes (1 to 10)
PassCount = 1

[DLSSG]
; Enable RTX 20/30 (SM75/SM86) Multi-Frame Generation
AmpereMfg = true
; Target Generated Frames (1 to 5, where 5 = 6X MFG)
AmpereMfgMaxFrames = 5
; Recomposition Preset: Auto, A, B, or C (C = FG Lite, 30-50% GPU time reduction)
AmpereMfgPreset = C

[XeMFG]
; Enable Universal Intel Xe Multi-Frame Generation across all GPU vendors
UnlockMFG = false
; Source: "Game" (intercept native DLSS-G) or "OptiScaler" (inject into DLSS-SR)
Source = Game
; Maximum interpolated frames (1 to 5, default 3 for 4X FG)
MaxInterpolatedFrames = 3

[SmoothMotion]
; Enable driver-level Smooth Motion on RTX 30 series GPUs via NVSmooth30
EnableNVSmooth30 = false
```

For complete documentation on all parameters, see [Config.md](Config.md).

---

## 🛠️ Building from Source

### Prerequisites
- **Visual Studio 2022** (v143 toolset) with C++20 standard support.
- Windows 10/11 SDK (10.0.22621.0 or newer).
- Git with submodule support.

### Compilation Steps
1. Clone this repository with submodules:
   ```bash
   git clone --recurse-submodules https://github.com/ShyVortex/OptiScaler-NR-PreSR-MFG.git
   cd OptiScaler-NR-PreSR-MFG
   ```
2. Open `OptiScaler.sln` in Visual Studio 2022.
3. Select **Release** and **x64** configuration.
4. Build the solution (`Ctrl + Shift + B`).
5. Output binaries will be generated in `bin/Release/`.

### Automated Verification Tests
This fork maintains an extensive suite of automated unit tests in `tests/`:
```bash
# Running the Linux/vkd3d-proton NVAPI CuModule bridge & PTX retargeting unit tests
g++ -std=c++23 -Wall -Wextra -Werror tests/nvapi_cumodule_bridge_unit.cpp -o run_cumodule_test && ./run_cumodule_test

# Example: Running the DLSS-NR model preset unit tests
g++ -std=c++20 tests/nr_model_preset_unit.cpp -o run_nr_test && ./run_nr_test
```

---

## 📜 Credits & Acknowledgements

This project represents the combined efforts, research, and breakthroughs of the open-source graphics and modding community:

- **[ShyVortex](https://github.com/ShyVortex)**: Author of [OptiScaler-NR-PreSR-MFG](https://github.com/ShyVortex/OptiScaler-NR-PreSR-MFG) and [DLSS Unlocked](https://github.com/ShyVortex/DLSS-Unlocked), the upstream base for this fork.
- **[dniminenn](https://github.com/dniminenn)**: Author of [dlssg-open](https://github.com/dniminenn/dlssg-open) (MIT), whose `vkd3d-proton` `CuModule` bridge, CUDA fatbin PTX retargeting, and ELF cubin twin substitution logic were adapted into OptiScaler's `NvApiCuModuleBridge`.
- **[PotatoOfDoom](https://github.com/PotatoOfDoom)**: Creator of [CyberFSR2](https://github.com/PotatoOfDoom/CyberFSR2), the foundational groundwork for modern upscaler translation.
- **[OptiScaler Team](https://github.com/optiscaler/OptiScaler)**: The revolutionary open-source upscaling and frame generation middleware framework.
- **[wilsjo2](https://github.com/wilsjo2)**: Early research and integration of the experimental DLSS-NR multipass proposal.
- **[Dagherbou](https://github.com/Dagherbou)**: Initial exploratory work on [OptiScaler_DLSSNR](https://github.com/Dagherbou/OptiScaler_DLSSNR).
- **[sdli1995](https://github.com/sdli1995)**: Author of `dlssg_for_sm86`, bringing Multi-Frame Generation kernels and modular runtimes to Turing and Ampere GPUs.
- **[ItsAdeline](https://github.com/ItsAdeline)**: Creator of `NVSmooth30`, unlocking driver-level Smooth Motion on GeForce RTX 30 series GPUs.
- **[RenoDX](https://github.com/clshortfuse/renodx)**: Advanced color management, tone mapping, and HDR processing shaders.
- **[FreeType Project](https://gitlab.freedesktop.org/freetype/freetype)**: Font rendering engine licensed under the [FTL](https://gitlab.freedesktop.org/freetype/freetype/-/blob/master/docs/FTL.TXT).
- **[SignPath Foundation](https://signpath.org/)**: Free code signing on Windows provided by [SignPath.io](https://signpath.io/).

---

## ⚖️ License

OptiScaler is licensed under the [GNU General Public License v3.0 (GPL-3.0)](LICENSE).  
Third-party libraries, SDK headers, and reverse-engineered components retain their respective licenses and notices.

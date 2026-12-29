#include "pch.h"
#include "input_system_internal.h"
#include <Config.h>
#include <low_latency/Reflex2Bridge.h>
#include <menu/menu_overlay_base.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <vector>
#include <hidusage.h>

namespace OptiInput
{

namespace
{
constexpr const wchar_t* ExternalRawInputSinkClassName = L"OptiInputExternalRawInputSink";
constexpr UINT MaxExternalRawInputMessagesPerFrame = 256;

HINSTANCE GetCurrentModuleHandle()
{
    HINSTANCE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&_state), &module);
    return module != nullptr ? module : GetModuleHandleW(nullptr);
}

LRESULT CALLBACK ExternalRawInputSinkWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_INPUT)
    {
        {
            std::unique_lock lock(_state.Mutex);
            if (hwnd == _state.ExternalRawInputSinkHwnd)
            {
                HandleRawInputLocked(reinterpret_cast<HRAWINPUT>(lParam));
                _state.ExternalRawInputSinkMessageCount++;
            }
        }

        // WM_INPUT documentation expects DefWindowProc to be called so the
        // system can perform raw-input cleanup. Do this even after consuming it.
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool RegisterExternalRawInputSinkClass()
{
    static ATOM atom = 0;

    if (atom != 0)
        return true;

    WNDCLASSEXW wc {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ExternalRawInputSinkWndProc;
    wc.hInstance = GetCurrentModuleHandle();
    wc.lpszClassName = ExternalRawInputSinkClassName;

    atom = RegisterClassExW(&wc);
    if (atom != 0)
        return true;

    const DWORD error = GetLastError();
    if (error == ERROR_CLASS_ALREADY_EXISTS)
        return true;

    LOG_WARN("external raw input sink RegisterClassExW failed error:{}", error);
    return false;
}

bool ShouldUseExternalRawInputSinkLocked()
{
    return _state.Initialized && _state.ExternalTargetProcess && _state.InputHwnd == nullptr &&
           _state.TargetHwnd != nullptr && IsWindow(_state.TargetHwnd);
}

bool IsExternalRawInputSinkOnCurrentThreadLocked()
{
    return _state.ExternalRawInputSinkHwnd != nullptr && _state.ExternalRawInputSinkThreadId == GetCurrentThreadId();
}

// --- Reflex 2 live pre-game raw mouse takeover -------------------------------
// With Reflex active, games read WM_INPUT once per frame right before simulation.
// Redirect the mouse registration to a dedicated high-priority message window so
// packets are recorded immediately on arrival, then re-posted to the game with
// a synthetic HRAWINPUT handle served from our ring buffer.
constexpr uintptr_t kReflex2MadeUpTag = 0x4657000000000000ull;
constexpr uintptr_t kReflex2MadeUpMask = 0xFFFF000000000000ull;
constexpr uint64_t kReflex2ArrivedCap = 16384;
constexpr wchar_t kReflex2LiveMouseClassName[] = L"OptiReflex2LiveMouseWnd";
constexpr USHORT kReflex2ButtonUpMask = RI_MOUSE_LEFT_BUTTON_UP | RI_MOUSE_RIGHT_BUTTON_UP | RI_MOUSE_MIDDLE_BUTTON_UP |
                                        RI_MOUSE_BUTTON_4_UP | RI_MOUSE_BUTTON_5_UP;

struct Reflex2ArrivedPacket
{
    RAWINPUTHEADER header {};
    RAWMOUSE mouse {};
    uint64_t reflexSeq = 0;
    uint64_t packetSeq = 0;
    bool consumed = false;
    bool leadDecided = false;
    bool isSettle = false;
    int32_t leadAppliedDx = 0;
    int32_t leadAppliedDy = 0;
    int64_t leadTotalX = 0;
    int64_t leadTotalY = 0;
};

static_assert(offsetof(RAWINPUT, data.mouse) == sizeof(RAWINPUTHEADER));

Reflex2ArrivedPacket g_reflex2Arrived[kReflex2ArrivedCap] {};
std::mutex g_reflex2LeadMutex;
USHORT g_reflex2EvictedButtonUps = 0; // guarded by g_reflex2LeadMutex
int64_t g_reflex2LastLeadTotalX = 0;  // guarded by g_reflex2LeadMutex
int64_t g_reflex2LastLeadTotalY = 0;  // guarded by g_reflex2LeadMutex
std::atomic<uint64_t> g_reflex2ArrivedCount { 0 };
std::atomic<HWND> g_reflex2MouseWnd { nullptr };
std::atomic<HWND> g_reflex2GameMouseHwnd { nullptr };
std::atomic<HWND> g_reflex2FallbackHwnd { nullptr };
std::atomic<DWORD> g_reflex2GameMouseFlags { 0 };
std::atomic<HANDLE> g_reflex2LastMouseDevice { nullptr };
std::atomic<bool> g_reflex2MouseTaken { false };
std::atomic<bool> g_reflex2ObserveOnly { false };
std::atomic<bool> g_reflex2ThreadStarted { false };
std::atomic<bool> g_reflex2UsesBufferedInput { false };
std::atomic<bool> g_reflex2HasLead { false };
constexpr UINT_PTR kReflex2SettleTimerId = 1;

bool IsCurrentProcessForeground(HWND* outFg = nullptr)
{
    const DWORD currentPid = GetCurrentProcessId();
    HWND fg = GetForegroundWindow();
    if (outFg != nullptr)
        *outFg = fg;
    if (fg == nullptr)
        return false;
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    return fgPid == currentPid;
}

bool IsReflex2SyntheticHandle(HRAWINPUT handle)
{
    return (reinterpret_cast<uintptr_t>(handle) & kReflex2MadeUpMask) == kReflex2MadeUpTag;
}

bool ReadReflex2SyntheticPacket(HRAWINPUT handle, UINT command, LPVOID data, PUINT size, UINT headerSize,
                                UINT& outResult, uint64_t* outReflexSeq, bool consumeEvicted = false)
{
    if (outReflexSeq != nullptr)
        *outReflexSeq = 0;

    const uint64_t seq = reinterpret_cast<uintptr_t>(handle) & ~kReflex2MadeUpMask;
    const UINT whole = (command == RID_HEADER) ? static_cast<UINT>(sizeof(RAWINPUTHEADER))
                                               : static_cast<UINT>(sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE));

    if (size == nullptr || headerSize != sizeof(RAWINPUTHEADER) || (command != RID_INPUT && command != RID_HEADER))
    {
        SetLastError(ERROR_INVALID_HANDLE);
        outResult = static_cast<UINT>(-1);
        return false;
    }

    bool invalidHandle = false;
    bool insufficientBuffer = false;
    {
        std::scoped_lock leadLock(g_reflex2LeadMutex);
        const uint64_t newest = g_reflex2ArrivedCount.load(std::memory_order_relaxed);
        const bool inRange = seq != 0 && seq <= newest && newest - seq < kReflex2ArrivedCap - 2;
        const Reflex2ArrivedPacket& pkt = g_reflex2Arrived[seq % kReflex2ArrivedCap];

        if (inRange && pkt.packetSeq == seq)
        {
            if (data == nullptr)
            {
                *size = whole;
                outResult = 0;
                return true;
            }

            if (*size < whole)
            {
                *size = whole;
                insufficientBuffer = true;
            }
            else
            {
                std::memcpy(data, &pkt, whole);
                if (outReflexSeq != nullptr)
                    *outReflexSeq = pkt.reflexSeq;
                outResult = whole;
                return true;
            }
        }
        else if (seq != 0 && seq <= newest && g_reflex2EvictedButtonUps != 0)
        {
            // Ring wrapped (or queue overflowed) before the game drained an unconsumed button-up.
            // Deliver the pending button-up bits on the first evicted synthetic handle (chronologically
            // older than any packet still in the ring) so held buttons don't stick.
            if (data == nullptr)
            {
                *size = whole;
                outResult = 0;
                return true;
            }

            if (*size < whole)
            {
                *size = whole;
                insufficientBuffer = true;
            }
            else
            {
                RAWINPUT recovered {};
                recovered.header.dwType = RIM_TYPEMOUSE;
                recovered.header.dwSize = static_cast<DWORD>(sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE));
                recovered.header.hDevice = g_reflex2LastMouseDevice.load(std::memory_order_acquire);
                recovered.data.mouse.ulButtons = g_reflex2EvictedButtonUps;
                recovered.data.mouse.usButtonFlags = g_reflex2EvictedButtonUps;
                std::memcpy(data, &recovered, whole);
                if (command == RID_INPUT && consumeEvicted)
                    g_reflex2EvictedButtonUps = 0;
                outResult = whole;
                return true;
            }
        }
        else
        {
            invalidHandle = true;
        }
    }

    if (insufficientBuffer)
    {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        outResult = static_cast<UINT>(-1);
        return false;
    }

    if (invalidHandle)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        outResult = static_cast<UINT>(-1);
        return false;
    }

    outResult = static_cast<UINT>(-1);
    return false;
}

uint64_t WriteReflex2ArrivedPacket(const Reflex2ArrivedPacket& src)
{
    std::scoped_lock leadLock(g_reflex2LeadMutex);
    const uint64_t seq = g_reflex2ArrivedCount.load(std::memory_order_relaxed) + 1;
    Reflex2ArrivedPacket& slot = g_reflex2Arrived[seq % kReflex2ArrivedCap];
    if (slot.packetSeq != 0 && !slot.consumed && (slot.mouse.usButtonFlags & kReflex2ButtonUpMask) != 0)
        g_reflex2EvictedButtonUps |= (slot.mouse.usButtonFlags & kReflex2ButtonUpMask);
    slot = src;
    slot.packetSeq = seq;
    g_reflex2ArrivedCount.store(seq, std::memory_order_release);
    return seq;
}

HWND ResolveReflex2TargetHwnd(HWND mouseWnd, bool front, HWND fg)
{
    HWND to = g_reflex2GameMouseHwnd.load(std::memory_order_acquire);
    if (to == nullptr || !IsWindow(to))
    {
        if (front && fg != nullptr && fg != mouseWnd && IsWindow(fg))
            to = fg;
        else
            to = g_reflex2FallbackHwnd.load(std::memory_order_acquire);
    }
    if (to == nullptr || to == mouseWnd || !IsWindow(to))
        return nullptr;
    return to;
}

LRESULT CALLBACK Reflex2LiveMouseWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_TIMER && wParam == kReflex2SettleTimerId)
    {
        if (g_reflex2MouseTaken.load(std::memory_order_acquire) &&
            (g_reflex2HasLead.load(std::memory_order_acquire) ||
             Config::Instance()->Reflex2DrawAhead.value_or_default() > 0.0f))
        {
            HWND fg = nullptr;
            if (!IsCurrentProcessForeground(&fg) || MenuOverlayBase::IsVisible())
                return 0;

            int32_t settleDx = 0;
            int32_t settleDy = 0;
            int64_t leadTotalX = 0;
            int64_t leadTotalY = 0;
            if (Reflex2Bridge::PollDrawAheadSettle(settleDx, settleDy, leadTotalX, leadTotalY))
            {
                g_reflex2HasLead.store(leadTotalX != 0 || leadTotalY != 0, std::memory_order_release);
                if (settleDx != 0 || settleDy != 0)
                {
                    HWND to = ResolveReflex2TargetHwnd(hwnd, true, fg);
                    if (to != nullptr)
                    {
                        const uint64_t rSeq = Reflex2Bridge::CurrentRawMouseSeq();
                        Reflex2ArrivedPacket pkt {};
                        pkt.header.dwType = RIM_TYPEMOUSE;
                        pkt.header.dwSize = static_cast<DWORD>(sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE));
                        pkt.header.hDevice = g_reflex2LastMouseDevice.load(std::memory_order_acquire);
                        pkt.mouse.lLastX = settleDx;
                        pkt.mouse.lLastY = settleDy;
                        pkt.reflexSeq = rSeq;
                        pkt.leadDecided = true;
                        pkt.isSettle = true;
                        pkt.leadTotalX = leadTotalX;
                        pkt.leadTotalY = leadTotalY;
                        const uint64_t seq = WriteReflex2ArrivedPacket(pkt);
                        PostMessageW(to, WM_INPUT, RIM_INPUT, static_cast<LPARAM>(kReflex2MadeUpTag | seq));
                    }
                }
            }
        }
        return 0;
    }

    if (msg == WM_INPUT)
    {
        struct RawBuf
        {
            RAWINPUTHEADER header;
            RAWMOUSE mouse;
            BYTE more[128];
        } raw {};
        UINT size = sizeof(raw);
        UINT readRes = static_cast<UINT>(-1);
        {
            ScopedHookBypass bypass;
            readRes = o_GetRawInputData != nullptr ? o_GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT,
                                                                       &raw, &size, sizeof(RAWINPUTHEADER))
                                                   : GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT,
                                                                     &raw, &size, sizeof(RAWINPUTHEADER));
        }

        if (readRes != static_cast<UINT>(-1) && raw.header.dwType == RIM_TYPEMOUSE)
        {
            if (raw.header.hDevice != nullptr)
                g_reflex2LastMouseDevice.store(raw.header.hDevice, std::memory_order_release);

            HWND fg = nullptr;
            const bool front = IsCurrentProcessForeground(&fg);
            const bool overlayVisible = MenuOverlayBase::IsVisible();

            if (g_reflex2ObserveOnly.load(std::memory_order_acquire) &&
                !g_reflex2MouseTaken.load(std::memory_order_acquire))
            {
                if (front && !overlayVisible && (raw.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0 &&
                    (raw.mouse.lLastX != 0 || raw.mouse.lLastY != 0))
                {
                    Reflex2Bridge::OnRawMouseDelta(raw.mouse.lLastX, raw.mouse.lLastY);
                }
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }

            HWND to = ResolveReflex2TargetHwnd(hwnd, front, fg);

            const DWORD gameFlags = g_reflex2GameMouseFlags.load(std::memory_order_relaxed);
            const bool wantsSink = (gameFlags & (RIDEV_INPUTSINK | RIDEV_EXINPUTSINK)) != 0;
            const bool passed = (to != nullptr) && (front || wantsSink);
            const bool relative = passed && (raw.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0;
            const bool trackForReflex = relative && front && !overlayVisible;

            uint64_t rSeq = 0;
            if (trackForReflex && (raw.mouse.lLastX != 0 || raw.mouse.lLastY != 0))
                rSeq = Reflex2Bridge::OnRawMouseArrived(raw.mouse.lLastX, raw.mouse.lLastY);
            else if (trackForReflex)
                rSeq = Reflex2Bridge::CurrentRawMouseSeq();

            Reflex2ArrivedPacket pkt {};
            pkt.header = raw.header;
            pkt.header.dwSize = static_cast<DWORD>(sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE));
            pkt.mouse = raw.mouse;
            pkt.reflexSeq = rSeq;
            pkt.consumed = !passed;
            const uint64_t seq = WriteReflex2ArrivedPacket(pkt);

            const BOOL posted = passed ? PostMessageW(to, WM_INPUT, front ? RIM_INPUT : RIM_INPUTSINK,
                                                      static_cast<LPARAM>(kReflex2MadeUpTag | seq))
                                       : FALSE;
            if (!posted)
            {
                int64_t preserveLeadX = 0;
                int64_t preserveLeadY = 0;
                {
                    std::scoped_lock leadLock(g_reflex2LeadMutex);
                    preserveLeadX = g_reflex2LastLeadTotalX;
                    preserveLeadY = g_reflex2LastLeadTotalY;
                    if (passed && (raw.mouse.usButtonFlags & kReflex2ButtonUpMask) != 0)
                    {
                        g_reflex2EvictedButtonUps |= (raw.mouse.usButtonFlags & kReflex2ButtonUpMask);
                        Reflex2ArrivedPacket& slot = g_reflex2Arrived[seq % kReflex2ArrivedCap];
                        if (slot.packetSeq == seq)
                            slot.consumed = true;
                    }
                }
                if (rSeq != 0)
                    Reflex2Bridge::OnRawMouseConsumed(rSeq, preserveLeadX, preserveLeadY);
            }
        }

        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

struct Reflex2MouseThreadStartCtx
{
    HANDLE readyEvent = nullptr;

    ~Reflex2MouseThreadStartCtx()
    {
        if (readyEvent != nullptr)
            CloseHandle(readyEvent);
    }
};

DWORD WINAPI Reflex2LiveMouseThreadProc(LPVOID param)
{
    std::shared_ptr<Reflex2MouseThreadStartCtx> ctx;
    if (param != nullptr)
    {
        auto* holder = static_cast<std::shared_ptr<Reflex2MouseThreadStartCtx>*>(param);
        ctx = std::move(*holder);
        delete holder;
    }

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    const HINSTANCE hInst = GetCurrentModuleHandle();
    WNDCLASSEXW wc {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = Reflex2LiveMouseWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kReflex2LiveMouseClassName;
    const ATOM atom = RegisterClassExW(&wc);
    if (atom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS)
    {
        HWND hwnd =
            CreateWindowExW(0, kReflex2LiveMouseClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr);
        if (hwnd != nullptr)
            g_reflex2MouseWnd.store(hwnd, std::memory_order_release);
    }

    if (ctx != nullptr && ctx->readyEvent != nullptr)
        SetEvent(ctx->readyEvent);
    ctx.reset();

    HWND hwnd = g_reflex2MouseWnd.load(std::memory_order_acquire);
    if (hwnd == nullptr)
        return 1;

    SetTimer(hwnd, kReflex2SettleTimerId, 4u, nullptr);
    MSG msg {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        DispatchMessageW(&msg);
    KillTimer(hwnd, kReflex2SettleTimerId);

    return 0;
}

void StartReflex2MouseThread()
{
    bool expected = false;
    if (!g_reflex2ThreadStarted.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return;

    auto ctx = std::make_shared<Reflex2MouseThreadStartCtx>();
    ctx->readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    auto* threadCtxHolder = new std::shared_ptr<Reflex2MouseThreadStartCtx>(ctx);
    HANDLE hThread = CreateThread(nullptr, 0, Reflex2LiveMouseThreadProc, threadCtxHolder, 0, nullptr);
    if (hThread == nullptr)
    {
        delete threadCtxHolder;
        g_reflex2ThreadStarted.store(false, std::memory_order_release);
        return;
    }

    if (ctx->readyEvent != nullptr)
        WaitForSingleObject(ctx->readyEvent, 2000);
    CloseHandle(hThread);

    if (g_reflex2MouseWnd.load(std::memory_order_acquire) == nullptr)
        LOG_WARN("Reflex2: failed to create live raw mouse message window");
}

bool RewriteMouseRegistrationIfWanted(RAWINPUTDEVICE& dev)
{
    if (!Config::Instance()->Reflex2FrameWarp.value_or_default() || !Reflex2Bridge::IsD3D12Ready() ||
        g_reflex2UsesBufferedInput.load(std::memory_order_acquire))
        return false;

    HWND mouseWnd = g_reflex2MouseWnd.load(std::memory_order_acquire);
    if (mouseWnd == nullptr)
        return false;

    if (dev.usUsagePage != HID_USAGE_PAGE_GENERIC || dev.usUsage != HID_USAGE_GENERIC_MOUSE)
        return false;

    if ((dev.dwFlags & (RIDEV_REMOVE | RIDEV_EXCLUDE | RIDEV_PAGEONLY | RIDEV_CAPTUREMOUSE)) != 0)
        return false;

    if (dev.hwndTarget == mouseWnd)
        return false;

    HWND extSink = nullptr;
    {
        std::unique_lock lock(_state.Mutex);
        extSink = _state.ExternalRawInputSinkHwnd;
    }
    if (extSink != nullptr && dev.hwndTarget == extSink)
        return false;

    dev.dwFlags = (dev.dwFlags & ~RIDEV_EXINPUTSINK) | RIDEV_INPUTSINK;
    dev.hwndTarget = mouseWnd;
    return true;
}

void CommitReflex2MouseTakeover(DWORD origFlags, HWND origTarget)
{
    bool shouldLog = false;
    {
        static std::mutex commitMutex;
        std::scoped_lock lock(commitMutex);
        const DWORD prevFlags = g_reflex2GameMouseFlags.exchange(origFlags, std::memory_order_acq_rel);
        const HWND prevTarget = g_reflex2GameMouseHwnd.exchange(origTarget, std::memory_order_acq_rel);
        g_reflex2ObserveOnly.store(false, std::memory_order_release);
        const bool wasTaken = g_reflex2MouseTaken.exchange(true, std::memory_order_acq_rel);
        shouldLog = !wasTaken || prevFlags != origFlags || prevTarget != origTarget;
    }

    if (shouldLog)
    {
        LOG_INFO("Reflex2: live raw mouse input takeover active (flags=0x{:X}, target={:p})",
                 static_cast<uint32_t>(origFlags), static_cast<void*>(origTarget));
    }
}

bool IsMouseWndCurrentlyRegistered(HWND mouseWnd)
{
    if (mouseWnd == nullptr)
        return true;

    UINT count = 0;
    const UINT queryRes = GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE));
    if (queryRes == static_cast<UINT>(-1) && GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        return true;

    if (count == 0)
        return false;

    if (count > 64)
        return true;

    std::array<RAWINPUTDEVICE, 64> devices {};
    if (GetRegisteredRawInputDevices(devices.data(), &count, sizeof(RAWINPUTDEVICE)) == static_cast<UINT>(-1))
        return true;

    for (UINT i = 0; i < count; ++i)
    {
        if (devices[i].usUsagePage == HID_USAGE_PAGE_GENERIC && devices[i].usUsage == HID_USAGE_GENERIC_MOUSE &&
            (devices[i].dwFlags & RIDEV_REMOVE) == 0 && devices[i].hwndTarget == mouseWnd)
        {
            return true;
        }
    }

    return false;
}

void ResetReflex2TakeoverState(bool resetLead)
{
    g_reflex2GameMouseFlags.store(0, std::memory_order_relaxed);
    g_reflex2GameMouseHwnd.store(nullptr, std::memory_order_release);
    if (resetLead)
    {
        {
            std::scoped_lock leadLock(g_reflex2LeadMutex);
            g_reflex2LastLeadTotalX = 0;
            g_reflex2LastLeadTotalY = 0;
        }
        g_reflex2HasLead.store(false, std::memory_order_release);
        Reflex2Bridge::ResetDrawAheadLead();
    }
}
} // namespace

bool IsReflex2SyntheticRawInput(HRAWINPUT handle) { return IsReflex2SyntheticHandle(handle); }

void MarkReflex2SyntheticConsumed(HRAWINPUT handle)
{
    if (!IsReflex2SyntheticHandle(handle))
        return;

    const uint64_t seq = reinterpret_cast<uintptr_t>(handle) & ~kReflex2MadeUpMask;
    if (seq == 0)
        return;

    uint64_t reflexSeq = 0;
    int64_t consumeLeadTotalX = 0;
    int64_t consumeLeadTotalY = 0;
    {
        std::scoped_lock leadLock(g_reflex2LeadMutex);
        const uint64_t newest = g_reflex2ArrivedCount.load(std::memory_order_relaxed);
        if (seq > newest || newest - seq >= kReflex2ArrivedCap - 2)
            return;

        Reflex2ArrivedPacket& pkt = g_reflex2Arrived[seq % kReflex2ArrivedCap];
        if (pkt.packetSeq != seq)
            return;

        pkt.consumed = true;
        reflexSeq = pkt.reflexSeq;
        consumeLeadTotalX = pkt.leadDecided ? pkt.leadTotalX : g_reflex2LastLeadTotalX;
        consumeLeadTotalY = pkt.leadDecided ? pkt.leadTotalY : g_reflex2LastLeadTotalY;
    }

    if (reflexSeq != 0)
        Reflex2Bridge::OnRawMouseConsumed(reflexSeq, consumeLeadTotalX, consumeLeadTotalY);
}

void UpdateReflex2FallbackHwnd(HWND hwnd) { g_reflex2FallbackHwnd.store(hwnd, std::memory_order_release); }

void RestoreReflex2OriginalMouseRegistration()
{
    const HWND mouseWnd = g_reflex2MouseWnd.load(std::memory_order_acquire);

    if (g_reflex2MouseTaken.exchange(false, std::memory_order_acq_rel))
    {
        RAWINPUTDEVICE orig {};
        orig.usUsagePage = HID_USAGE_PAGE_GENERIC;
        orig.usUsage = HID_USAGE_GENERIC_MOUSE;
        orig.dwFlags = g_reflex2GameMouseFlags.load(std::memory_order_relaxed);
        orig.hwndTarget = g_reflex2GameMouseHwnd.load(std::memory_order_relaxed);
        ResetReflex2TakeoverState(true);

        const bool origNeedsWindow = (orig.dwFlags & (RIDEV_INPUTSINK | RIDEV_EXINPUTSINK)) != 0;
        const bool origTargetValid =
            (orig.hwndTarget != nullptr) ? (IsWindow(orig.hwndTarget) != FALSE) : !origNeedsWindow;

        bool restored = false;
        if (origTargetValid)
        {
            ScopedHookBypass bypass;
            restored =
                (o_RegisterRawInputDevices != nullptr ? o_RegisterRawInputDevices(&orig, 1, sizeof(orig))
                                                      : RegisterRawInputDevices(&orig, 1, sizeof(orig))) != FALSE;
            if (!restored)
                LOG_WARN("Reflex2: failed to restore original raw mouse registration error:{}", GetLastError());
            else
                LOG_INFO("Reflex2: restored original raw mouse registration (flags=0x{:X}, target={:p})",
                         static_cast<uint32_t>(orig.dwFlags), static_cast<void*>(orig.hwndTarget));
        }
        else
        {
            LOG_WARN("Reflex2: original raw mouse target invalid (flags=0x{:X}, target={:p}); removing sink",
                     static_cast<uint32_t>(orig.dwFlags), static_cast<void*>(orig.hwndTarget));
        }

        if (!restored && IsMouseWndCurrentlyRegistered(mouseWnd))
        {
            RAWINPUTDEVICE rem {};
            rem.usUsagePage = HID_USAGE_PAGE_GENERIC;
            rem.usUsage = HID_USAGE_GENERIC_MOUSE;
            rem.dwFlags = RIDEV_REMOVE;
            rem.hwndTarget = nullptr;

            ScopedHookBypass bypass;
            const BOOL remOk = o_RegisterRawInputDevices != nullptr ? o_RegisterRawInputDevices(&rem, 1, sizeof(rem))
                                                                    : RegisterRawInputDevices(&rem, 1, sizeof(rem));
            if (!remOk)
                LOG_WARN("Reflex2: failed to remove stranded raw mouse sink error:{}", GetLastError());
            else
                LOG_INFO("Reflex2: removed stranded raw mouse sink registration");
        }
    }

    if (g_reflex2ObserveOnly.exchange(false, std::memory_order_acq_rel) && IsMouseWndCurrentlyRegistered(mouseWnd))
    {
        RAWINPUTDEVICE rem {};
        rem.usUsagePage = HID_USAGE_PAGE_GENERIC;
        rem.usUsage = HID_USAGE_GENERIC_MOUSE;
        rem.dwFlags = RIDEV_REMOVE;
        rem.hwndTarget = nullptr;

        ScopedHookBypass bypass;
        const BOOL ok = o_RegisterRawInputDevices != nullptr ? o_RegisterRawInputDevices(&rem, 1, sizeof(rem))
                                                             : RegisterRawInputDevices(&rem, 1, sizeof(rem));
        if (!ok)
            LOG_WARN("Reflex2: failed to remove observe-only raw mouse fallback error:{}", GetLastError());
        else
            LOG_INFO("Reflex2: removed observe-only raw mouse fallback");
    }
}

Reflex2MousePath GetReflex2MousePath()
{
    if (g_reflex2UsesBufferedInput.load(std::memory_order_acquire))
        return Reflex2MousePath::Buffered;
    if (g_reflex2MouseTaken.load(std::memory_order_acquire))
        return Reflex2MousePath::LiveTakeover;
    if (g_reflex2ObserveOnly.load(std::memory_order_acquire))
        return Reflex2MousePath::ObserveOnly;
    return Reflex2MousePath::Inactive;
}

void ResetReflex2MouseHook()
{
    g_reflex2UsesBufferedInput.store(false, std::memory_order_release);
    RestoreReflex2OriginalMouseRegistration();
    LOG_INFO("Reflex2: mouse hook reset requested (buffered-input latch cleared)");
}

void EnsureReflex2ObserveMouseFallback()
{
    if (!Config::Instance()->Reflex2FrameWarp.value_or_default() || !Reflex2Bridge::IsD3D12Ready() ||
        g_reflex2MouseTaken.load(std::memory_order_acquire) || g_reflex2ObserveOnly.load(std::memory_order_acquire) ||
        g_reflex2UsesBufferedInput.load(std::memory_order_acquire))
    {
        return;
    }

    StartReflex2MouseThread();
    HWND mouseWnd = g_reflex2MouseWnd.load(std::memory_order_acquire);
    if (mouseWnd == nullptr)
        return;

    UINT count = 0;
    const UINT queryRes = GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE));
    if (queryRes == static_cast<UINT>(-1) && GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        return;

    if (count > 0 && count <= 64)
    {
        std::array<RAWINPUTDEVICE, 64> devices {};
        if (GetRegisteredRawInputDevices(devices.data(), &count, sizeof(RAWINPUTDEVICE)) != static_cast<UINT>(-1))
        {
            for (UINT i = 0; i < count; ++i)
            {
                if (devices[i].usUsagePage == HID_USAGE_PAGE_GENERIC && devices[i].usUsage == HID_USAGE_GENERIC_MOUSE &&
                    (devices[i].dwFlags & (RIDEV_REMOVE | RIDEV_EXCLUDE)) == 0)
                {
                    return;
                }
            }
        }
    }

    RAWINPUTDEVICE dev {};
    dev.usUsagePage = HID_USAGE_PAGE_GENERIC;
    dev.usUsage = HID_USAGE_GENERIC_MOUSE;
    dev.dwFlags = RIDEV_INPUTSINK;
    dev.hwndTarget = mouseWnd;

    BOOL ok = FALSE;
    {
        ScopedHookBypass bypass;
        ok = o_RegisterRawInputDevices != nullptr ? o_RegisterRawInputDevices(&dev, 1, sizeof(dev))
                                                  : RegisterRawInputDevices(&dev, 1, sizeof(dev));
    }

    if (ok)
    {
        g_reflex2ObserveOnly.store(true, std::memory_order_release);
        LOG_INFO("Reflex2: observe-only raw mouse fallback active (no game WM_INPUT mouse registration)");
    }
    else
    {
        LOG_WARN("Reflex2: observe-only raw mouse fallback registration failed error:{}", GetLastError());
    }
}

void EnsureReflex2LiveMouseTakeover()
{
    if (!Config::Instance()->Reflex2FrameWarp.value_or_default() || !Reflex2Bridge::IsD3D12Ready() ||
        g_reflex2UsesBufferedInput.load(std::memory_order_acquire))
        return;

    {
        std::unique_lock lock(_state.Mutex);
        HWND fb = _state.InputHwnd != nullptr ? _state.InputHwnd : _state.TargetHwnd;
        if (fb != nullptr)
            g_reflex2FallbackHwnd.store(fb, std::memory_order_release);
    }

    StartReflex2MouseThread();
    if (g_reflex2MouseTaken.load(std::memory_order_acquire) ||
        g_reflex2MouseWnd.load(std::memory_order_acquire) == nullptr)
    {
        return;
    }

    UINT count = 0;
    const UINT queryRes = GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE));
    if (queryRes == static_cast<UINT>(-1) && GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        return;

    if (count == 0 || count > 64)
        return;

    std::array<RAWINPUTDEVICE, 64> devices {};
    if (GetRegisteredRawInputDevices(devices.data(), &count, sizeof(RAWINPUTDEVICE)) == static_cast<UINT>(-1))
        return;

    for (UINT i = 0; i < count; ++i)
    {
        const DWORD origFlags = devices[i].dwFlags;
        const HWND origTarget = devices[i].hwndTarget;
        if (!RewriteMouseRegistrationIfWanted(devices[i]))
            continue;

        BOOL ok = FALSE;
        {
            ScopedHookBypass bypass;
            ok = o_RegisterRawInputDevices != nullptr
                     ? o_RegisterRawInputDevices(&devices[i], 1, sizeof(RAWINPUTDEVICE))
                     : RegisterRawInputDevices(&devices[i], 1, sizeof(RAWINPUTDEVICE));
        }

        if (ok)
        {
            CommitReflex2MouseTakeover(origFlags, origTarget);
        }
        else
        {
            LOG_WARN("Reflex2: live raw mouse takeover failed error:{}", GetLastError());
        }
        return;
    }
}

void RemoveExternalRawInputSinkLocked()
{
    if (_state.ExternalRawInputSinkHwnd != nullptr)
    {
        if (_state.ExternalRawInputSinkThreadId == GetCurrentThreadId())
        {
            LOG_INFO("destroying external raw input sink hwnd:{}", static_cast<void*>(_state.ExternalRawInputSinkHwnd));
            DestroyWindow(_state.ExternalRawInputSinkHwnd);
        }
        else
        {
            LOG_WARN("external raw input sink hwnd:{} was created on thread {} and cannot be destroyed from thread {}",
                     static_cast<void*>(_state.ExternalRawInputSinkHwnd), _state.ExternalRawInputSinkThreadId,
                     GetCurrentThreadId());
        }
    }

    _state.ExternalRawInputSinkHwnd = nullptr;
    _state.ExternalRawInputSinkThreadId = 0;
    _state.ExternalRawInputSinkRegistered = false;
    _state.ExternalRawInputSinkPumpUsedThisFrame = false;
}

void EnsureExternalRawInputSinkLocked()
{
    if (!ShouldUseExternalRawInputSinkLocked())
    {
        if (_state.ExternalRawInputSinkHwnd != nullptr || _state.ExternalRawInputSinkRegistered)
            RemoveExternalRawInputSinkLocked();

        return;
    }

    if (_state.ExternalRawInputSinkRegistered && _state.ExternalRawInputSinkHwnd != nullptr)
        return;

    if (!RegisterExternalRawInputSinkClass())
        return;

    const HINSTANCE module = GetCurrentModuleHandle();
    HWND hwnd = CreateWindowExW(0, ExternalRawInputSinkClassName, L"OptiInput External RawInput Sink", WS_POPUP, 0, 0,
                                1, 1, nullptr, nullptr, module, nullptr);

    if (hwnd == nullptr)
    {
        LOG_WARN("external raw input sink CreateWindowExW failed error:{}", GetLastError());
        return;
    }

    RAWINPUTDEVICE devices[2] {};
    devices[0].usUsagePage = HID_USAGE_PAGE_GENERIC;
    devices[0].usUsage = HID_USAGE_GENERIC_MOUSE;
    devices[0].dwFlags = RIDEV_INPUTSINK;
    devices[0].hwndTarget = hwnd;

    devices[1].usUsagePage = HID_USAGE_PAGE_GENERIC;
    devices[1].usUsage = HID_USAGE_GENERIC_KEYBOARD;
    devices[1].dwFlags = RIDEV_INPUTSINK;
    devices[1].hwndTarget = hwnd;

    BOOL registered = FALSE;
    {
        ScopedHookBypass bypass;
        registered = o_RegisterRawInputDevices != nullptr
                         ? o_RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE))
                         : RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE));
    }

    if (!registered)
    {
        const DWORD error = GetLastError();
        LOG_WARN("external raw input sink RegisterRawInputDevices failed hwnd:{} error:{}", static_cast<void*>(hwnd),
                 error);
        DestroyWindow(hwnd);
        return;
    }

    _state.ExternalRawInputSinkHwnd = hwnd;
    _state.ExternalRawInputSinkThreadId = GetCurrentThreadId();
    _state.ExternalRawInputSinkRegistered = true;

    g_reflex2ObserveOnly.store(false, std::memory_order_release);
    if (g_reflex2MouseTaken.exchange(false, std::memory_order_acq_rel))
        ResetReflex2TakeoverState(true);

    LOG_INFO("external raw input sink registered hwnd:{} threadId:{} target:{} targetPid:{}", static_cast<void*>(hwnd),
             _state.ExternalRawInputSinkThreadId, static_cast<void*>(_state.TargetHwnd), _state.TargetProcessId);
}

void PumpExternalRawInputSinkLocked()
{
    _state.ExternalRawInputSinkPumpUsedThisFrame = false;

    if (!_state.ExternalRawInputSinkRegistered || _state.ExternalRawInputSinkHwnd == nullptr)
        return;

    if (!IsExternalRawInputSinkOnCurrentThreadLocked())
    {
        OPTIINPUT_LOG_VERBOSE("external raw input sink pump skipped hwnd:{} ownerThread:{} currentThread:{}",
                              static_cast<void*>(_state.ExternalRawInputSinkHwnd), _state.ExternalRawInputSinkThreadId,
                              GetCurrentThreadId());
        return;
    }

    MSG msg {};
    UINT pumped = 0;

    for (; pumped < MaxExternalRawInputMessagesPerFrame; pumped++)
    {
        BOOL hasMessage = FALSE;
        {
            ScopedHookBypass bypass;
            hasMessage = o_PeekMessageW != nullptr
                             ? o_PeekMessageW(&msg, _state.ExternalRawInputSinkHwnd, 0, 0, PM_REMOVE)
                             : PeekMessageW(&msg, _state.ExternalRawInputSinkHwnd, 0, 0, PM_REMOVE);
        }

        if (!hasMessage)
            break;

        if (msg.message == WM_INPUT)
        {
            HandleRawInputLocked(reinterpret_cast<HRAWINPUT>(msg.lParam));
            _state.ExternalRawInputSinkMessageCount++;
            DefWindowProcW(msg.hwnd, msg.message, msg.wParam, msg.lParam);
        }
        else
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (pumped == 0)
        return;

    _state.ExternalRawInputSinkPumpUsedThisFrame = true;
    _state.ExternalRawInputSinkPumpFrameCount++;
    OPTIINPUT_LOG_VERBOSE("external raw input sink pumped messages:{}", pumped);
}

void AccumulateExternalRawMouseDeltaLocked(const RAWMOUSE& mouse)
{
    if (!_state.ExternalRawInputSinkRegistered || !_state.ExternalTargetProcess || _state.InputHwnd != nullptr ||
        !_state.Focused)
    {
        return;
    }

    if ((mouse.usFlags & MOUSE_MOVE_ABSOLUTE) != 0)
        return;

    if (mouse.lLastX == 0 && mouse.lLastY == 0)
        return;

    _state.ExternalPendingMouseDeltaX += mouse.lLastX;
    _state.ExternalPendingMouseDeltaY += mouse.lLastY;
    _state.ExternalMouseDeltaEventCount++;
    _state.ExternalVirtualMouseActive = true;

    OPTIINPUT_LOG_VERBOSE("external raw mouse delta=({}, {}) accumulated=({}, {})", mouse.lLastX, mouse.lLastY,
                          _state.ExternalPendingMouseDeltaX, _state.ExternalPendingMouseDeltaY);
}

void ResetRawInputBlockStateLocked()
{
    OPTIINPUT_LOG_VERBOSE("reset raw/windows-hook blocked-down state");
    _state.RawKeyboardBlockedDown = {};
    _state.RawMouseBlockedDown = {};
    _state.WindowsHookKeyboardBlockedDown = {};
    _state.WindowsHookMouseBlockedDown = {};
}

void ResetRawInputSanitizeCacheLocked()
{
    _state.RawInputSanitizeCache = {};
    _state.RawInputSanitizeCacheWriteIndex = 0;
}

RawSanitizeAction GetRawKeyboardSanitizeActionLocked(const RAWKEYBOARD& keyboard)
{
    if (!ShouldBlockKeyboardInputLocked())
        return RawSanitizeAction::Pass;

    const int vk = NormalizeRawKeyboardVirtualKey(keyboard);

    // Unknown key while menu is open: safest is to hide it from the game.
    if (vk <= 0 || vk >= 256)
        return RawSanitizeAction::SanitizeAll;

    const bool released = (keyboard.Flags & RI_KEY_BREAK) != 0;

    if (!released)
    {
        // A repeat arriving after the menu opens is not a blocked press if the key was already held.
        // In that case the game saw the original press and must still receive the matching release.
        if (!_state.Keys[vk].Down)
            _state.RawKeyboardBlockedDown[vk] = true;

        return RawSanitizeAction::SanitizeAll;
    }

    const bool wasBlockedDown = _state.RawKeyboardBlockedDown[vk];
    _state.RawKeyboardBlockedDown[vk] = false;

    return wasBlockedDown ? RawSanitizeAction::SanitizeAll : RawSanitizeAction::Pass;
}

void HandleRawMouseButtonPairLocked(USHORT flags, USHORT downFlag, USHORT upFlag, int button, bool& shouldSanitize,
                                    USHORT& allowedButtonUpFlags)
{
    if ((flags & downFlag) != 0)
    {
        _state.RawMouseBlockedDown[button] = true;
        shouldSanitize = true;
    }

    if ((flags & upFlag) != 0)
    {
        const bool wasBlockedDown = _state.RawMouseBlockedDown[button];
        _state.RawMouseBlockedDown[button] = false;

        if (wasBlockedDown)
        {
            shouldSanitize = true;
        }
        else
        {
            allowedButtonUpFlags |= upFlag;
        }
    }
}

RawMouseSanitizeResult GetRawMouseSanitizeActionLocked(const RAWMOUSE& mouse)
{
    RawMouseSanitizeResult result {};

    if (!ShouldBlockMouseInputLocked())
        return result;

    const USHORT flags = mouse.usButtonFlags;

    bool shouldSanitize = false;
    USHORT allowedButtonUpFlags = 0;

    HandleRawMouseButtonPairLocked(flags, RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_LEFT_BUTTON_UP, 0, shouldSanitize,
                                   allowedButtonUpFlags);

    HandleRawMouseButtonPairLocked(flags, RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_UP, 1, shouldSanitize,
                                   allowedButtonUpFlags);

    HandleRawMouseButtonPairLocked(flags, RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP, 2, shouldSanitize,
                                   allowedButtonUpFlags);

    HandleRawMouseButtonPairLocked(flags, RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP, 3, shouldSanitize,
                                   allowedButtonUpFlags);

    HandleRawMouseButtonPairLocked(flags, RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP, 4, shouldSanitize,
                                   allowedButtonUpFlags);

    const bool hasMovement = mouse.lLastX != 0 || mouse.lLastY != 0;

    const bool hasWheel = (flags & RI_MOUSE_WHEEL) != 0 || (flags & RI_MOUSE_HWHEEL) != 0;

    if (hasMovement || hasWheel)
        shouldSanitize = true;

    if (!shouldSanitize)
        return result;

    result.AllowedButtonUpFlags = allowedButtonUpFlags;

    if (allowedButtonUpFlags != 0)
        result.Action = RawSanitizeAction::SanitizeMouseKeepAllowedButtonUps;
    else
        result.Action = RawSanitizeAction::SanitizeAll;

    return result;
}

RawSanitizeAction GetRawInputSanitizeActionLocked(const RAWINPUT& input, USHORT* allowedMouseButtonUpFlags)
{
    if (allowedMouseButtonUpFlags != nullptr)
        *allowedMouseButtonUpFlags = 0;

    switch (input.header.dwType)
    {
    case RIM_TYPEMOUSE:
    {
        const RawMouseSanitizeResult mouseResult = GetRawMouseSanitizeActionLocked(input.data.mouse);

        if (allowedMouseButtonUpFlags != nullptr)
            *allowedMouseButtonUpFlags = mouseResult.AllowedButtonUpFlags;

        return mouseResult.Action;
    }

    case RIM_TYPEKEYBOARD:
    {
        return GetRawKeyboardSanitizeActionLocked(input.data.keyboard);
    }

    default:
    {
        return RawSanitizeAction::Pass;
    }
    }
}

RawInputSanitizeDecision GetRawInputSanitizeDecisionLocked(HRAWINPUT rawInput, const RAWINPUT& input)
{
    if (rawInput != nullptr)
    {
        for (const RawInputSanitizeDecision& cachedDecision : _state.RawInputSanitizeCache)
        {
            if (cachedDecision.Handle == rawInput)
                return cachedDecision;
        }
    }

    RawInputSanitizeDecision decision {};
    decision.Handle = rawInput;
    decision.Action = GetRawInputSanitizeActionLocked(input, &decision.AllowedMouseButtonUpFlags);

    if (rawInput != nullptr)
    {
        _state.RawInputSanitizeCache[_state.RawInputSanitizeCacheWriteIndex] = decision;
        _state.RawInputSanitizeCacheWriteIndex =
            (_state.RawInputSanitizeCacheWriteIndex + 1) % _state.RawInputSanitizeCache.size();
    }

    return decision;
}

void RecordRawInputSanitizeCounterLocked(const RAWINPUT& input, RawSanitizeAction action)
{
    switch (input.header.dwType)
    {
    case RIM_TYPEMOUSE:
    {
        if (action == RawSanitizeAction::Pass)
            _state.RawMousePassedCount++;
        else if (action == RawSanitizeAction::SanitizeMouseKeepAllowedButtonUps)
            _state.RawMousePartialPassedCount++;
        else
            _state.RawMouseSanitizedCount++;

        break;
    }

    case RIM_TYPEKEYBOARD:
    {
        if (action == RawSanitizeAction::Pass)
            _state.RawKeyboardPassedCount++;
        else
            _state.RawKeyboardSanitizedCount++;

        break;
    }

    default:
    {
        break;
    }
    }
}

bool IsRawInputPacketReadable(const RAWINPUT& input, UINT availableSize)
{
    const UINT headerSize = static_cast<UINT>(sizeof(RAWINPUTHEADER));

    if (availableSize < headerSize)
        return false;

    const UINT packetSize = input.header.dwSize;

    if (packetSize < headerSize || packetSize > availableSize)
        return false;

    const UINT dataOffset = static_cast<UINT>(offsetof(RAWINPUT, data));

    switch (input.header.dwType)
    {
    case RIM_TYPEMOUSE:
    {
        const UINT mousePacketSize = dataOffset + static_cast<UINT>(sizeof(RAWMOUSE));
        return packetSize >= mousePacketSize;
    }

    case RIM_TYPEKEYBOARD:
    {
        const UINT keyboardPacketSize = dataOffset + static_cast<UINT>(sizeof(RAWKEYBOARD));
        return packetSize >= keyboardPacketSize;
    }

    case RIM_TYPEHID:
    {
        return packetSize >= dataOffset;
    }

    default:
    {
        return true;
    }
    }
}

void TrackRawInputDeviceRegistrationLocked(const RAWINPUTDEVICE& device)
{
    OPTIINPUT_LOG_VERBOSE("raw registration usagePage:{} usage:{} flags:{:#x} hwnd:{}", device.usUsagePage,
                          device.usUsage, static_cast<unsigned>(device.dwFlags), static_cast<void*>(device.hwndTarget));

    if (device.usUsagePage != HID_USAGE_PAGE_GENERIC)
        return;

    const bool remove = (device.dwFlags & RIDEV_REMOVE) != 0;

    if (device.usUsage == HID_USAGE_GENERIC_MOUSE)
    {
        if (remove)
        {
            _state.RawMouseTargetHwnd = nullptr;
            _state.RawMouseFlags = 0;
            _state.RawMouseRegistered = false;
            _state.RawMouseNoLegacy = false;
            _state.RawMouseInputSink = false;
            _state.RawMouseCaptureMouse = false;
            return;
        }

        _state.RawMouseTargetHwnd = device.hwndTarget;
        _state.RawMouseFlags = device.dwFlags;
        _state.RawMouseRegistered = true;
        _state.RawMouseNoLegacy = (device.dwFlags & RIDEV_NOLEGACY) != 0;
        _state.RawMouseInputSink = (device.dwFlags & RIDEV_INPUTSINK) != 0 || (device.dwFlags & RIDEV_EXINPUTSINK) != 0;
        _state.RawMouseCaptureMouse = (device.dwFlags & RIDEV_CAPTUREMOUSE) != 0;

        return;
    }

    if (device.usUsage == HID_USAGE_GENERIC_KEYBOARD)
    {
        if (remove)
        {
            _state.RawKeyboardTargetHwnd = nullptr;
            _state.RawKeyboardFlags = 0;
            _state.RawKeyboardRegistered = false;
            _state.RawKeyboardNoLegacy = false;
            _state.RawKeyboardInputSink = false;
            return;
        }

        _state.RawKeyboardTargetHwnd = device.hwndTarget;
        _state.RawKeyboardFlags = device.dwFlags;
        _state.RawKeyboardRegistered = true;
        _state.RawKeyboardNoLegacy = (device.dwFlags & RIDEV_NOLEGACY) != 0;
        _state.RawKeyboardInputSink =
            (device.dwFlags & RIDEV_INPUTSINK) != 0 || (device.dwFlags & RIDEV_EXINPUTSINK) != 0;

        return;
    }
}

void UpdateStateFromRawMouseLocked(const RAWMOUSE& mouse)
{
    AccumulateExternalRawMouseDeltaLocked(mouse);

    const DWORD time = GetTickCount();

    if (mouse.usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN)
        SetMouseDown(0, time, ShouldBlockMouseInputLocked());

    if (mouse.usButtonFlags & RI_MOUSE_LEFT_BUTTON_UP)
        SetMouseUpStateOnly(0, time);

    if (mouse.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_DOWN)
        SetMouseDown(1, time, ShouldBlockMouseInputLocked());

    if (mouse.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_UP)
        SetMouseUpStateOnly(1, time);

    if (mouse.usButtonFlags & RI_MOUSE_MIDDLE_BUTTON_DOWN)
        SetMouseDown(2, time, ShouldBlockMouseInputLocked());

    if (mouse.usButtonFlags & RI_MOUSE_MIDDLE_BUTTON_UP)
        SetMouseUpStateOnly(2, time);

    if (mouse.usButtonFlags & RI_MOUSE_BUTTON_4_DOWN)
        SetMouseDown(3, time, ShouldBlockMouseInputLocked());

    if (mouse.usButtonFlags & RI_MOUSE_BUTTON_4_UP)
        SetMouseUpStateOnly(3, time);

    if (mouse.usButtonFlags & RI_MOUSE_BUTTON_5_DOWN)
        SetMouseDown(4, time, ShouldBlockMouseInputLocked());

    if (mouse.usButtonFlags & RI_MOUSE_BUTTON_5_UP)
        SetMouseUpStateOnly(4, time);

    if (mouse.usButtonFlags & RI_MOUSE_WHEEL)
    {
        _state.MouseWheel += static_cast<SHORT>(mouse.usButtonData) / static_cast<float>(WHEEL_DELTA);
    }

    if (mouse.usButtonFlags & RI_MOUSE_HWHEEL)
    {
        // Optional later:
        // Add horizontal wheel state if you want to feed ImGui AddMouseWheelEvent(x, y).
    }
}

int NormalizeRawKeyboardVirtualKey(const RAWKEYBOARD& keyboard)
{
    int vk = static_cast<int>(keyboard.VKey);

    if (vk <= 0 || vk >= 256)
        return 0;

    if (vk == VK_SHIFT)
    {
        vk = static_cast<int>(MapVirtualKeyW(keyboard.MakeCode, MAPVK_VSC_TO_VK_EX));
    }
    else if (vk == VK_CONTROL)
    {
        const bool extended = (keyboard.Flags & RI_KEY_E0) != 0;
        vk = extended ? VK_RCONTROL : VK_LCONTROL;
    }
    else if (vk == VK_MENU)
    {
        const bool extended = (keyboard.Flags & RI_KEY_E0) != 0;
        vk = extended ? VK_RMENU : VK_LMENU;
    }

    if (vk <= 0 || vk >= 256)
        return 0;

    return vk;
}

void UpdateStateFromRawKeyboardLocked(const RAWKEYBOARD& keyboard)
{
    const int vk = NormalizeRawKeyboardVirtualKey(keyboard);

    if (vk <= 0 || vk >= 256)
        return;

    const bool released = (keyboard.Flags & RI_KEY_BREAK) != 0;
    const DWORD time = GetTickCount();

    if (released)
        SetKeyUpStateOnly(vk, GetTickCount());
    else
        SetKeyDown(vk, GetTickCount(), ShouldBlockKeyboardInputLocked());
}

void UpdateStateFromRawInputLocked(const RAWINPUT& input)
{
    _state.ReceivedRawInputThisFrame = true;
    _state.ReceivedAnyInputThisFrame = true;

    switch (input.header.dwType)
    {
    case RIM_TYPEMOUSE:
    {
        UpdateStateFromRawMouseLocked(input.data.mouse);
        break;
    }

    case RIM_TYPEKEYBOARD:
    {
        UpdateStateFromRawKeyboardLocked(input.data.keyboard);
        break;
    }

    default:
    {
        break;
    }
    }
}

bool HandleRawInputLocked(HRAWINPUT rawInputHandle)
{
    if (rawInputHandle == nullptr)
        return false;

    UINT size = 0;
    const bool isSynthetic = IsReflex2SyntheticHandle(rawInputHandle);

    if (isSynthetic)
    {
        UINT queryResult = static_cast<UINT>(-1);
        if (!ReadReflex2SyntheticPacket(rawInputHandle, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER), queryResult,
                                        nullptr) ||
            queryResult != 0)
        {
            return false;
        }
    }
    else
    {
        ScopedHookBypass bypass;

        const UINT queryResult = o_GetRawInputData(rawInputHandle, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER));

        if (queryResult != 0)
            return false;
    }

    if (size == 0)
        return false;

    std::vector<BYTE> buffer(size);

    UINT readSize = size;

    if (isSynthetic)
    {
        UINT readResult = static_cast<UINT>(-1);
        if (!ReadReflex2SyntheticPacket(rawInputHandle, RID_INPUT, buffer.data(), &readSize, sizeof(RAWINPUTHEADER),
                                        readResult, nullptr) ||
            readResult == static_cast<UINT>(-1) || readResult != size)
        {
            return false;
        }
    }
    else
    {
        ScopedHookBypass bypass;

        const UINT readResult =
            o_GetRawInputData(rawInputHandle, RID_INPUT, buffer.data(), &readSize, sizeof(RAWINPUTHEADER));

        if (readResult == static_cast<UINT>(-1))
            return false;

        if (readResult != size)
            return false;
    }

    const RAWINPUT* input = reinterpret_cast<const RAWINPUT*>(buffer.data());

    // Decide before updating aggregate state: the blocked-down bookkeeping describes the state
    // before this packet. The same decision is cached by HRAWINPUT and reused by GetRawInputData.
    const RawInputSanitizeDecision decision = GetRawInputSanitizeDecisionLocked(rawInputHandle, *input);

    // A fully-passed keyboard packet can contain an owed key-up. A partially-sanitized mouse packet
    // can contain owed button-up(s) while movement/new presses are removed. In both cases WM_INPUT
    // must reach the game so it gets a chance to call GetRawInputData and receive the sanitized data.
    const bool mustReachGame =
        (input->header.dwType == RIM_TYPEKEYBOARD && decision.Action == RawSanitizeAction::Pass) ||
        (input->header.dwType == RIM_TYPEMOUSE &&
         decision.Action == RawSanitizeAction::SanitizeMouseKeepAllowedButtonUps);

    UpdateStateFromRawInputLocked(*input);

    return mustReachGame;
}

void ApplyRawInputSanitizeActionLocked(RAWINPUT& input, RawSanitizeAction action, USHORT allowedMouseButtonUpFlags)
{
    switch (action)
    {
    case RawSanitizeAction::Pass:
    {
        return;
    }

    case RawSanitizeAction::SanitizeAll:
    {
        if (input.header.dwType == RIM_TYPEMOUSE)
            SanitizeRawMouseAllLocked(input);
        else if (input.header.dwType == RIM_TYPEKEYBOARD)
            SanitizeRawKeyboardLocked(input);

        return;
    }

    case RawSanitizeAction::SanitizeMouseKeepAllowedButtonUps:
    {
        if (input.header.dwType == RIM_TYPEMOUSE)
        {
            SanitizeRawMouseKeepAllowedButtonUpsLocked(input, allowedMouseButtonUpFlags);
        }

        return;
    }
    }
}

void SanitizeRawMouseAllLocked(RAWINPUT& input)
{
    input.header.hDevice = nullptr;
    input.header.wParam = RIM_INPUTSINK;

    RAWMOUSE& mouse = input.data.mouse;

    mouse.usFlags = 0;
    mouse.ulButtons = 0;
    mouse.usButtonFlags = 0;
    mouse.usButtonData = 0;
    mouse.ulRawButtons = 0;
    mouse.lLastX = 0;
    mouse.lLastY = 0;
    mouse.ulExtraInformation = 0;
}

void SanitizeRawMouseKeepAllowedButtonUpsLocked(RAWINPUT& input, USHORT allowedButtonUpFlags)
{
    RAWMOUSE& mouse = input.data.mouse;

    // Preserve input.header.hDevice and input.header.wParam here.
    // This packet is intentionally still visible to the game as a real raw
    // mouse packet so it can receive the release that prevents stuck state.

    mouse.usFlags = 0;

    // Preserve only button-up flags that are needed to prevent stuck game state.
    mouse.ulButtons = allowedButtonUpFlags;
    mouse.usButtonFlags = allowedButtonUpFlags;

    // Button-up flags do not need wheel data.
    mouse.usButtonData = 0;

    mouse.ulRawButtons = 0;

    // Block camera movement.
    mouse.lLastX = 0;
    mouse.lLastY = 0;

    mouse.ulExtraInformation = 0;
}

void SanitizeRawKeyboardLocked(RAWINPUT& input)
{
    input.header.hDevice = nullptr;
    input.header.wParam = RIM_INPUTSINK;

    RAWKEYBOARD& keyboard = input.data.keyboard;

    keyboard.MakeCode = 0;
    keyboard.Flags = RI_KEY_BREAK;
    keyboard.Reserved = 0;
    keyboard.VKey = 0;
    keyboard.Message = WM_KEYUP;
    keyboard.ExtraInformation = 0;
}

UINT WINAPI hkGetRawInputData(HRAWINPUT rawInput, UINT command, LPVOID data, PUINT size, UINT headerSize)
{
    const bool isSynthetic = IsReflex2SyntheticHandle(rawInput);
    UINT result = static_cast<UINT>(-1);
    uint64_t syntheticReflexSeq = 0;

    if (isSynthetic)
    {
        ReadReflex2SyntheticPacket(rawInput, command, data, size, headerSize, result, &syntheticReflexSeq,
                                   bypassHookDepth == 0);
    }
    else
    {
        result = o_GetRawInputData(rawInput, command, data, size, headerSize);
    }

    if (result == static_cast<UINT>(-1))
        return result;

    if (command != RID_INPUT)
        return result;

    if (data == nullptr)
        return result;

    if (result < static_cast<UINT>(sizeof(RAWINPUTHEADER)))
        return result;

    RAWINPUT* input = reinterpret_cast<RAWINPUT*>(data);

    if (!IsRawInputPacketReadable(*input, result))
        return result;

    bool shouldConsumeSynthetic = false;
    int64_t consumeLeadTotalX = 0;
    int64_t consumeLeadTotalY = 0;
    {
        std::unique_lock lock(_state.Mutex);

        if (bypassHookDepth == 0)
        {
            // A game may query the same HRAWINPUT more than once. Reuse the
            // first decision so key/button release passthrough stays stable.
            const RawInputSanitizeDecision decision = GetRawInputSanitizeDecisionLocked(rawInput, *input);

            OPTIINPUT_LOG_VERBOSE("GetRawInputData sanitize handle:{} type:{} action:{} allowedUp:{:#x}",
                                  static_cast<void*>(rawInput), input->header.dwType, static_cast<int>(decision.Action),
                                  decision.AllowedMouseButtonUpFlags);
            RecordRawInputSanitizeCounterLocked(*input, decision.Action);
            ApplyRawInputSanitizeActionLocked(*input, decision.Action, decision.AllowedMouseButtonUpFlags);

            if (isSynthetic)
            {
                const uint64_t seq = reinterpret_cast<uintptr_t>(rawInput) & ~kReflex2MadeUpMask;
                const bool computeLead = decision.Action == RawSanitizeAction::Pass &&
                                         input->header.dwType == RIM_TYPEMOUSE &&
                                         (input->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0;
                if (seq != 0)
                {
                    std::scoped_lock leadLock(g_reflex2LeadMutex);
                    consumeLeadTotalX = g_reflex2LastLeadTotalX;
                    consumeLeadTotalY = g_reflex2LastLeadTotalY;
                    const uint64_t newest = g_reflex2ArrivedCount.load(std::memory_order_relaxed);
                    if (seq <= newest && newest - seq < kReflex2ArrivedCap - 2)
                    {
                        Reflex2ArrivedPacket& pkt = g_reflex2Arrived[seq % kReflex2ArrivedCap];
                        if (pkt.packetSeq == seq)
                        {
                            const bool wasConsumed = pkt.consumed;
                            pkt.consumed = true;
                            if (computeLead)
                            {
                                const bool newlyDecided = !pkt.leadDecided && !pkt.isSettle;
                                if (newlyDecided)
                                {
                                    pkt.leadDecided = true;
                                    if (Config::Instance()->Reflex2DrawAhead.value_or_default() > 0.0f ||
                                        g_reflex2HasLead.load(std::memory_order_acquire))
                                    {
                                        Reflex2Bridge::ComputeDrawAheadForGamePacket(
                                            pkt.mouse.lLastX, pkt.mouse.lLastY, pkt.leadAppliedDx, pkt.leadAppliedDy,
                                            pkt.leadTotalX, pkt.leadTotalY);
                                        g_reflex2HasLead.store(pkt.leadTotalX != 0 || pkt.leadTotalY != 0,
                                                               std::memory_order_release);
                                    }
                                    else
                                    {
                                        pkt.leadTotalX = g_reflex2LastLeadTotalX;
                                        pkt.leadTotalY = g_reflex2LastLeadTotalY;
                                    }
                                }
                                if (!pkt.isSettle && (pkt.leadAppliedDx != 0 || pkt.leadAppliedDy != 0))
                                {
                                    input->data.mouse.lLastX += pkt.leadAppliedDx;
                                    input->data.mouse.lLastY += pkt.leadAppliedDy;
                                }
                                if (newlyDecided || (!wasConsumed && pkt.isSettle))
                                {
                                    g_reflex2LastLeadTotalX = pkt.leadTotalX;
                                    g_reflex2LastLeadTotalY = pkt.leadTotalY;
                                }
                                consumeLeadTotalX = pkt.leadTotalX;
                                consumeLeadTotalY = pkt.leadTotalY;
                            }
                            else if (pkt.leadDecided)
                            {
                                consumeLeadTotalX = pkt.leadTotalX;
                                consumeLeadTotalY = pkt.leadTotalY;
                            }
                        }
                    }
                }
                shouldConsumeSynthetic = (syntheticReflexSeq != 0);
            }
            else if (!g_reflex2MouseTaken.load(std::memory_order_acquire))
            {
                static HRAWINPUT lastObservedHandle = nullptr;
                static LARGE_INTEGER lastObservedQpc {};
                static const LARGE_INTEGER qpcFreq = []()
                {
                    LARGE_INTEGER f {};
                    QueryPerformanceFrequency(&f);
                    return f;
                }();
                if (decision.Action == RawSanitizeAction::Pass && input->header.dwType == RIM_TYPEMOUSE &&
                    (input->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0 &&
                    (input->data.mouse.lLastX != 0 || input->data.mouse.lLastY != 0))
                {
                    LARGE_INTEGER nowQpc {};
                    QueryPerformanceCounter(&nowQpc);
                    const bool isSameRecentHandle =
                        (rawInput == lastObservedHandle) && qpcFreq.QuadPart > 0 &&
                        ((nowQpc.QuadPart - lastObservedQpc.QuadPart) * 1000000LL / qpcFreq.QuadPart) < 250LL;
                    if (!isSameRecentHandle)
                    {
                        lastObservedHandle = rawInput;
                        lastObservedQpc = nowQpc;
                        Reflex2Bridge::OnRawMouseDelta(input->data.mouse.lLastX, input->data.mouse.lLastY);
                    }
                }
            }
        }
    }

    if (shouldConsumeSynthetic)
        Reflex2Bridge::OnRawMouseConsumed(syntheticReflexSeq, consumeLeadTotalX, consumeLeadTotalY);

    return result;
}

UINT WINAPI hkGetRawInputBuffer(PRAWINPUT data, PUINT size, UINT headerSize)
{
    const UINT bufferSize = size != nullptr ? *size : 0;
    const UINT result = o_GetRawInputBuffer(data, size, headerSize);

    if (result == static_cast<UINT>(-1) || result == 0)
        return result;

    if (data == nullptr || bufferSize == 0)
        return result;

    BYTE* const bufferBegin = reinterpret_cast<BYTE*>(data);
    BYTE* const bufferEnd = bufferBegin + bufferSize;
    PRAWINPUT current = data;
    bool sawMousePacket = false;

    {
        std::unique_lock lock(_state.Mutex);

        if (bypassHookDepth != 0)
            return result;

        for (UINT i = 0; i < result; i++)
        {
            BYTE* const currentBytes = reinterpret_cast<BYTE*>(current);

            if (currentBytes < bufferBegin || currentBytes >= bufferEnd)
                break;

            const std::size_t remainingSize = static_cast<std::size_t>(bufferEnd - currentBytes);

            if (remainingSize < sizeof(RAWINPUTHEADER))
                break;

            if (!IsRawInputPacketReadable(*current, static_cast<UINT>(remainingSize)))
                break;

            const DWORD packetSize = current->header.dwSize;
            if (current->header.dwType == RIM_TYPEMOUSE)
                sawMousePacket = true;

            USHORT allowedMouseButtonUpFlags = 0;
            const RawSanitizeAction action = GetRawInputSanitizeActionLocked(*current, &allowedMouseButtonUpFlags);

            OPTIINPUT_LOG_VERBOSE("GetRawInputBuffer sanitize index:{} type:{} action:{} allowedUp:{:#x} offset:{}", i,
                                  current->header.dwType, static_cast<int>(action), allowedMouseButtonUpFlags,
                                  static_cast<unsigned>(currentBytes - bufferBegin));
            RecordRawInputSanitizeCounterLocked(*current, action);
            ApplyRawInputSanitizeActionLocked(*current, action, allowedMouseButtonUpFlags);

            if (!g_reflex2MouseTaken.load(std::memory_order_acquire) && action == RawSanitizeAction::Pass &&
                current->header.dwType == RIM_TYPEMOUSE && (current->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0 &&
                (current->data.mouse.lLastX != 0 || current->data.mouse.lLastY != 0))
            {
                Reflex2Bridge::OnRawMouseDelta(current->data.mouse.lLastX, current->data.mouse.lLastY);
            }

            current = reinterpret_cast<PRAWINPUT>(currentBytes + packetSize);
        }
    }

    if (sawMousePacket)
    {
        const bool wasLatched = g_reflex2UsesBufferedInput.exchange(true, std::memory_order_acq_rel);
        const bool hadHook =
            g_reflex2MouseTaken.load(std::memory_order_acquire) || g_reflex2ObserveOnly.load(std::memory_order_acquire);
        if (!wasLatched || hadHook)
        {
            if (hadHook)
                LOG_WARN("Reflex2: game uses GetRawInputBuffer for mouse; restored original raw mouse registration");
            RestoreReflex2OriginalMouseRegistration();
        }
    }

    return result;
}

BOOL WINAPI hkRegisterRawInputDevices(PCRAWINPUTDEVICE devices, UINT deviceCount, UINT size)
{
    BOOL result = FALSE;
    bool taking = false;
    DWORD origMouseFlags = 0;
    HWND origMouseTarget = nullptr;

    if (devices != nullptr && size == sizeof(RAWINPUTDEVICE) && deviceCount > 0 && deviceCount <= 64 &&
        Config::Instance()->Reflex2FrameWarp.value_or_default() && Reflex2Bridge::IsD3D12Ready() &&
        !g_reflex2UsesBufferedInput.load(std::memory_order_acquire))
    {
        bool wantsMouse = false;
        for (UINT i = 0; i < deviceCount; ++i)
        {
            if (devices[i].usUsagePage == HID_USAGE_PAGE_GENERIC && devices[i].usUsage == HID_USAGE_GENERIC_MOUSE &&
                (devices[i].dwFlags & RIDEV_REMOVE) == 0)
            {
                wantsMouse = true;
            }
        }

        if (wantsMouse)
            StartReflex2MouseThread();

        std::array<RAWINPUTDEVICE, 64> modified {};
        std::memcpy(modified.data(), devices, static_cast<size_t>(deviceCount) * sizeof(RAWINPUTDEVICE));
        for (UINT i = 0; i < deviceCount; ++i)
        {
            const DWORD f = modified[i].dwFlags;
            const HWND t = modified[i].hwndTarget;
            if (RewriteMouseRegistrationIfWanted(modified[i]))
            {
                taking = true;
                origMouseFlags = f;
                origMouseTarget = t;
            }
        }

        if (taking)
        {
            result = o_RegisterRawInputDevices(modified.data(), deviceCount, size);
            if (!result)
            {
                taking = false;
                result = o_RegisterRawInputDevices(devices, deviceCount, size);
            }
        }
        else
        {
            result = o_RegisterRawInputDevices(devices, deviceCount, size);
        }
    }
    else
    {
        result = o_RegisterRawInputDevices(devices, deviceCount, size);
    }

    if (!result)
        return result;

    if (taking)
    {
        CommitReflex2MouseTakeover(origMouseFlags, origMouseTarget);
    }
    else if (devices != nullptr && size == sizeof(RAWINPUTDEVICE) && deviceCount <= 64)
    {
        const HWND mouseWnd = g_reflex2MouseWnd.load(std::memory_order_acquire);
        bool mouseRemoved = false;
        bool mouseReplaced = false;
        for (UINT i = 0; i < deviceCount; ++i)
        {
            if (devices[i].usUsagePage == HID_USAGE_PAGE_GENERIC && devices[i].usUsage == HID_USAGE_GENERIC_MOUSE)
            {
                if ((devices[i].dwFlags & RIDEV_REMOVE) != 0)
                    mouseRemoved = true;
                else if (mouseWnd == nullptr || devices[i].hwndTarget != mouseWnd)
                    mouseReplaced = true;
            }
        }

        if (mouseRemoved || mouseReplaced)
        {
            g_reflex2ObserveOnly.store(false, std::memory_order_release);
            const bool wasTaken = g_reflex2MouseTaken.exchange(false, std::memory_order_acq_rel);
            if (wasTaken || mouseRemoved)
                ResetReflex2TakeoverState(true);
        }
    }

    if (devices == nullptr)
        return result;

    if (size != sizeof(RAWINPUTDEVICE))
        return result;

    {
        std::unique_lock lock(_state.Mutex);

        for (UINT i = 0; i < deviceCount; i++)
            TrackRawInputDeviceRegistrationLocked(devices[i]);
    }

    return result;
}

} // namespace OptiInput

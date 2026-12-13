// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

// Exclusive-mode compositor: owns a panel through DisplayManager and scans the frames of its split
// monitors out on it. Also the checks both compositors use (driver liveness, monitor signal) and
// the emergency hotkey thread.

#include <Windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Display.h>
#include <winrt/Windows.Devices.Display.Core.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <Windows.Devices.Display.Core.Interop.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>

#include "frames.h"
#include "layout.h"
#include "log.h"
#include "panel.h"
#include "ring.h"
#include "session.h"
#include "shm.h"
#include "topology.h"

namespace wdc = winrt::Windows::Devices::Display::Core;
namespace wdd = winrt::Windows::Devices::Display;
namespace wgd = winrt::Windows::Graphics::DirectX;

// The driver updates driverHeartbeat once a second. If the UMDF host died and restarted,
// the shared section and its textures outlive it: without this check the compositor would
// keep scanning out the last frozen frame forever with every heartbeat looking healthy.
// True while the driver is alive; throttled so callers can ask every frame.
bool DriverAlive(SharedView& shm, ULONGLONG& nextCheck)
{
    ULONGLONG now = GetTickCount64();
    if (now < nextCheck) return true;
    nextCheck = now + 500;
    LONG64 beat = SdReadI64(&shm->driverHeartbeat);
    return !beat || now - (ULONGLONG)beat <= 5000;
}

static wdc::DisplayTarget WaitForOwnableTarget(const wdc::DisplayManager& mgr, LUID luid, UINT32 targetId, int timeoutMs)
{
    for (int waited = 0; waited <= timeoutMs; waited += 250)
    {
        Beat();
        for (auto&& t : mgr.GetCurrentTargets())
        {
            auto id = t.Adapter().Id();
            if (id.LowPart == luid.LowPart && id.HighPart == luid.HighPart && t.AdapterRelativeId() == targetId && t.IsConnected() &&
                t.UsageKind() != wdd::DisplayMonitorUsageKind::Standard)
                return t;
        }
        Sleep(250);
    }
    return nullptr;
}

std::atomic_bool g_hotkeyQuit = false;

void HotkeyThread()
{
    if (!RegisterHotKey(nullptr, 1, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, VK_F12))
        Log(L"warning: could not register Ctrl+Alt+Shift+F12 (%lu)", GetLastError());
    while (!g_hotkeyQuit)
    {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_HOTKEY)
            {
                Log(L"emergency hotkey pressed");
                g_stop = true;
            }
        }
    }
    UnregisterHotKey(nullptr, 1);
}

bool AnyVirtualSignal(SdShared* s, const PanelSession& p)
{
    for (UINT i = p.first; i < p.first + p.regions.size() && i < SD_MAX_MONITORS; i++)
        if (s->mon[i].fenceHandle != 0 && s->mon[i].latest >= 0) return true;
    return false;
}

// Drives one panel until the session ends. Runs on its own thread.
//
// Frames are copied into the idle primary as soon as the driver signals them and the
// scanout task is queued at once, so the flip takes effect at the next vblank; the
// WaitForVBlank after each submit only paces submissions to the panel rate. (The old
// order -- wait for the vblank, then copy -- made every frame that arrived mid-cycle
// miss the vblank it could have made.)
Outcome Composite(SharedView& shm, const PanelSession& p, ULONGLONG deadline)
{
    const PanelTarget& panel = p.target;
    auto mgr = wdc::DisplayManager::Create(wdc::DisplayManagerOptions::None);
    auto target = WaitForOwnableTarget(mgr, panel.adapter, panel.targetId, 10000);
    if (!target)
    {
        Log(L"panel %u never became ownable", panel.targetId);
        return Outcome::Lost;
    }

    auto targets = winrt::single_threaded_vector<wdc::DisplayTarget>({ target });
    auto acq = mgr.TryAcquireTargetsAndCreateEmptyState(targets);
    if (acq.ErrorCode() != wdc::DisplayManagerResult::Success)
    {
        Log(L"acquire failed: result=%d hr=0x%08X", (int)acq.ErrorCode(), (UINT)acq.ExtendedErrorCode());
        if (acq.ErrorCode() == wdc::DisplayManagerResult::TargetAccessDenied && !SpecializedDisplaysLicensed())
            Log(L"this Windows edition cannot own a display; set mode=auto or mode=window in config.ini");
        return Outcome::Lost;
    }
    int activeMilliHz = g_desiredMilliHz[p.index].load();
    if (!activeMilliHz) activeMilliHz = p.refreshMilliHz;
    auto pickMode = [&](const wdc::DisplayPath& ph, int milliHz) {
        wdc::DisplayModeInfo best{ nullptr };
        double bestDiff = 1e9;
        for (auto&& m : ph.FindModes(wdc::DisplayModeQueryOptions::OnlyPreferredResolution))
        {
            auto v = m.PresentationRate().VerticalSyncRate;
            double diff = std::abs((double)v.Numerator / v.Denominator - milliHz / 1000.0);
            if (diff < bestDiff)
            {
                bestDiff = diff;
                best = m;
            }
        }
        return best;
    };
    auto state = acq.State();
    auto path = state.ConnectTarget(target);
    path.IsInterlaced(false);
    path.Scaling(wdc::DisplayPathScaling::Identity);
    path.SourcePixelFormat(wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized);

    auto best = pickMode(path, activeMilliHz);
    if (!best)
    {
        Log(L"no usable mode");
        mgr.ReleaseTarget(target);
        return Outcome::Lost;
    }
    path.ApplyPropertiesFromMode(best);
    auto applied = state.TryApply(wdc::DisplayStateApplyOptions::None);
    if (applied.Status() != wdc::DisplayStateOperationStatus::Success)
    {
        Log(L"TryApply failed: status=%d hr=0x%08X", (int)applied.Status(), (UINT)applied.ExtendedErrorCode());
        mgr.ReleaseTarget(target);
        return Outcome::Lost;
    }
    state = mgr.TryAcquireTargetsAndReadCurrentState(targets).State();
    path = state.GetPathForTarget(target);
    auto res = path.SourceResolution().Value();
    auto rate = path.PresentationRate().Value().VerticalSyncRate;
    Log(L"panel %u owned: %dx%d @ %.3f Hz", panel.targetId, res.Width, res.Height, (double)rate.Numerator / rate.Denominator);
    Beat();

    // Switches the owned path to another refresh rate without releasing the panel, so a
    // rate change costs one mode switch instead of a teardown. False = caller restarts.
    auto reapplyRate = [&](int milliHz) {
        try
        {
            auto read = mgr.TryAcquireTargetsAndReadCurrentState(targets);
            if (read.ErrorCode() != wdc::DisplayManagerResult::Success) return false;
            auto st = read.State();
            auto ph = st.GetPathForTarget(target);
            auto mode = pickMode(ph, milliHz);
            if (!mode) return false;
            ph.ApplyPropertiesFromMode(mode);
            return st.TryApply(wdc::DisplayStateApplyOptions::None).Status() == wdc::DisplayStateOperationStatus::Success;
        }
        catch (...)
        {
            return false;
        }
    };

    winrt::com_ptr<IDXGIFactory6> factory;
    factory.capture(&CreateDXGIFactory2, 0);
    winrt::com_ptr<IDXGIAdapter4> adapter;
    adapter.capture(factory, &IDXGIFactory6::EnumAdapterByLuid, panel.adapter);
    winrt::com_ptr<ID3D11Device> d0;
    winrt::com_ptr<ID3D11DeviceContext> c0;
    winrt::check_hresult(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, d0.put(), nullptr, c0.put()));
    auto dev = d0.as<ID3D11Device5>();
    auto ctx = c0.as<ID3D11DeviceContext4>();
    // Same reasoning as window mode: these copies sit on the path of every frame.
    dev.as<IDXGIDevice>()->SetGPUThreadPriority(7);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    StretchBlitter blitter;
    bool blitterOk = blitter.Init(dev.get());
    if (!blitterOk) Log(L"panel %u: stretch blitter unavailable, scaled modes will be cropped", panel.targetId);
    winrt::com_ptr<ID3D11Fence> fence;
    fence.capture(dev, &ID3D11Device5::CreateFence, 0, D3D11_FENCE_FLAG_SHARED);
    UINT64 fenceValue = 0;
    HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    auto device = mgr.CreateDisplayDevice(target.Adapter());
    auto interop = device.as<IDisplayDeviceInterop>();
    auto source = device.CreateScanoutSource(target);
    auto pool = device.CreateTaskPool();
    winrt::Windows::Graphics::DirectX::Direct3D11::Direct3DMultisampleDescription ms{ 1, 0 };
    wdc::DisplayPrimaryDescription desc{ (uint32_t)res.Width, (uint32_t)res.Height, path.SourcePixelFormat(), wgd::DirectXColorSpace::RgbFullG22NoneP709, false, ms };

    wdc::DisplaySurface prim[2] = { device.CreatePrimary(target, desc), device.CreatePrimary(target, desc) };
    wdc::DisplayScanout scan[2] = { device.CreateSimpleScanout(source, prim[0], 0, 1), device.CreateSimpleScanout(source, prim[1], 0, 1) };
    winrt::com_ptr<ID3D11Texture2D> primTex[2];
    winrt::com_ptr<ID3D11RenderTargetView> primRtv[2];
    for (int i = 0; i < 2; i++)
    {
        winrt::handle h;
        winrt::check_hresult(interop->CreateSharedHandle(prim[i].as<::IInspectable>().get(), nullptr, GENERIC_ALL, nullptr, h.put()));
        primTex[i].capture(dev, &ID3D11Device5::OpenSharedResource1, h.get());
        winrt::check_hresult(dev->CreateRenderTargetView(primTex[i].get(), nullptr, primRtv[i].put()));
    }
    wdc::DisplayFence displayFence{ nullptr };
    {
        winrt::handle h;
        winrt::check_hresult(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, h.put()));
        winrt::com_ptr<::IInspectable> f;
        f.capture(interop, &IDisplayDeviceInterop::OpenSharedHandle, h.get());
        displayFence = f.as<wdc::DisplayFence>();
    }

    EnableDebugPrivilege();
    HANDLE driverProc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, shm->driverPid);
    if (!driverProc)
    {
        Log(L"cannot open driver host process %lu: %lu", shm->driverPid, GetLastError());
        CloseHandle(fenceEvent);
        mgr.ReleaseTarget(target);
        return Outcome::Lost;
    }

    std::vector<FrameSource> src(p.regions.size());
    for (int i = 0; i < (int)src.size(); i++)
    {
        src[i].index = (int)p.first + i;
        LUID a = shm->mon[src[i].index].adapter;
        if ((a.LowPart || a.HighPart) && (a.LowPart != panel.adapter.LowPart || a.HighPart != panel.adapter.HighPart))
            Log(L"warning: virtual monitor %d renders on GPU %08X:%08X but the panel is on %08X:%08X; cross-GPU copy is not supported, it will stay black",
                src[i].index, a.HighPart, a.LowPart, panel.adapter.HighPart, panel.adapter.LowPart);
    }
    FrameEventWaiter waiter(src.size());

    LARGE_INTEGER freq, t0, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    UINT64 vblanks = 0, presents = 0, stalls = 0;
    UINT64 pendingFence = 0; // our copies that still hold ring reservations
    int nextPrimary = 0;
    bool presented = false;
    ULONGLONG darkSince = 0;
    ULONGLONG loopStart = GetTickCount64();
    ULONGLONG nextDriverCheck = 0;
    bool poweredOff = false;
    Outcome outcome = Outcome::Stop;

    while (!ShouldExit())
    {
        Beat();
        if (!DriverAlive(shm, nextDriverCheck))
        {
            Log(L"panel %u: driver heartbeat lost, ending the session", panel.targetId);
            outcome = Outcome::Lost;
            break;
        }
        auto status = source.Status();
        if (status == wdc::DisplaySourceStatus::PoweredOff)
        {
            // Windows blanked all displays (idle timeout / sleep). The session stays intact;
            // everything is repainted once power returns.
            if (!poweredOff) Log(L"panel %u powered off by Windows, waiting", panel.targetId);
            poweredOff = true;
            presented = false;
            darkSince = 0;
            if (!Nap(100)) break;
            if (deadline && GetTickCount64() >= deadline) break;
            continue;
        }
        if (poweredOff && status == wdc::DisplaySourceStatus::Active)
        {
            Log(L"panel %u powered on again", panel.targetId);
            poweredOff = false;
        }
        if (status != wdc::DisplaySourceStatus::Active)
        {
            // The source can report a transient status while the path is being applied.
            if (!presented && GetTickCount64() - loopStart < 3000)
            {
                if (!Nap(50)) break;
                continue;
            }
            Log(L"panel %u source status %d", panel.targetId, static_cast<int>(status));
            outcome = Outcome::Lost;
            break;
        }

        int desiredMilliHz = g_desiredMilliHz[p.index].load();
        if (desiredMilliHz && desiredMilliHz != activeMilliHz)
        {
            if (reapplyRate(desiredMilliHz))
            {
                Log(L"panel %u switched to %s Hz in place", panel.targetId, FormatHz(desiredMilliHz).c_str());
                activeMilliHz = desiredMilliHz;
                presented = false;
            }
            else
            {
                Log(L"panel %u: could not re-apply %s Hz in place, restarting this panel", panel.targetId, FormatHz(desiredMilliHz).c_str());
                outcome = Outcome::RefreshChanged;
                break;
            }
        }

        // Copies issued last frame are almost always done by now; only wait if they are not.
        // The reservations are only released once the copies have finished, or the driver
        // could overwrite a ring buffer that is still being read (window mode already did).
        if (pendingFence && fence->GetCompletedValue() < pendingFence)
        {
            stalls++;
            fence->SetEventOnCompletion(pendingFence, fenceEvent);
            WaitForSingleObject(fenceEvent, 100);
            if (fence->GetCompletedValue() < pendingFence) continue;
        }
        for (auto& s1 : src) s1.Release(shm.get());
        pendingFence = 0;

        // Windows turned this panel's virtual monitors off: let the panel lose signal and sleep too.
        if (!AnyVirtualSignal(shm.get(), p))
        {
            if (!darkSince) darkSince = GetTickCount64();
            if (GetTickCount64() - darkSince > 2000)
            {
                outcome = Outcome::DisplaysOff;
                break;
            }
            if (!Nap(100)) break;
            if (deadline && GetTickCount64() >= deadline) break;
            continue;
        }
        darkSince = 0;

        if (!presented || FramesChanged(shm.get(), src))
        {
            int back = nextPrimary;
            nextPrimary ^= 1;
            int rotations[SD_MAX_MONITORS] = {};
            for (size_t k = 0; k < src.size() && p.first + k < SD_MAX_MONITORS; k++) rotations[k] = g_rotations[p.first + k].load();
            DrawRegions(dev.get(), ctx.get(), shm.get(), driverProc, src, p.regions, primTex[back].get(), primRtv[back].get(), (UINT)res.Width,
                (UINT)res.Height, back, blitterOk ? &blitter : nullptr, rotations);
            ctx->Signal(fence.get(), ++fenceValue);
            ctx->Flush();
            pendingFence = fenceValue;

            auto task = pool.CreateTask();
            task.SetScanout(scan[back]);
            task.SetWait(displayFence, fenceValue);
            pool.ExecuteTask(task);
            presents++;
            presented = true;
            device.WaitForVBlank(source); // pace to the panel; the flip lands on this edge
            vblanks++;
        }
        else
        {
            HANDLE wake[SD_MAX_MONITORS];
            DWORD n = waiter.Build(src, wake, ARRAYSIZE(wake));
            if (FramesChanged(shm.get(), src)) continue;
            if (n) WaitForMultipleObjects(n, wake, FALSE, 100);
            else
            {
                device.WaitForVBlank(source);
                vblanks++;
            }
        }

        if (deadline && GetTickCount64() >= deadline) break;
    }

    if (pendingFence)
    {
        fence->SetEventOnCompletion(pendingFence, fenceEvent);
        WaitForSingleObject(fenceEvent, 250);
    }
    for (auto& s1 : src)
    {
        s1.Release(shm.get());
        s1.Drop();
    }

    QueryPerformanceCounter(&now);
    double total = (double)(now.QuadPart - t0.QuadPart) / freq.QuadPart;
    Log(L"panel %u composited %.1fs: %llu vblanks (%.2f Hz), %llu presents, %llu copy stalls", panel.targetId, total, vblanks,
        vblanks / std::max(total, 0.001), presents, stalls);

    CloseHandle(driverProc);
    CloseHandle(fenceEvent);
    try
    {
        mgr.ReleaseTarget(target);
    }
    catch (...)
    {
    }
    return outcome;
}

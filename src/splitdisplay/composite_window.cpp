// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

// Window-mode compositor.

#include <Windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <winternl.h> // NTSTATUS for d3dkmthk.h
#include <d3dkmthk.h>

#include <winrt/base.h>

#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

#include "cursor.h"
#include "frames.h"
#include "guard.h"
#include "layout.h"
#include "log.h"
#include "names.h"
#include "panel.h"
#include "placement.h"
#include "session.h"
#include "shm.h"
#include "topology.h"

// Without display specialization (see SpecializedDisplaysLicensed) a panel cannot be taken off the
// desktop and owned. Window mode leaves every panel on the desktop instead, parked diagonally off
// the bottom-right corner of all other displays so only one corner touches them, and shows its
// split monitors in a topmost window covering it. A guard thread keeps the cursor and application
// windows off the parked panels. Costs one DWM composition step compared to exclusive mode.

// Where the panel's scanout is right now: 0..99 = percent of the active area, 100 = vertical blank.
// Used by test runs to show when split monitor frames arrive relative to the panel's refresh.
struct ScanlineProbe
{
    D3DKMT_GETSCANLINE query{};
    UINT height = 0;

    bool Open(const std::wstring& gdiName, UINT activeHeight)
    {
        D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME o{};
        wcsncpy_s(o.DeviceName, gdiName.c_str(), _TRUNCATE);
        if (D3DKMTOpenAdapterFromGdiDisplayName(&o) != 0) return false;
        query.hAdapter = o.hAdapter;
        query.VidPnSourceId = o.VidPnSourceId;
        height = activeHeight;
        return true;
    }

    int Percent()
    {
        if (!height || D3DKMTGetScanLine(&query) != 0) return -1;
        return query.InVerticalBlank ? 100 : (int)std::min<UINT>(99, query.ScanLine * 100 / height);
    }

    ~ScanlineProbe()
    {
        if (!query.hAdapter) return;
        D3DKMT_CLOSEADAPTER c{ query.hAdapter };
        D3DKMTCloseAdapter(&c);
    }
};

static LRESULT CALLBACK CompositorWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// How far Windows may nudge a parked panel that still counts as parked. It shifts displays that
// touch at a corner by a pixel when it re-lays out the desktop (seen after a primary-display
// change in Settings); the session loop puts everything back exactly afterwards.
constexpr LONG kParkSlack = 4;

// True if the panel still sits in its parking spot relative to its split monitors, wherever the
// desktop as a whole has moved to. One snapshot answers it, so a layout change cannot fall
// between two reads.
static bool StillParked(const PanelSession& p)
{
    auto snap = SnapshotMonitors();
    std::vector<POINT> now;
    for (UINT i = 0; i < p.regions.size(); i++)
    {
        auto* e = FindInSnapshot(snap, VirtualName(p.first + i));
        if (!e) return false; // a split monitor is off: the next session switches it on again
        now.push_back(e->position);
    }
    POINT origin = GroupOrigin(p.regions, now);
    for (auto& e : snap)
        if (e.targetId == p.target.targetId && e.adapter.LowPart == p.target.adapter.LowPart && e.adapter.HighPart == p.target.adapter.HighPart)
            return Near(e.position, { origin.x + p.parkOffset.x, origin.y + p.parkOffset.y }, kParkSlack);
    return false;
}

// Window-mode counterpart of Composite: shows one panel's split monitors in a topmost window
// covering the (parked) panel, presenting through a flip-model swap chain on the panel's GPU.
Outcome CompositeWindow(SharedView& shm, const PanelSession& p, ULONGLONG deadline)
{
    const PanelTarget& panel = p.target;
    PanelLocator where{ panel.adapter, panel.targetId };
    RECT rc{};
    if (!where.Rect(rc))
    {
        Log(L"panel %u is not on the desktop", panel.targetId);
        return Outcome::Lost;
    }

    winrt::com_ptr<IDXGIFactory6> factory;
    factory.capture(&CreateDXGIFactory2, 0);
    winrt::com_ptr<IDXGIAdapter4> adapter;
    adapter.capture(factory, &IDXGIFactory6::EnumAdapterByLuid, panel.adapter);
    winrt::com_ptr<ID3D11Device> d0;
    winrt::com_ptr<ID3D11DeviceContext> c0;
    winrt::check_hresult(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, d0.put(), nullptr, c0.put()));
    auto dev = d0.as<ID3D11Device5>();
    auto ctx = c0.as<ID3D11DeviceContext4>();
    // Our copies are tiny and sit on the path of every frame: let them jump the GPU queue.
    dev.as<IDXGIDevice>()->SetGPUThreadPriority(7);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    StretchBlitter blitter;
    bool blitterOk = blitter.Init(dev.get());
    winrt::com_ptr<ID3D11Fence> fence;
    fence.capture(dev, &ID3D11Device5::CreateFence, 0, D3D11_FENCE_FLAG_NONE);
    UINT64 fenceValue = 0;
    winrt::handle fenceEvent{ CreateEventW(nullptr, FALSE, FALSE, nullptr) };

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc = CompositorWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = kCompositorWindowClass;
    RegisterClassExW(&wc); // fails harmlessly if another panel thread registered it
    // Exactly covering the panel, so Windows scans the swap chain out directly (independent flip)
    // instead of compositing it once more. Filters of the GPU vendor's app (e.g. NVIDIA RTX Dynamic
    // Vibrance) then treat SplitDisplay like a game; exclude splitdisplay.exe there.
    UINT width = (UINT)(rc.right - rc.left), height = (UINT)(rc.bottom - rc.top);
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kCompositorWindowClass, L"SplitDisplay", WS_POPUP, rc.left, rc.top,
        (int)width, (int)height, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) throw std::runtime_error("could not create the compositor window");
    struct WindowOwner // destroyed on every way out, including exceptions (e.g. a GPU reset mid-resize)
    {
        HWND h;
        ~WindowOwner() { DestroyWindow(h); }
    } windowOwner{ hwnd };

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = width;
    sd.Height = height;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    // Three buffers: one on screen, one waiting for the next vblank, one to draw the next frame into.
    sd.BufferCount = 3;
    // FLIP_DISCARD and the whole canvas copied to the back buffer at every present. Measured against
    // FLIP_SEQUENTIAL with per-buffer incremental copies (and dirty rects passed to DXGI): sequential
    // added a full frame of latency (content 9.8 ms vs 1.5 ms median at 100 Hz) for no GPU saving
    // worth having, and the D3D11 back buffer cannot be identified reliably for incremental updates.
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    // With a waitable swap chain, Present never blocks on frame latency: a present right after the
    // previous one must not wait for that one to reach the screen. (Measured in 0.5.0: waiting on
    // the latency object before composing, with maximum latency 1, made content latency worse,
    // 11-19.5 ms median instead of 9.7 ms with both split monitors busy.)
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    // Present without waiting for the panel's vblank (DXGI_PRESENT_ALLOW_TEARING; the compositor
    // window covers the panel, so DWM flips it directly). Measured at 100 Hz with both split monitors
    // busy: content latency 0.9 ms median instead of 9.2 ms, cursor 1.9 ms instead of 10.1 ms. The
    // cost is possible tear lines on fast motion (none on VRR panels). Settings: "Prevent tearing"
    // (tearing=0) and "Compatibility mode" (compat=1) go back to vblank-synced presents.
    const bool compat = ReadConfigInt(L"compat", 0) != 0;
    bool tearing = false;
    {
        BOOL supported = FALSE;
        auto factory5 = factory.try_as<IDXGIFactory5>();
        if (factory5) factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &supported, sizeof(supported));
        tearing = supported && !compat && ReadConfigInt(L"tearing", 1) != 0;
        Log(L"panel %u: tearing %s (supported=%d)%s", panel.targetId, tearing ? L"on" : L"off", supported, compat ? L", compatibility mode" : L"");
    }
    if (tearing) sd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    winrt::com_ptr<IDXGISwapChain1> swap;
    winrt::check_hresult(factory->CreateSwapChainForHwnd(dev.get(), hwnd, &sd, nullptr, nullptr, swap.put()));
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    CloseHandle(swap.as<IDXGISwapChain2>()->GetFrameLatencyWaitableObject()); // not waited on, see above
    // With a D3D11 flip-model swap chain, buffer 0 is always the current back buffer.
    winrt::com_ptr<ID3D11Texture2D> back;
    back.capture(swap, &IDXGISwapChain1::GetBuffer, 0);
    winrt::com_ptr<ID3D11RenderTargetView> backRtv;
    winrt::check_hresult(dev->CreateRenderTargetView(back.get(), nullptr, backRtv.put()));
    // Frames are composed into one persistent canvas (content only, never the cursor), which is
    // copied whole to the back buffer at each present.
    D3D11_TEXTURE2D_DESC cd{};
    cd.Width = width;
    cd.Height = height;
    cd.MipLevels = 1;
    cd.ArraySize = 1;
    cd.Format = sd.Format;
    cd.SampleDesc.Count = 1;
    cd.BindFlags = D3D11_BIND_RENDER_TARGET;
    winrt::com_ptr<ID3D11Texture2D> canvas;
    winrt::check_hresult(dev->CreateTexture2D(&cd, nullptr, canvas.put()));
    winrt::com_ptr<ID3D11RenderTargetView> canvasRtv;
    winrt::check_hresult(dev->CreateRenderTargetView(canvas.get(), nullptr, canvasRtv.put()));
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    Log(L"panel %u: window mode, compositor window at (%ld,%ld) %ux%u", panel.targetId, rc.left, rc.top, width, height);

    EnableDebugPrivilege();
    winrt::handle driverProc{ OpenProcess(PROCESS_DUP_HANDLE, FALSE, shm->driverPid) };
    if (!driverProc)
    {
        Log(L"cannot open driver host process %lu: %lu", shm->driverPid, GetLastError());
        return Outcome::Lost;
    }
    std::vector<FrameSource> src(p.regions.size());
    FrameEventWaiter waiter(src.size());
    ULONGLONG nextDriverCheck = 0;
    for (int i = 0; i < (int)src.size(); i++)
    {
        src[i].index = (int)p.first + i;
        LUID a = shm->mon[src[i].index].adapter;
        if ((a.LowPart || a.HighPart) && (a.LowPart != panel.adapter.LowPart || a.HighPart != panel.adapter.HighPart))
            Log(L"warning: virtual monitor %d renders on GPU %08X:%08X but the panel is on %08X:%08X; cross-GPU copy is not supported, it will stay black",
                src[i].index, a.HighPart, a.LowPart, panel.adapter.HighPart, panel.adapter.LowPart);
    }

    // Hardware cursor: the session asked the driver for it (SD_CFG_HW_CURSOR) only if the cursor
    // section opened, so a monitor whose cursor is "active" there is missing it from its frames
    // and it must be drawn here.
    CursorSource cursors;
    CursorPainter painter;
    const bool hwCursor = !compat && cursors.Open() && painter.Init(dev.get());
    std::vector<BYTE> shapeBuf;
    std::vector<LONG> cursorSeq(src.size(), -1);
    RECT cursorNow{};              // where the next present puts the cursor (empty: none)
    UINT cursorShapeShown = 0;
    bool cursorDirty = true;
    // Reads the cursor of every split monitor on this panel; true if what the next present must
    // show differs from the last one.
    auto readCursor = [&]() -> bool {
        if (!hwCursor) return false;
        RECT next{};
        for (size_t k = 0; k < src.size(); k++)
        {
            CursorSource::State st;
            if (!cursors.Read(src[k].index, st, &shapeBuf, painter.ShapeId())) continue;
            cursorSeq[k] = st.seq;
            if (!shapeBuf.empty()) painter.SetShape(dev.get(), st.shapeId, st.type, st.width, st.height, st.pitch, shapeBuf.data());
            if (!st.active || !st.visible || !painter.HasShape()) continue;
            // Monitor pixels -> panel pixels; scaled modes are stretched to the region.
            const RECT& r = p.regions[k];
            LONG rw = r.right - r.left, rh = r.bottom - r.top;
            UINT sw = src[k].width ? src[k].width : (UINT)rw, sh = src[k].height ? src[k].height : (UINT)rh;
            LONG hx = st.x + (LONG)st.xHot, hy = st.y + (LONG)st.yHot;
            LONG px = r.left + (LONG)((LONGLONG)hx * rw / (LONG)sw) - (LONG)st.xHot;
            LONG py = r.top + (LONG)((LONGLONG)hy * rh / (LONG)sh) - (LONG)st.yHot;
            next = { px, py, px + (LONG)painter.Width(), py + (LONG)painter.Height() };
        }
        RECT full{ 0, 0, (LONG)width, (LONG)height };
        IntersectRect(&next, &next, &full);
        bool moved = !EqualRect(&next, &cursorNow) || (!IsRectEmpty(&next) && painter.ShapeId() != cursorShapeShown);
        cursorNow = next;
        cursorShapeShown = painter.ShapeId();
        return moved;
    };

    LARGE_INTEGER freq, t0, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    // A cursor move costs a copy of the whole canvas and a present, and Windows reports moves at
    // the mouse's polling rate (1000 a second and more). A present that carries nothing but a cursor
    // move therefore keeps a distance from the present before it. The newest position is always
    // shown, at most that much later; frames from the split monitors are never held back. The wait
    // needs a timer finer than the system tick, so without one there is no limit. Settings: "Cursor
    // updates" (cursor_rate in config.ini: such presents a second, 0 for no limit).
    const int cursorRate = std::clamp(ReadConfigInt(L"cursor_rate", kDefaultCursorRate), 0, 100000);
    winrt::handle cursorTimer{ CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS) };
    const LONGLONG cursorGap = cursorTimer && cursorRate ? freq.QuadPart / cursorRate : 0;
    if (hwCursor && cursorGap) Log(L"panel %u: drawing the hardware cursor, a move on its own up to %d times a second", panel.targetId, cursorRate);
    else if (hwCursor) Log(L"panel %u: drawing the hardware cursor, every move at once", panel.targetId);
    LONGLONG lastPresentQpc = 0;
    UINT64 presents = 0, stalls = 0;
    UINT64 pendingFence = 0;
    bool presented = false;
    ULONGLONG nextCheck = 0, nextStats = 0;
    std::vector<LONG64> statsSeq(src.size());
    // Frame statistics go to the log every 10 s in test runs, and in any run with "Log frame
    // statistics" ticked in the settings window (stats=1 in config.ini).
    const bool stats = deadline || ReadConfigInt(L"stats", 0) != 0;
    std::vector<LONGLONG> presentQpc(64); // statistics: when each present was issued
    ScanlineProbe scan;
    UINT64 arrivalAt[11] = {}; // statistics: panel scanout position when frames arrive, in 10% steps + vblank
    double presentMs = 0; // statistics: time spent copying + presenting
    if (stats) scan.Open(GdiNameOfTarget(panel.adapter, panel.targetId), height);
    UINT64 statsPresents = 0;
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
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);

        // Notice when the desktop layout moves the panel, and stay above other topmost windows
        // (e.g. a secondary taskbar on the panel).
        if (GetTickCount64() >= nextCheck)
        {
            nextCheck = GetTickCount64() + 500;
            RECT cur{};
            if (!where.Rect(cur))
            {
                Log(L"panel %u left the desktop", panel.targetId);
                outcome = Outcome::Lost;
                break;
            }
            // The whole desktop moved and the panel is still parked next to its split monitors:
            // another display was made the primary one (Windows keeps the primary at the origin
            // and shifts everything else). Nothing is wrong with the split, so the window follows.
            if (!EqualRect(&cur, &rc) && cur.right - cur.left == rc.right - rc.left && cur.bottom - cur.top == rc.bottom - rc.top && StillParked(p))
            {
                Log(L"panel %u: the desktop moved, following the panel to (%ld,%ld)", panel.targetId, cur.left, cur.top);
                rc = cur;
                SetWindowPos(hwnd, HWND_TOPMOST, rc.left, rc.top, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
            }
            if (!EqualRect(&cur, &rc))
            {
                // Windows moved the panel off its parking spot or changed its resolution (a split monitor
                // switched off, Win+P, display settings). Following it would leave it among the other
                // displays, so the session ends and the next one parks it and lays out the split again.
                // Counted like a lost panel, so a layout that keeps changing cannot restart forever.
                Log(L"panel %u moved to (%ld,%ld) %ldx%ld, setting up the split again", panel.targetId, cur.left, cur.top, cur.right - cur.left,
                    cur.bottom - cur.top);
                outcome = Outcome::Lost;
                break;
            }
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }

        if (pendingFence && fence->GetCompletedValue() < pendingFence)
        {
            stalls++;
            fence->SetEventOnCompletion(pendingFence, fenceEvent.get());
            WaitForSingleObject(fenceEvent.get(), 100);
            // Still copying: the ring buffers it reads stay reserved, or the driver could overwrite them.
            if (fence->GetCompletedValue() < pendingFence) continue;
        }
        for (auto& s : src) s.Release(shm.get());
        pendingFence = 0;

        // Windows turned the split monitors off; it blanks the panel itself, as it is a desktop monitor.
        if (!AnyVirtualSignal(shm.get(), p))
        {
            presented = false;
            if (!Nap(100)) break;
            if (deadline && GetTickCount64() >= deadline) break;
            continue;
        }

        // Present as soon as a split monitor frame arrives, with sync interval 0 on a swap chain that
        // does not allow tearing: the flip still waits for the vblank, but a newer present replaces one
        // that is still waiting. So every vblank shows the newest frame that made it in time, whatever
        // the phase between the split monitors and the panel, and nothing queues up behind a late frame.
        bool content = !presented || FramesChanged(shm.get(), src);
        if (readCursor()) cursorDirty = true;
        LARGE_INTEGER tArrive;
        QueryPerformanceCounter(&tArrive);
        // > 0: a cursor move on its own, still too close to the last present (QPC ticks to go).
        LONGLONG cursorHold = !content && cursorDirty ? lastPresentQpc + cursorGap - tArrive.QuadPart : 0;
        bool ready = content || (cursorDirty && cursorHold <= 0);
        if (ready)
        {
            if (stats)
            {
                int at = scan.Percent();
                if (at >= 0) arrivalAt[at / 10]++;
            }
            // Bring the canvas up to date with the split monitors (only the regions and rects that
            // changed), copy it whole to the back buffer, and draw the cursor on top. The cursor never
            // enters the canvas, so moving it costs one canvas copy and no frame from any monitor.
            if (content)
            {
                int rotations[SD_MAX_MONITORS] = {};
                for (size_t k2 = 0; k2 < src.size() && p.first + k2 < SD_MAX_MONITORS; k2++) rotations[k2] = g_rotations[p.first + k2].load();
                DrawRegions(dev.get(), ctx.get(), shm.get(), driverProc.get(), src, p.regions, canvas.get(), canvasRtv.get(), width, height,
                    0, blitterOk ? &blitter : nullptr, rotations);
            }
            ctx->CopyResource(back.get(), canvas.get());
            RECT clip{ 0, 0, (LONG)width, (LONG)height };
            if (!IsRectEmpty(&cursorNow)) painter.Draw(ctx.get(), backRtv.get(), cursorNow.left, cursorNow.top, clip);
            cursorDirty = false;

            ctx->Signal(fence.get(), ++fenceValue);
            pendingFence = fenceValue;
            LARGE_INTEGER presentAt;
            QueryPerformanceCounter(&presentAt);
            lastPresentQpc = presentAt.QuadPart;
            HRESULT hr = swap->Present(0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
            LARGE_INTEGER tDone;
            QueryPerformanceCounter(&tDone);
            presentMs += (tDone.QuadPart - tArrive.QuadPart) * 1000.0 / freq.QuadPart;
            UINT presentId = 0;
            if (stats && SUCCEEDED(swap->GetLastPresentCount(&presentId))) presentQpc[presentId % presentQpc.size()] = presentAt.QuadPart;
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
            {
                Log(L"panel %u: GPU device lost (0x%08X)", panel.targetId, (UINT)hr);
                outcome = Outcome::Lost;
                break;
            }
            presents++;
            presented = true;
        }
        else
        {
            // Sleep until a split monitor finishes its next frame: the driver signals the monitor's
            // fence once per frame, so a new frame is picked up right away instead of at the next vblank.
            // Each event is armed once per frame (a wait that stays pending is not registered again), and
            // the frames are checked again afterwards, as one may have completed just before arming.
            HANDLE wake[SD_MAX_MONITORS * 2 + 1];
            DWORD n = waiter.Build(src, wake, SD_MAX_MONITORS);
            if (cursorHold > 0)
            {
                // A cursor move is waiting for its turn: sleep through further moves until then.
                LARGE_INTEGER due;
                due.QuadPart = -std::max<LONGLONG>(1, cursorHold * 10000000 / freq.QuadPart); // relative, 100 ns units
                SetWaitableTimer(cursorTimer.get(), &due, 0, nullptr, nullptr, FALSE);
                wake[n++] = cursorTimer.get();
            }
            else if (hwCursor)
            {
                // The cursor's own events: a cursor move needs a present but no frame.
                for (auto& s1 : src)
                    if (HANDLE e = cursors.Event(s1.index)) wake[n++] = e;
            }
            if (FramesChanged(shm.get(), src)) continue;
            // The events wake us the moment a frame lands; the timeout is only a safety
            // net (deadline and panel checks below), so it can be long and idle-cheap.
            if (n) WaitForMultipleObjects(n, wake, FALSE, 100);
            else Sleep(2);
        }

        // The frame rates every 10 s: split monitor frames in, presents out.
        if (stats && GetTickCount64() >= nextStats)
        {
            LONG64 busiest = 0;
            for (size_t k = 0; k < src.size(); k++)
            {
                LONG64 seq = shm->mon[src[k].index].frameSeq;
                busiest = std::max(busiest, seq - statsSeq[k]);
                statsSeq[k] = seq;
            }
            // Present -> start of scanout of the last present the display reports.
            double toScreenMs = -1;
            DXGI_FRAME_STATISTICS fs{};
            if (SUCCEEDED(swap->GetFrameStatistics(&fs)) && fs.SyncQPCTime.QuadPart && presentQpc[fs.PresentCount % presentQpc.size()])
                toScreenMs = (fs.SyncQPCTime.QuadPart - presentQpc[fs.PresentCount % presentQpc.size()]) * 1000.0 / freq.QuadPart;
            if (nextStats)
            {
                wchar_t hist[160] = {};
                for (int b = 0; b < 11; b++)
                    swprintf_s(hist + wcslen(hist), 160 - wcslen(hist), L" %llu", arrivalAt[b]);
                UINT64 n = std::max<UINT64>(1, presents - statsPresents);
                Log(L"panel %u: busiest split monitor %.1f frames/s, %.1f presents/s, present->scanout %.1f ms, copy+present %.2f ms, presents at scanout 0-10%%..90-100%%,vblank:%s",
                    panel.targetId, busiest / 10.0, (presents - statsPresents) / 10.0, toScreenMs, presentMs / n, hist);
            }
            memset(arrivalAt, 0, sizeof(arrivalAt));
            presentMs = 0;
            statsPresents = presents;
            nextStats = GetTickCount64() + 10000;
        }

        if (deadline && GetTickCount64() >= deadline) break;
    }

    if (pendingFence)
    {
        fence->SetEventOnCompletion(pendingFence, fenceEvent.get());
        WaitForSingleObject(fenceEvent.get(), 250);
    }
    for (auto& s : src)
    {
        s.Release(shm.get());
        s.Drop();
    }
    QueryPerformanceCounter(&now);
    double total = (double)(now.QuadPart - t0.QuadPart) / freq.QuadPart;
    Log(L"panel %u composited %.1fs in window mode: %llu presents (%.2f/s), %llu copy stalls", panel.targetId, total, presents,
        presents / std::max(total, 0.001), stalls);

    return outcome;
}

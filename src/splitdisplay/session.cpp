// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

// The "run" command: finds the configured panels, plugs their split monitors, starts one compositor
// per panel (composite.cpp, composite_window.cpp) and supervises the session until it ends, then
// gives the panels back. Also holds the state the compositors share with the session loop.

#include <Windows.h>
#include <Icm.h>
#include <sddl.h>
#include <avrt.h>
#include <slpublic.h>
#include <WtsApi32.h>

#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "cursor.h"
#include "frames.h"
#include "guard.h"
#include "layout.h"
#include "log.h"
#include "names.h"
#include "panel.h"
#include "placement.h"
#include "ring.h"
#include "session.h"
#include "shm.h"
#include "topology.h"

std::atomic_bool g_stop = false;
static std::atomic_bool g_abort = false;   // end the session (a panel was lost, or a restart is needed)
static std::atomic_bool g_restart = false; // end the session and start a new one right away
static bool g_windowMode = false;          // this session composites into a window (see "Window mode")
static HANDLE g_stopEvent = nullptr;
// Per-panel session state shared between the session loop and the panel workers,
// indexed by PanelSession::index.
std::atomic<int> g_desiredMilliHz[SD_MAX_MONITORS]; // refresh rate the panel should run at now
std::atomic<int> g_rotations[SD_MAX_MONITORS];      // DISPLAYCONFIG_ROTATION per virtual monitor
static volatile LONG64* g_heartbeat = nullptr;
// Panel workers report here; the main thread only beats while every worker is alive.
static thread_local std::atomic<ULONGLONG>* t_workerBeat = nullptr;

void Beat()
{
    if (t_workerBeat) *t_workerBeat = GetTickCount64();
    else if (g_heartbeat) InterlockedExchange64(g_heartbeat, (LONG64)GetTickCount64());
}

static bool StopRequested()
{
    if (!g_stop && g_stopEvent && WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0) g_stop = true;
    return g_stop;
}

bool ShouldExit()
{
    return StopRequested() || g_abort;
}

// Sleeps in small steps, keeping the heartbeat alive. Returns false if the session should end.
bool Nap(DWORD ms)
{
    for (DWORD t = 0; t < ms; t += 100)
    {
        Beat();
        if (ShouldExit()) return false;
        Sleep(100);
    }
    return !ShouldExit();
}

BOOL WINAPI OnCtrl(DWORD)
{
    g_stop = true;
    return TRUE;
}

void EnableDebugPrivilege()
{
    HANDLE tok;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return;
    TOKEN_PRIVILEGES tp{ 1 };
    LookupPrivilegeValueW(nullptr, SE_DEBUG_NAME, &tp.Privileges[0].Luid);
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr);
    CloseHandle(tok);
}

std::wstring HeartbeatName(DWORD pid)
{
    return L"Local\\SplitDisplay.Hb." + std::to_wstring(pid);
}

std::wstring VirtualName(size_t index)
{
    return L"Split " + std::to_wstring(index + 1);
}

static bool SameTarget(const PanelTarget& a, const PanelTarget& b)
{
    return a.adapter.LowPart == b.adapter.LowPart && a.adapter.HighPart == b.adapter.HighPart && a.targetId == b.targetId;
}

// Only Windows editions licensed for specialized displays (e.g. Enterprise, Pro for Workstations)
// let a DisplayManager client own a display removed from the desktop. On the others (e.g. Home,
// Pro) the panel can still be removed, but acquiring it fails with access denied.
bool SpecializedDisplaysLicensed()
{
    DWORD enabled = 0;
    return SUCCEEDED(SLGetWindowsInformationDWORD(L"Display-Specialized-Displays-Enabled", &enabled)) && enabled != 0;
}

// True while this session is locked: the lock screen and the sign-in screen after it run on the
// Winlogon desktop, which only SYSTEM may draw on. A window-mode compositor cannot put anything
// there, so its panel would stay black until the user signs in.
static bool SessionLocked()
{
    WTSINFOEXW* info = nullptr;
    DWORD bytes = 0;
    bool locked = false;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfoEx, (LPWSTR*)&info, &bytes) && info)
    {
        // SessionFlags is WTS_SESSIONSTATE_LOCK (0) or WTS_SESSIONSTATE_UNLOCK (1), not a bit mask.
        if (info->Level == 1) locked = info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK;
        WTSFreeMemory(info);
    }
    return locked;
}

// True while Windows shows the desktop this process runs on. Ctrl+Alt+Del, a UAC prompt on the secure
// desktop and confirmation dialogs that programs raise on a desktop of their own all switch away from
// it; a secure desktop cannot even be opened from here (access denied).
static bool OnInputDesktop()
{
    HDESK in = OpenInputDesktop(0, FALSE, GENERIC_READ);
    if (!in) return false;
    wchar_t shown[64] = {}, mine[64] = {};
    DWORD len = 0;
    bool same = GetUserObjectInformationW(in, UOI_NAME, shown, sizeof(shown), &len) &&
                GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, mine, sizeof(mine), &len) && _wcsicmp(shown, mine) == 0;
    CloseDesktop(in);
    return same;
}

// Why a window-mode compositor cannot reach its panels right now, or nullptr if it can. Its window
// only shows on its own desktop, and not even there while the lock screen is up.
static const wchar_t* HiddenReason()
{
    if (SessionLocked()) return L"session locked";
    if (!OnInputDesktop()) return L"another desktop is up (Ctrl+Alt+Del or a secure prompt)";
    return nullptr;
}

// config.ini [SplitDisplay] mode = auto (default) | exclusive | window
static bool ChooseWindowMode()
{
    auto mode = LoadConfigValue(L"mode");
    if (_wcsicmp(mode.c_str(), L"window") == 0) return true;
    if (_wcsicmp(mode.c_str(), L"exclusive") == 0) return false;
    return !SpecializedDisplaysLicensed();
}

#pragma region Runtime state (read by the settings window)

static std::wstring RuntimePath()
{
    wchar_t p[MAX_PATH];
    ExpandEnvironmentStringsW(L"%ProgramData%\\SplitDisplay\\runtime.ini", p, MAX_PATH);
    return p;
}

static void WriteRuntime(const std::vector<PanelSession>& ps)
{
    auto path = RuntimePath();
    // Written to a temp file and renamed over the original: the settings window reads this
    // file every second and must never see it half-written.
    auto temp = path + L".tmp" + std::to_wstring(GetCurrentProcessId());
    DeleteFileW(temp.c_str());
    const wchar_t* file = temp.c_str();
    WritePrivateProfileStringW(L"Runtime", L"panels", std::to_wstring(ps.size()).c_str(), file);
    for (size_t i = 0; i < ps.size(); i++)
    {
        auto sec = L"Panel" + std::to_wstring(i + 1);
        auto& p = ps[i];
        auto put = [&](const wchar_t* k, const std::wstring& v) { WritePrivateProfileStringW(sec.c_str(), k, v.c_str(), file); };
        put(L"id", p.target.monitorDevicePath);
        put(L"x", std::to_wstring(p.target.position.x));
        put(L"y", std::to_wstring(p.target.position.y));
        put(L"w", std::to_wstring(p.target.width));
        put(L"h", std::to_wstring(p.target.height));
        put(L"first", std::to_wstring(p.first));
        put(L"count", std::to_wstring(p.regions.size()));
    }
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, file); // flush
    if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(temp.c_str());
}

void ClearRuntime()
{
    DeleteFileW(RuntimePath().c_str());
}

std::vector<SplitGroup> RuntimeGroups()
{
    std::vector<SplitGroup> out;
    auto path = RuntimePath();
    int n = (int)GetPrivateProfileIntW(L"Runtime", L"panels", 0, path.c_str());
    for (int i = 1; i <= n; i++)
    {
        auto sec = L"Panel" + std::to_wstring(i);
        wchar_t id[1024] = {};
        GetPrivateProfileStringW(sec.c_str(), L"id", L"", id, 1024, path.c_str());
        SplitGroup g{ id, GetPrivateProfileIntW(sec.c_str(), L"first", 0, path.c_str()), GetPrivateProfileIntW(sec.c_str(), L"count", 0, path.c_str()) };
        if (!g.panelPath.empty() && g.count) out.push_back(std::move(g));
    }
    return out;
}

#pragma endregion

#pragma region Panels

struct PanelScan
{
    std::vector<std::pair<PanelConfig, PanelTarget>> ready; // on the desktop, can be split
    std::vector<PanelTarget> stale;                          // still removed from the desktop by us
    bool emptied = false;                                    // the user set every display to not split
};

// Resolves the configured panels to connected targets. A name-only entry must match exactly one
// active display (a foldable over DP shows up as two monitors with the same name and is left
// alone); it is then remembered by device path.
static PanelScan ScanPanels()
{
    PanelScan scan;
    auto panels = SelectedPanels();
    bool fromConfig = !panels.empty() && LoadPanels().size() == panels.size();
    if (panels.empty())
    {
        // Only before the first selection: a list the user emptied stays empty.
        if (PanelsChosen())
        {
            scan.emptied = true;
            return scan;
        }
        auto guess = AutodetectPanel();
        if (!guess) return scan;
        panels = { ConfigFor(*guess) };
        SavePanels(panels);
        fromConfig = true;
        Log(L"no display selected, auto-detected '%s'", guess->friendlyName.c_str());
    }

    auto targets = EnumTargets();
    bool upgraded = false;
    for (auto& c : panels)
    {
        std::vector<PanelTarget> active;
        for (auto& t : targets)
        {
            if (!Matches(c, t)) continue;
            if (!t.active)
            {
                // Off the desktop: ours if it is still removed via the override (e.g. after a crash).
                if (GetSpecialization(t.adapter, t.targetId).enabled) scan.stale.push_back(t);
                continue;
            }
            active.push_back(t);
        }
        if (active.size() != 1 || !active[0].width || !active[0].height) continue;
        if (c.id.empty())
        {
            c.id = active[0].monitorDevicePath;
            upgraded = true;
        }
        bool dup = false;
        for (auto& r : scan.ready) dup |= SameTarget(r.second, active[0]);
        if (!dup) scan.ready.push_back({ c, active[0] });
    }
    if (upgraded && fromConfig) SavePanels(panels);
    return scan;
}

static std::vector<RECT> RegionsFor(const PanelConfig& c, UINT width, UINT height)
{
    LayoutNode layout;
    if (c.layout.empty() || !ParseLayout(c.layout, layout) || CountRegions(layout) < 1) layout = DefaultLayout((int)width, (int)height);
    std::vector<RECT> out;
    for (auto& r : ResolveLayout(layout, (int)width, (int)height)) out.push_back(r.rc);
    return out;
}

#pragma endregion

// One panel's thread: composite, sit out display power-off, repeat.
static Outcome PanelWorker(SharedView& shm, const PanelSession& p, ULONGLONG deadline)
{
    // MMCSS like the driver's frame threads; every panel worker is latency-critical,
    // not just the window-mode one that used to be the only privileged thread.
    DWORD avTask = 0;
    HANDLE avHandle = AvSetMmThreadCharacteristicsW(L"Distribution", &avTask);
    struct AvRevert
    {
        HANDLE h;
        ~AvRevert() { if (h) AvRevertMmThreadCharacteristics(h); }
    } avRevert{ avHandle };
    try
    {
        winrt::init_apartment();
        if (g_windowMode) return CompositeWindow(shm, p, deadline);
        for (;;)
        {
            Outcome o = Composite(shm, p, deadline);
            if (o == Outcome::RefreshChanged)
            {
                // Only this panel restarts; the virtual monitors were never unplugged.
                Log(L"panel %u: restarting compositor for the new refresh rate", p.target.targetId);
                continue;
            }
            if (o != Outcome::DisplaysOff) return o;

            // Panel released (no signal -> it sleeps). Resume on the first new frame.
            Log(L"panel %u: virtual displays off, panel released", p.target.targetId);
            while (!AnyVirtualSignal(shm.get(), p))
            {
                if (!Nap(200)) return Outcome::Stop;
                if (deadline && GetTickCount64() >= deadline) return Outcome::Stop;
            }
            Log(L"panel %u: virtual displays back on", p.target.targetId);
        }
    }
    catch (winrt::hresult_error const& e)
    {
        Log(L"panel %u: WinRT error 0x%08X: %s", p.target.targetId, (UINT)e.code(), e.message().c_str());
    }
    catch (std::exception const& e)
    {
        Log(L"panel %u: error: %S", p.target.targetId, e.what());
    }
    return Outcome::Lost;
}

// Gives the split monitors the panel's colour profile, so a calibrated panel keeps its colours
// when it is split. Runs on its own thread and only reads/writes through the display colour
// APIs (Windows 10 1903+), which address a display by adapter LUID + CCD source id.
//
// Why so careful: 0.4.0 and 0.4.1 did this on the session thread with the legacy Wcs* calls and a
// GDI device name. mscms does not recognise \\.\DISPLAYn there and resolves it as a *printer*
// through the print spooler; on a machine whose spooler is slow to answer, the call blocked until
// the watchdog ended the session -- the split flashed on and straight back off. Nothing here may
// ever hold up the session again, so it is fire-and-forget.
static void StartColorProfileInheritance(const std::vector<PanelSession>& ps)
{
    struct Job
    {
        LUID adapter;
        UINT32 targetId;
        std::wstring panelName;
        std::vector<std::wstring> splits;
    };
    std::vector<Job> jobs;
    for (auto& p : ps)
    {
        Job j{ p.target.adapter, p.target.targetId, p.cfg.name, {} };
        for (UINT i = 0; i < p.regions.size(); i++) j.splits.push_back(VirtualName(p.first + i));
        jobs.push_back(std::move(j));
    }
    std::thread([jobs = std::move(jobs)] {
        using GetDefaultFn = HRESULT(WINAPI*)(WCS_PROFILE_MANAGEMENT_SCOPE, LUID, UINT32, COLORPROFILETYPE, COLORPROFILESUBTYPE, LPWSTR*);
        using AddAssociationFn = HRESULT(WINAPI*)(WCS_PROFILE_MANAGEMENT_SCOPE, PCWSTR, LUID, UINT32, BOOL, BOOL);
        HMODULE mscms = LoadLibraryExW(L"mscms.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto getDefault = mscms ? (GetDefaultFn)GetProcAddress(mscms, "ColorProfileGetDisplayDefault") : nullptr;
        auto addAssociation = mscms ? (AddAssociationFn)GetProcAddress(mscms, "ColorProfileAddDisplayAssociation") : nullptr;
        if (!getDefault || !addAssociation) return; // older Windows: keep the default profile

        // The panels are still on the desktop when the session starts: read their profiles now.
        std::vector<std::wstring> profiles(jobs.size());
        auto snap = SnapshotMonitors();
        for (size_t k = 0; k < jobs.size(); k++)
        {
            for (auto& e : snap)
            {
                if (e.adapter.LowPart != jobs[k].adapter.LowPart || e.adapter.HighPart != jobs[k].adapter.HighPart || e.targetId != jobs[k].targetId)
                    continue;
                LPWSTR name = nullptr;
                if (SUCCEEDED(getDefault(WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER, e.adapter, e.sourceId, CPT_ICC, CPST_NONE, &name)) && name)
                {
                    profiles[k] = name;
                    LocalFree(name);
                }
            }
            // The stock profile is what new monitors get anyway: nothing to inherit.
            if (_wcsicmp(profiles[k].c_str(), L"sRGB Color Space Profile.icm") == 0) profiles[k].clear();
        }
        bool any = false;
        for (auto& pr : profiles) any |= !pr.empty();
        if (!any) return;

        // Then wait (up to 20 s) for the split monitors to join the desktop and give them the same one.
        std::vector<std::vector<bool>> done(jobs.size());
        for (size_t k = 0; k < jobs.size(); k++) done[k].assign(jobs[k].splits.size(), profiles[k].empty());
        for (int attempt = 0; attempt < 40; attempt++)
        {
            bool pending = false;
            snap = SnapshotMonitors();
            for (size_t k = 0; k < jobs.size(); k++)
            {
                for (size_t i = 0; i < jobs[k].splits.size(); i++)
                {
                    if (done[k][i]) continue;
                    const MonitorSnapshot* e = FindInSnapshot(snap, jobs[k].splits[i]);
                    if (!e)
                    {
                        pending = true;
                        continue;
                    }
                    HRESULT hr = addAssociation(WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER, profiles[k].c_str(), e->adapter, e->sourceId, TRUE, FALSE);
                    Log(L"colour profile '%s' of '%s' -> %s: 0x%08X", profiles[k].c_str(), jobs[k].panelName.c_str(), jobs[k].splits[i].c_str(), (UINT)hr);
                    done[k][i] = true;
                }
            }
            if (!pending) return;
            Sleep(500);
        }
    }).detach();
}


// Stores which split monitor is the Windows primary display (`origin`: its index, or -1 when
// another display is) as each panel's primary= setting.
static void RememberPrimary(const std::vector<PanelSession>& ps, int origin)
{
    auto panels = LoadPanels();
    bool dirty = false;
    for (auto& c : panels)
    {
        int want = 0;
        for (auto& p : ps)
            if (Matches(c, p.target) && origin >= (int)p.first && origin < (int)(p.first + p.regions.size())) want = origin - (int)p.first + 1;
        dirty |= c.primary != want;
        c.primary = want;
    }
    if (!dirty) return;
    if (origin >= 0) Log(L"split monitor %d was made the primary display: remembering it", origin + 1);
    else Log(L"another display was made the primary display: no split monitor is set as primary any more");
    SavePanels(panels);
}

// One full split session: plug every panel's monitors, take the panels over, composite until
// stop / loss. Returns true if the session ended because a stop was requested.
static bool RunSession(std::vector<PanelSession>& ps, ULONGLONG deadline)
{
    SharedView shm;
    if (!shm.Open()) throw std::runtime_error("SplitDisplay driver not loaded");
    for (size_t i = 0; i < ps.size() && i < SD_MAX_MONITORS; i++)
    {
        ps[i].index = (int)i;
        g_desiredMilliHz[i] = ps[i].refreshMilliHz;
    }
    for (auto& rot : g_rotations) rot = (int)DISPLAYCONFIG_ROTATION_IDENTITY;

    // Start from a clean slate: monitors left plugged by an earlier session would keep old sizes.
    if (shm->desiredPlugged)
    {
        InterlockedExchange(&shm->desiredPlugged, 0);
        shm.Kick();
        for (int i = 0; i < 50 && std::any_of(std::begin(shm->mon), std::end(shm->mon), [](auto& m) { return m.plugged != 0; }); i++)
            if (!Nap(100)) return true;
    }

    // Where every other display sits now, so they can be put back after the desktop changes.
    std::vector<PlacedDisplay> others;
    std::vector<RECT> otherRects;
    for (auto& t : EnumTargets())
    {
        bool mine = false;
        for (auto& p : ps) mine |= SameTarget(p.target, t);
        if (t.active && !t.isVirtual && !mine)
        {
            others.push_back({ t.monitorDevicePath, t.position });
            otherRects.push_back({ t.position.x, t.position.y, t.position.x + (LONG)t.width, t.position.y + (LONG)t.height });
        }
    }

    SdConfig cfg{};
    cfg.renderAdapter = ps[0].target.adapter;
    std::vector<RECT> desktop; // where each virtual monitor goes on the Windows desktop
    for (auto& p : ps)
    {
        p.first = cfg.count;
        std::wstring desc;
        for (auto& r : p.regions)
        {
            SdMonitorConfig m{ (UINT32)(r.right - r.left), (UINT32)(r.bottom - r.top), (UINT32)p.refreshMilliHz, 0, {}, 0, 0 };
            // The region's share of the real panel, so its EDID reports true physical size
            // (and with it a correct Windows scaling recommendation) on any panel.
            if (p.target.widthMm && p.target.width) m.widthMm = (UINT32)((UINT64)p.target.widthMm * (r.right - r.left) / p.target.width);
            if (p.target.heightMm && p.target.height) m.heightMm = (UINT32)((UINT64)p.target.heightMm * (r.bottom - r.top) / p.target.height);
            for (int hz : p.rates)
                if (m.rateCount < SD_MAX_RATES) m.ratesMilliHz[m.rateCount++] = (UINT32)hz;
            cfg.mon[cfg.count++] = m;
            desktop.push_back({ p.target.position.x + r.left, p.target.position.y + r.top, p.target.position.x + r.right, p.target.position.y + r.bottom });
            desc += L" " + std::to_wstring(r.right - r.left) + L"x" + std::to_wstring(r.bottom - r.top) + L"@" + std::to_wstring(r.left) + L"," +
                    std::to_wstring(r.top);
        }
        std::wstring rates;
        for (int hz : p.rates) rates += (rates.empty() ? L"" : L"/") + FormatHz(hz);
        Log(L"panel '%s' %ux%u@%s Hz (supports %s) at (%ld,%ld), scale %d%%, monitors %u..%u:%s", p.cfg.name.c_str(), p.target.width,
            p.target.height, FormatHz(p.refreshMilliHz).c_str(), rates.empty() ? L"?" : rates.c_str(), p.target.position.x, p.target.position.y, p.scale,
            p.first + 1, cfg.count, desc.c_str());
    }

    // One split monitor can be named the Windows primary display ("Main display" in the settings
    // window, primary= in config.ini). Windows takes the display at the desktop origin for it, so
    // the whole desktop moves until that monitor sits there.
    for (auto& p : ps)
    {
        if (p.cfg.primary < 1 || p.cfg.primary > (int)p.regions.size()) continue;
        const RECT at = desktop[p.first + p.cfg.primary - 1];
        for (auto& r : desktop) OffsetRect(&r, -at.left, -at.top);
        for (auto& r : otherRects) OffsetRect(&r, -at.left, -at.top);
        for (auto& o : others)
        {
            o.position.x -= at.left;
            o.position.y -= at.top;
        }
        Log(L"'%s' split monitor %u is the primary display: desktop moved by (%ld,%ld)", p.cfg.name.c_str(), p.first + p.cfg.primary, -at.left, -at.top);
        break; // a desktop has one primary display
    }

    // Panels are still on the desktop here, so their colour profiles can be read (off-thread).
    StartColorProfileInheritance(ps);

    // Counters survive from earlier sessions, so require fresh frames after this plug. "Fresh"
    // means the sequence or the ring changed, not that it grew: a 0.4.1 driver restarts the
    // count whenever it recreates a ring, which made a strict "greater than" wait forever.
    LONG64 base[SD_MAX_MONITORS];
    UINT64 baseKey[SD_MAX_MONITORS];
    for (int i = 0; i < SD_MAX_MONITORS; i++)
    {
        base[i] = (LONG64)SdReadI64(&shm->mon[i].frameSeq);
        baseKey[i] = FrameRingKey(shm.get(), i);
    }
    // Window mode draws the cursor itself (hardware cursor): cursor moves stop costing frames and
    // partial frame copies become safe. Only if this driver has the cursor section; exclusive mode
    // keeps the OS-drawn cursor.
    {
        CursorSource probe;
        // Compatibility mode (a setting) keeps the 0.4.3 behaviour: OS-drawn cursor, whole frames.
        if (g_windowMode && probe.Open() && !ReadConfigInt(L"compat", 0)) cfg.flags |= SD_CFG_HW_CURSOR;
    }
    SdWriteConfig(shm.get(), cfg);
    InterlockedIncrement(&shm->modesGeneration);
    InterlockedExchange(&shm->desiredPlugged, 1);
    shm.Kick();
    auto live = [&] {
        for (UINT i = 0; i < cfg.count; i++)
        {
            LONG64 seq = (LONG64)SdReadI64(&shm->mon[i].frameSeq);
            bool fresh = seq > 0 && (seq != base[i] || FrameRingKey(shm.get(), i) != baseKey[i]);
            if (!shm->mon[i].plugged || !fresh || !IsTargetActive(VirtualName(i).c_str())) return false;
        }
        return true;
    };
    std::vector<std::wstring> allNames;
    for (UINT i = 0; i < cfg.count; i++) allNames.push_back(VirtualName(i));
    for (int i = 0; i < 100 && !live(); i++)
    {
        // Plugged but left off the desktop (a saved topology): switch them on ourselves,
        // and as a last resort extend the desktop to every connected display.
        if (i == 15) ActivateMonitors(allNames);
        if (i == 60) ForceExtendTopology();
        if (!Nap(100)) return true;
    }
    if (!live()) throw std::runtime_error("virtual monitors did not come up");
    Log(L"%u virtual monitors live", cfg.count);
    for (auto& p : ps)
    {
        std::vector<std::wstring> names;
        p.scales.resize(p.regions.size());
        for (UINT i = 0; i < p.regions.size(); i++)
        {
            names.push_back(VirtualName(p.first + i));
            // Per region, remembered across sessions; a region without a stored scale
            // inherits the physical panel's, as before. Changes made later in Windows
            // Settings are captured by the session loop instead of being overwritten.
            int want = p.scales[i] ? p.scales[i] : p.scale;
            p.scales[i] = want;
            if (want) SetScalePercent({ names.back() }, want);
        }
        // Windows restores the rate it last saw on each monitor; make them all the panel's rate, so a
        // later difference can only be a user change (which then applies to the whole panel).
        ForceRefresh(names, p.refreshMilliHz);
    }
    Beat();

    if (g_windowMode)
    {
        // Windows restores the layout it saved for this set of monitors, which can switch a panel off
        // (e.g. one saved by an exclusive-mode session). Window mode needs the panels on the desktop.
        for (auto& p : ps)
        {
            // Right after the split monitors appear, Windows may still refuse (ERROR_GEN_FAILURE): retry.
            for (int i = 0; i < 20 && !TargetActive(p.target.adapter, p.target.targetId); i++)
            {
                if (i % 4 == 0) ActivateTarget(p.target.adapter, p.target.targetId);
                if (!Nap(250)) return true;
            }
            if (!TargetActive(p.target.adapter, p.target.targetId)) throw std::runtime_error("could not put a panel back on the desktop");
        }

        // The panels stay on the desktop: park them one after another off the bottom-right corner of
        // everything else, so each touches the rest of the desktop at a single corner only.
        RECT box = desktop[0];
        for (auto& r : desktop) UnionRect(&box, &box, &r);
        for (auto& r : otherRects) UnionRect(&box, &box, &r);
        POINT park{ box.right, box.bottom };
        for (auto& p : ps)
        {
            others.push_back({ p.target.monitorDevicePath, park });
            p.parkOffset = { park.x - (desktop[p.first].left - p.regions[0].left), park.y - (desktop[p.first].top - p.regions[0].top) };
            Log(L"panel '%s' parked at (%ld,%ld)", p.cfg.name.c_str(), park.x, park.y);
            park.x += (LONG)p.target.width;
            park.y += (LONG)p.target.height;
        }
    }
    else
    {
        for (auto& p : ps)
        {
            LONG r = SetSpecialization(p.target.adapter, p.target.targetId, true);
            Log(L"panel '%s' removed from desktop -> %ld", p.cfg.name.c_str(), r);
            if (r != ERROR_SUCCESS) throw std::runtime_error("could not remove a panel from the desktop");
        }
        for (auto& p : ps)
            for (int i = 0; i < 40 && TargetActive(p.target.adapter, p.target.targetId); i++)
                if (!Nap(250)) return true;
    }
    // The split monitors take each panel's place in the desktop; everything else stays put.
    for (int i = 0; i < 10 && !ArrangeMonitors(desktop, others); i++)
        if (!Nap(300)) return true;
    // Moving a panel can make Windows fall back to 60 Hz; it must run at the rate of its split monitors.
    if (g_windowMode)
        for (auto& p : ps) ForceRefreshTarget(p.target.adapter, p.target.targetId, p.refreshMilliHz);
    Log(L"session: monitors arranged");
    WriteRuntime(ps);

    WindowGuard guard;
    if (g_windowMode)
    {
        std::vector<ParkedPanel> parked;
        for (auto& p : ps) parked.push_back({ PanelLocator{ p.target.adapter, p.target.targetId }, VirtualName(p.first), desktop[p.first], {} });
        guard.Start(std::move(parked));
    }
    // The split is back: undo the pile-up Windows made of the windows while it was gone.
    RestoreWindowLayout();

    // One thread per panel, each paced by its own panel's vblank.
    Log(L"session: compositing %zu panel(s)", ps.size());
    g_abort = false;
    std::vector<std::unique_ptr<std::atomic<ULONGLONG>>> beats;
    std::vector<Outcome> results(ps.size(), Outcome::Stop);
    std::vector<std::thread> workers;
    for (size_t i = 0; i < ps.size(); i++)
    {
        beats.push_back(std::make_unique<std::atomic<ULONGLONG>>(GetTickCount64()));
        workers.emplace_back([&, i] {
            t_workerBeat = beats[i].get();
            results[i] = PanelWorker(shm, ps[i], deadline);
            *beats[i] = ULLONG_MAX; // finished: never counts as stale
            if (results[i] == Outcome::Lost) g_abort = true;
        });
    }
    // Beat only while every worker is alive, so a hung panel thread trips the watchdog.
    // Every 2 s, glue each panel's monitors back together if Windows moved them apart.
    ULONGLONG nextAlign = GetTickCount64() + 2000;
    ULONGLONG nextVisible = 0;
    int hiddenPolls = 0;
    int corrections = 0;
    ULONGLONG correctionWindow = 0;
    ULONGLONG superviseStart = GetTickCount64();
    std::vector<ULONGLONG> rateGrace(ps.size(), superviseStart + 10000); // let rate switches settle before judging them
    std::map<std::pair<int, int>, std::pair<int, int>> scaleCandidates;  // (panel, region) -> (percent, matching polls)
    // The display at the desktop origin: a split monitor's index, -1 for any other display.
    constexpr int kOriginUnknown = INT_MIN;
    int originSeen = kOriginUnknown, originCandidate = kOriginUnknown, originPolls = 0;
    for (;;)
    {
        // The session was locked, or Windows switched to another desktop (Ctrl+Alt+Del, a secure
        // prompt). A window-mode panel would stay black meanwhile, so end the session and give the
        // panels back whole; the next one starts once the desktop is back. Two polls in a row, so a
        // single failed query cannot tear the split down.
        if (g_windowMode && !g_restart && GetTickCount64() >= nextVisible)
        {
            nextVisible = GetTickCount64() + 150;
            const wchar_t* why = HiddenReason();
            hiddenPolls = why ? hiddenPolls + 1 : 0;
            // Held briefly, so a prompt that is dismissed right away costs nothing.
            if (hiddenPolls >= 4)
            {
                Log(L"%s: giving the panels back meanwhile", why);
                SaveWindowLayout();
                g_restart = true;
                g_abort = true;
            }
        }

        if (GetTickCount64() >= nextAlign)
        {
            nextAlign = GetTickCount64() + 2000;
            if (GetTickCount64() - correctionWindow > 60000)
            {
                correctionWindow = GetTickCount64();
                corrections = 0;
            }
            // One CCD pass answers every question below (drifted? rates? scales? rotations?);
            // this used to be a full QueryDisplayConfig per monitor per question.
            auto snap = SnapshotMonitors();
            for (auto& e : snap)
            {
                if (e.name.rfind(L"Split ", 0) != 0) continue;
                int n = _wtoi(e.name.c_str() + 6);
                if (n >= 1 && n <= SD_MAX_MONITORS) g_rotations[n - 1] = (int)e.rotation;
            }
            for (auto& p : ps)
            {
                // If Windows keeps undoing it, stop fighting for this minute.
                if (corrections < 5 && !p.regions.empty())
                {
                    std::vector<POINT> now;
                    for (UINT i = 0; i < p.regions.size(); i++)
                        if (auto* e = FindInSnapshot(snap, VirtualName(p.first + i))) now.push_back(e->position);
                    // Only a complete group can be glued (a monitor may be switched off with Win+P).
                    // Moving it as a whole is fine; the parked panel goes along with a correction.
                    if (now.size() == p.regions.size() && !GroupAligned(p.regions, now, GroupOrigin(p.regions, now)))
                    {
                        ParkedTarget parked{ p.target.adapter, p.target.targetId, p.parkOffset };
                        if (KeepGroupAligned(p.first, p.regions, g_windowMode ? &parked : nullptr)) corrections++;
                    }
                }
                int desired = g_desiredMilliHz[p.index].load();
                if (g_windowMode && corrections < 5)
                {
                    for (auto& e : snap)
                    {
                        if (e.adapter.LowPart != p.target.adapter.LowPart || e.adapter.HighPart != p.target.adapter.HighPart ||
                            e.targetId != p.target.targetId || !e.refreshMilliHz)
                            continue;
                        if (std::abs(e.refreshMilliHz - desired) <= 100) continue;
                        Log(L"parked panel '%s' runs at %s Hz, switching it back to %s Hz", p.cfg.name.c_str(),
                            FormatHz(e.refreshMilliHz).c_str(), FormatHz(desired).c_str());
                        ForceRefreshTarget(p.target.adapter, p.target.targetId, desired);
                        corrections++;
                    }
                }

                // A split monitor's refresh rate was changed (e.g. in Settings): the whole panel
                // follows, in place -- the driver updates its mode lists and the exclusive
                // compositor re-applies its mode, so nothing is unplugged and nothing flickers
                // beyond the panel's own mode switch.
                for (UINT i = 0; i < p.regions.size(); i++)
                {
                    auto* e = FindInSnapshot(snap, VirtualName(p.first + i));
                    if (!e || !e->refreshMilliHz || std::abs(e->refreshMilliHz - desired) <= 100) continue;
                    if (GetTickCount64() < rateGrace[p.index])
                    {
                        ForceRefresh({ e->name }, desired); // still settling from the last switch: nudge, don't flip-flop
                        continue;
                    }
                    int milliHz = e->refreshMilliHz;
                    Log(L"'%s' split monitor %u switched to %s Hz: switching the whole display from %s Hz", p.cfg.name.c_str(), p.first + i + 1,
                        FormatHz(milliHz).c_str(), FormatHz(desired).c_str());
                    p.refreshMilliHz = milliHz;
                    g_desiredMilliHz[p.index] = milliHz;
                    rateGrace[p.index] = GetTickCount64() + 10000;
                    auto panels = LoadPanels();
                    for (auto& c : panels)
                        if (Matches(c, p.target)) c.refreshMilliHz = milliHz;
                    SavePanels(panels);
                    SdConfig liveCfg;
                    if (SdReadConfig(shm.get(), liveCfg))
                    {
                        for (UINT k = 0; k < p.regions.size() && p.first + k < (UINT)SD_MAX_MONITORS; k++)
                            liveCfg.mon[p.first + k].refreshMilliHz = (UINT32)milliHz;
                        SdWriteConfig(shm.get(), liveCfg);
                        InterlockedIncrement(&shm->modesGeneration);
                        shm.Kick();
                    }
                    std::vector<std::wstring> names;
                    for (UINT k = 0; k < p.regions.size(); k++) names.push_back(VirtualName(p.first + k));
                    ForceRefresh(names, milliHz);
                    if (g_windowMode) ForceRefreshTarget(p.target.adapter, p.target.targetId, milliHz);
                    break;
                }

                // Scale changes made in Settings belong to the user, not to the panel: remember
                // them per region (two matching polls, so a transition cannot be captured),
                // instead of overwriting them at every session start.
                if (GetTickCount64() - superviseStart > 15000)
                {
                    bool scaleDirty = false;
                    for (UINT i = 0; i < p.regions.size(); i++)
                    {
                        auto* e = FindInSnapshot(snap, VirtualName(p.first + i));
                        if (!e || !e->scalePercent || i >= p.scales.size()) continue;
                        auto& cand = scaleCandidates[{ p.index, (int)i }];
                        if (e->scalePercent == p.scales[i])
                        {
                            cand = { 0, 0 };
                            continue;
                        }
                        if (cand.first != e->scalePercent) cand = { e->scalePercent, 1 };
                        else cand.second++;
                        if (cand.second < 2) continue;
                        Log(L"'%s' split monitor %u scale changed to %d%%: remembering it", p.cfg.name.c_str(), p.first + i + 1, e->scalePercent);
                        p.scales[i] = e->scalePercent;
                        cand = { 0, 0 };
                        scaleDirty = true;
                    }
                    if (scaleDirty)
                    {
                        auto panels = LoadPanels();
                        for (auto& c : panels)
                            if (Matches(c, p.target)) c.scales = p.scales;
                        SavePanels(panels);
                    }
                }
            }
            // Another display was made the primary one in Windows Settings: the desktop moved as
            // a whole, nothing was rebuilt. Remember the choice (two matching polls), or the next
            // session would arrange the desktop with the old primary again. Only a change from
            // what this session first saw counts, so an arrangement Windows refused at the start
            // cannot overwrite the setting.
            int origin = kOriginUnknown;
            for (auto& e : snap)
            {
                if (e.position.x != 0 || e.position.y != 0) continue;
                int n = e.name.rfind(L"Split ", 0) == 0 ? _wtoi(e.name.c_str() + 6) : 0;
                origin = n >= 1 && n <= SD_MAX_MONITORS ? n - 1 : -1;
            }
            if (origin != kOriginUnknown)
            {
                if (originSeen == kOriginUnknown) originSeen = origin;
                if (origin == originSeen) originPolls = 0;
                else if (origin != originCandidate)
                {
                    originCandidate = origin;
                    originPolls = 1;
                }
                else if (++originPolls >= 2)
                {
                    originSeen = origin;
                    originPolls = 0;
                    RememberPrimary(ps, origin);
                }
            }
        }
        bool allDone = true, allFresh = true;
        ULONGLONG t = GetTickCount64();
        for (auto& b : beats)
        {
            ULONGLONG v = *b;
            if (v != ULLONG_MAX) allDone = false;
            if (v != ULLONG_MAX && t > v && t - v > 3000) allFresh = false;
        }
        if (allDone) break;
        if (allFresh) Beat();
        if (StopRequested()) g_abort = g_abort.load(); // workers see the stop themselves
        Sleep(100);
    }
    for (auto& w : workers) w.join();
    guard.Stop();
    if (g_restart) return false; // caller reverts and starts over without counting a failure
    for (auto r : results)
        if (r == Outcome::Lost) return false;
    return true;
}

int CmdRun(DWORD testSeconds)
{
    CreateMutexW(nullptr, TRUE, kInstanceMutexName); // held until the process ends
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        Log(L"already running");
        return 1;
    }
    // Allow Interactive Users to signal the stop event so the unprivileged settings window (and
    // "splitdisplay stop") can stop the elevated compositor without a UAC prompt.
    SECURITY_ATTRIBUTES stopSa{ sizeof(stopSa) };
    ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;IU)", SDDL_REVISION_1, &stopSa.lpSecurityDescriptor, nullptr);
    g_stopEvent = CreateEventW(&stopSa, TRUE, FALSE, kStopEventName);
    if (stopSa.lpSecurityDescriptor) LocalFree(stopSa.lpSecurityDescriptor);

    HANDLE hbMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(LONG64), HeartbeatName(GetCurrentProcessId()).c_str());
    g_heartbeat = (volatile LONG64*)MapViewOfFile(hbMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LONG64));
    Beat();

    std::thread(HotkeyThread).detach();
    winrt::init_apartment();

    ULONGLONG deadline = testSeconds ? GetTickCount64() + testSeconds * 1000ULL : 0;
    bool watchdogArmed = false;
    std::vector<std::wstring> watchdogCovered; // monitor device paths some watchdog already knows
    bool loggedOtherSession = false;
    int failures = 0;
    ULONGLONG firstFailure = 0;

    while (!StopRequested())
    {
        // Fast user switching: the instance mutex is per-session, so a second user's logon
        // task would start a second compositor that mistakes this session's specialized
        // panels for stale leftovers and reverts them. Only the console session composes;
        // everyone else waits until they become the console session.
        {
            DWORD mine = 0;
            bool console = ProcessIdToSessionId(GetCurrentProcessId(), &mine) && mine == WTSGetActiveConsoleSessionId();
            if (!console)
            {
                if (!loggedOtherSession)
                {
                    Log(L"another session is at the console; waiting");
                    loggedOtherSession = true;
                }
                if (!Nap(2000)) break;
                continue;
            }
            loggedOtherSession = false;
        }
        auto scan = ScanPanels();
        if (scan.emptied)
        {
            Log(L"no display is set to be split");
            break;
        }
        if (!scan.stale.empty())
        {
            Log(L"%zu panel(s) found off the desktop (stale state), restoring them first", scan.stale.size());
            RevertTargets(Keys(scan.stale));
            if (!Nap(1000)) break;
            continue;
        }
        if (scan.ready.empty())
        {
            // Nothing selected is connected (or it shows up as separate DP monitors): nothing to do.
            if (!Nap(2000)) break;
            continue;
        }

        SharedView probe;
        if (!probe.Open())
        {
            Log(L"driver not loaded, waiting");
            if (!Nap(5000)) break;
            continue;
        }
        probe.Close();

        // All split panels must share one GPU (the virtual monitors render on a single adapter),
        // and together they may use at most SD_MAX_MONITORS virtual monitors.
        std::vector<PanelSession> ps;
        UINT used = 0;
        LUID gpu = scan.ready[0].second.adapter;
        for (auto& [cfg, t] : scan.ready)
        {
            if (t.adapter.LowPart != gpu.LowPart || t.adapter.HighPart != gpu.HighPart)
            {
                Log(L"skipping '%s': it is on a different GPU than '%s'", cfg.name.c_str(), scan.ready[0].first.name.c_str());
                continue;
            }
            auto regions = RegionsFor(cfg, t.width, t.height);
            if (used + regions.size() > SD_MAX_MONITORS)
            {
                Log(L"skipping '%s': more than %d split monitors in total", cfg.name.c_str(), SD_MAX_MONITORS);
                continue;
            }
            used += (UINT)regions.size();
            auto rates = SupportedRefreshRatesMilli(t);
            int want = cfg.refreshMilliHz ? cfg.refreshMilliHz : (int)std::lround(t.refreshHz * 1000);
            PanelSession session;
            session.cfg = cfg;
            session.target = t;
            session.regions = regions;
            session.scale = GetScalePercentForTarget(t.adapter, t.targetId);
            session.scales = cfg.scales;
            session.refreshMilliHz = ClosestRate(rates, want);
            session.rates = rates;
            ps.push_back(std::move(session));
        }
        std::vector<PanelTarget> sessionTargets;
        for (auto& p : ps) sessionTargets.push_back(p.target);

        // Arm again when a panel joins that no living watchdog has heard of (a display plugged
        // in mid-run and picked up by a later session); the older watchdog simply stays as a
        // second, now-redundant pair of hands -- reverting is idempotent.
        bool uncovered = false;
        for (auto& t : sessionTargets)
        {
            bool known = false;
            for (auto& covered : watchdogCovered) known |= _wcsicmp(covered.c_str(), t.monitorDevicePath.c_str()) == 0;
            uncovered |= !known;
        }
        if (!watchdogArmed || uncovered)
        {
            SpawnWatchdog(sessionTargets, testSeconds ? testSeconds + 30 : 0);
            watchdogArmed = true;
            for (auto& t : sessionTargets) watchdogCovered.push_back(t.monitorDevicePath);
        }

        g_windowMode = ChooseWindowMode();

        // Nothing of a window-mode split reaches the panel while the session is locked or another
        // desktop is up, so leave the displays whole until the desktop is back: the lock screen, the
        // sign-in screen and secure prompts then show on them as on ordinary monitors. Exclusive mode
        // scans the panel out itself, whatever desktop is up.
        if (const wchar_t* why = g_windowMode ? HiddenReason() : nullptr)
        {
            Log(L"%s: leaving the displays whole meanwhile", why);
            while (HiddenReason() && !(deadline && GetTickCount64() >= deadline))
                if (!Nap(100)) break;
            if (ShouldExit() || (deadline && GetTickCount64() >= deadline)) break;
            Log(L"desktop back");
            if (!Nap(150)) break; // the panel rescan below gives Windows the rest of its moment
            continue;
        }

        Log(L"mode: %s", g_windowMode ? (SpecializedDisplaysLicensed() ? L"window (config.ini)" : L"window (this Windows edition cannot own a display)")
                                      : L"exclusive");

        bool stopped = false;
        ULONGLONG sessionStart = GetTickCount64();
        try
        {
            stopped = RunSession(ps, deadline);
        }
        catch (winrt::hresult_error const& e)
        {
            Log(L"WinRT error 0x%08X: %s", (UINT)e.code(), e.message().c_str());
        }
        catch (std::exception const& e)
        {
            Log(L"error: %S", e.what());
        }
        RevertTargets(Keys(sessionTargets));
        g_abort = false; // a lost panel ended that session only; otherwise Nap() below would end the run
        if (stopped || StopRequested() || (deadline && GetTickCount64() >= deadline)) break;
        if (g_restart)
        {
            g_restart = false;
            Log(L"restarting the split");
            continue;
        }

        // Back off on repeated failures so a persistent problem cannot flicker the screen forever. A
        // session that ran for a minute before it was lost (a GPU driver update, a replugged cable)
        // starts the count over.
        ULONGLONG t = GetTickCount64();
        if (!firstFailure || t - firstFailure > 120000 || t - sessionStart > 60000)
        {
            firstFailure = t;
            failures = 0;
        }
        if (++failures >= 3)
        {
            Log(L"3 failures within 2 minutes, giving up; the displays stay unsplit");
            break;
        }
        Log(L"session lost, retrying in 3s");
        if (!Nap(3000)) break;
    }

    // The displays are whole again, and nothing is left that Windows does not take back with the
    // process, so it ends here instead of returning. Leaving the regular way made calls into the
    // window manager: the hotkey was unregistered, and inside ExitProcess the input method library
    // unregistered its window classes. Windows keeps such calls waiting while it rebuilds the
    // desktop (see RevertTargets); in 0.6.1 that took long enough for the watchdog to take the
    // process for hung (two hang dumps, both in UnregisterClass).
    // The instance mutex goes with the process: it used to be released first, and a start asked for
    // while the process was still on its way out was ignored by Task Scheduler (one instance only).
    Log(L"exit");
    if (g_heartbeat) InterlockedExchange64(g_heartbeat, 0); // not judged any more, see CmdWatchdog
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}

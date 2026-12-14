// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#include "topology.h"

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "log.h"
#include "placement.h"

// Undocumented DisplayConfig packets used by Settings > Display > Scale (see e.g. the SetDPI tool).
// Values are relative steps from the recommended scale.
static constexpr int kGetDpiScale = -3;
static constexpr int kSetDpiScale = -4;
static const int kDpiValues[] = { 100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500 };

struct DpiScaleGet
{
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    INT32 minScaleRel;
    INT32 curScaleRel;
    INT32 maxScaleRel;
};

struct DpiScaleSet
{
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    INT32 scaleRel;
};

static bool QueryActive(std::vector<DISPLAYCONFIG_PATH_INFO>& paths, std::vector<DISPLAYCONFIG_MODE_INFO>& modes)
{
    for (int attempt = 0; attempt < 5; attempt++)
    {
        UINT32 np = 0, nm = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return false;
        paths.resize(np);
        modes.resize(nm);
        LONG r = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr);
        if (r == ERROR_INSUFFICIENT_BUFFER) continue;
        if (r != ERROR_SUCCESS) return false;
        paths.resize(np);
        modes.resize(nm);
        return true;
    }
    return false;
}

static bool IsTarget(const DISPLAYCONFIG_PATH_INFO& p, LUID adapter, UINT32 targetId)
{
    return p.targetInfo.id == targetId && p.targetInfo.adapterId.LowPart == adapter.LowPart && p.targetInfo.adapterId.HighPart == adapter.HighPart;
}

static std::wstring TargetName(const DISPLAYCONFIG_PATH_INFO& p)
{
    DISPLAYCONFIG_TARGET_DEVICE_NAME name{};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    name.header.size = sizeof(name);
    name.header.adapterId = p.targetInfo.adapterId;
    name.header.id = p.targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) return L"";
    return name.monitorFriendlyDeviceName;
}

static bool StartsWith(const std::wstring& s, const wchar_t* prefix)
{
    return s.rfind(prefix, 0) == 0;
}

static int ScalePercentForSource(LUID adapter, UINT32 sourceId, int* recommendedIdx)
{
    DpiScaleGet g{};
    g.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)kGetDpiScale;
    g.header.size = sizeof(g);
    g.header.adapterId = adapter;
    g.header.id = sourceId;
    if (DisplayConfigGetDeviceInfo(&g.header) != ERROR_SUCCESS) return 0;
    int rec = std::abs(g.minScaleRel);
    if (recommendedIdx) *recommendedIdx = rec;
    int idx = rec + g.curScaleRel;
    if (idx < 0 || idx >= (int)std::size(kDpiValues)) return 0;
    return kDpiValues[idx];
}

int GetScalePercentForTarget(LUID adapter, UINT32 targetId)
{
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActive(paths, modes)) return 0;
    for (auto& p : paths)
    {
        if (p.targetInfo.id == targetId && p.targetInfo.adapterId.LowPart == adapter.LowPart && p.targetInfo.adapterId.HighPart == adapter.HighPart)
            return ScalePercentForSource(p.sourceInfo.adapterId, p.sourceInfo.id, nullptr);
    }
    return 0;
}

void SetScalePercent(const std::vector<std::wstring>& names, int percent)
{
    int want = -1;
    for (int i = 0; i < (int)std::size(kDpiValues); i++)
        if (kDpiValues[i] == percent) want = i;
    if (want < 0) return;

    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActive(paths, modes)) return;
    for (auto& p : paths)
    {
        if (std::find(names.begin(), names.end(), TargetName(p)) == names.end()) continue;
        int rec = 0;
        int cur = ScalePercentForSource(p.sourceInfo.adapterId, p.sourceInfo.id, &rec);
        if (cur == percent) continue;
        DpiScaleSet s{};
        s.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)kSetDpiScale;
        s.header.size = sizeof(s);
        s.header.adapterId = p.sourceInfo.adapterId;
        s.header.id = p.sourceInfo.id;
        s.scaleRel = want - rec;
        LONG r = DisplayConfigSetDeviceInfo(&s.header);
        Log(L"scale '%s' %d%% -> %d%%: %ld", TargetName(p).c_str(), cur, percent, r);
    }
}

static std::wstring TargetDevicePath(const DISPLAYCONFIG_PATH_INFO& p)
{
    DISPLAYCONFIG_TARGET_DEVICE_NAME name{};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    name.header.size = sizeof(name);
    name.header.adapterId = p.targetInfo.adapterId;
    name.header.id = p.targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) return L"";
    return name.monitorDevicePath;
}

bool ArrangeMonitors(const std::vector<RECT>& regions, const std::vector<PlacedDisplay>& others)
{
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActive(paths, modes)) return false;

    std::vector<DISPLAYCONFIG_SOURCE_MODE*> slot(regions.size(), nullptr);
    std::vector<std::pair<DISPLAYCONFIG_SOURCE_MODE*, POINT>> keep; // other displays -> saved position
    for (auto& p : paths)
    {
        if (p.sourceInfo.modeInfoIdx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID || p.sourceInfo.modeInfoIdx >= modes.size()) continue;
        auto& mi = modes[p.sourceInfo.modeInfoIdx];
        if (mi.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) continue;
        auto n = TargetName(p);
        bool mine = false;
        for (size_t i = 0; i < regions.size(); i++)
        {
            if (n == L"Split " + std::to_wstring(i + 1))
            {
                slot[i] = &mi.sourceMode;
                mine = true;
            }
        }
        if (mine) continue;
        auto path = TargetDevicePath(p);
        for (auto& o : others)
            if (_wcsicmp(o.devicePath.c_str(), path.c_str()) == 0) keep.push_back({ &mi.sourceMode, o.position });
    }
    for (auto* s : slot)
        if (!s) return false;

    auto want = [&](size_t i) { return POINTL{ regions[i].left, regions[i].top }; };
    bool done = true;
    for (size_t i = 0; i < regions.size(); i++)
        if (slot[i]->position.x != want(i).x || slot[i]->position.y != want(i).y) done = false;
    for (auto& [mode, pos] : keep)
        if (mode->position.x != pos.x || mode->position.y != pos.y) done = false;
    if (done) return true;

    for (size_t i = 0; i < regions.size(); i++) slot[i]->position = want(i);
    for (auto& [mode, pos] : keep) mode->position = { pos.x, pos.y };

    LONG r = SetDisplayConfig((UINT32)paths.size(), paths.data(), (UINT32)modes.size(), modes.data(),
        SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE);
    Log(L"arrange %zu monitors, %zu active paths: %ld", regions.size(), paths.size(), r);
    return false; // verify on the next call
}

bool KeepGroupAligned(UINT first, const std::vector<RECT>& regions, const ParkedTarget* parked)
{
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (regions.empty() || !QueryActive(paths, modes)) return false;

    std::vector<DISPLAYCONFIG_SOURCE_MODE*> slot(regions.size(), nullptr);
    DISPLAYCONFIG_SOURCE_MODE* panel = nullptr;
    for (auto& p : paths)
    {
        if (p.sourceInfo.modeInfoIdx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID || p.sourceInfo.modeInfoIdx >= modes.size()) continue;
        auto& mi = modes[p.sourceInfo.modeInfoIdx];
        if (mi.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) continue;
        if (parked && IsTarget(p, parked->adapter, parked->targetId)) panel = &mi.sourceMode;
        auto n = TargetName(p);
        for (size_t i = 0; i < regions.size(); i++)
            if (n == L"Split " + std::to_wstring(first + i + 1)) slot[i] = &mi.sourceMode;
    }
    for (auto* s : slot)
        if (!s) return false; // e.g. a monitor switched off with Win+P: nothing to glue

    std::vector<POINT> now;
    for (auto* s : slot) now.push_back({ s->position.x, s->position.y });
    POINT origin = GroupOrigin(regions, now);
    if (GroupAligned(regions, now, origin)) return false;

    std::wstring was;
    for (size_t i = 0; i < regions.size(); i++)
    {
        was += L" (" + std::to_wstring(now[i].x) + L"," + std::to_wstring(now[i].y) + L")";
        POINT want = MemberPosition(regions, origin, i);
        slot[i]->position = { want.x, want.y };
    }
    if (panel)
    {
        was += L", panel (" + std::to_wstring(panel->position.x) + L"," + std::to_wstring(panel->position.y) + L")";
        panel->position = { origin.x + parked->offset.x, origin.y + parked->offset.y };
    }
    LONG r = SetDisplayConfig((UINT32)paths.size(), paths.data(), (UINT32)modes.size(), modes.data(),
        SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE);
    Log(L"split monitors %u..%zu drifted apart (was%s), re-aligned: %ld", first + 1, first + regions.size(), was.c_str(), r);
    return true;
}

static int MilliHz(const DISPLAYCONFIG_RATIONAL& r)
{
    return r.Denominator ? (int)(((long long)r.Numerator * 1000 + r.Denominator / 2) / r.Denominator) : 0;
}

std::wstring FormatHz(int milliHz)
{
    if (milliHz % 1000 == 0) return std::to_wstring(milliHz / 1000);
    wchar_t buf[32];
    swprintf_s(buf, L"%d.%02d", milliHz / 1000, (milliHz % 1000 + 5) / 10);
    return buf;
}

static void ForceRefreshWhere(const std::function<bool(const DISPLAYCONFIG_PATH_INFO&)>& wanted, int milliHz)
{
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (milliHz <= 0 || !QueryActive(paths, modes)) return;
    for (auto& p : paths)
    {
        int cur = MilliHz(p.targetInfo.refreshRate);
        if (!wanted(p) || std::abs(cur - milliHz) <= 100) continue;
        int hz = (milliHz + 500) / 1000;
        auto n = TargetName(p);
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = p.sourceInfo.adapterId;
        src.header.id = p.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) continue;
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        dm.dmFields = DM_DISPLAYFREQUENCY;
        dm.dmDisplayFrequency = (DWORD)hz;
        LONG r = ChangeDisplaySettingsExW(src.viewGdiDeviceName, &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
        Log(L"refresh '%s' %s -> %s Hz: %ld", n.c_str(), FormatHz(cur).c_str(), FormatHz(milliHz).c_str(), r);
    }
}

void ForceRefresh(const std::vector<std::wstring>& names, int milliHz)
{
    ForceRefreshWhere([&](const DISPLAYCONFIG_PATH_INFO& p) { return std::find(names.begin(), names.end(), TargetName(p)) != names.end(); }, milliHz);
}

void ForceRefreshTarget(LUID adapter, UINT32 targetId, int milliHz)
{
    ForceRefreshWhere([&](const DISPLAYCONFIG_PATH_INFO& p) { return IsTarget(p, adapter, targetId); }, milliHz);
}

int CurrentRefreshMilliOfTarget(LUID adapter, UINT32 targetId)
{
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActive(paths, modes)) return 0;
    for (auto& p : paths)
        if (IsTarget(p, adapter, targetId)) return MilliHz(p.targetInfo.refreshRate);
    return 0;
}

bool DesktopRectOf(const std::wstring& name, RECT& out)
{
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActive(paths, modes)) return false;
    for (auto& p : paths)
    {
        if (TargetName(p) != name || p.sourceInfo.modeInfoIdx >= modes.size()) continue;
        auto& mi = modes[p.sourceInfo.modeInfoIdx];
        if (mi.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) continue;
        auto& sm = mi.sourceMode;
        out = { sm.position.x, sm.position.y, sm.position.x + (LONG)sm.width, sm.position.y + (LONG)sm.height };
        return true;
    }
    return false;
}

int CurrentRefreshMilliOf(const std::wstring& name)
{
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActive(paths, modes)) return 0;
    for (auto& p : paths)
    {
        if (TargetName(p) == name) return MilliHz(p.targetInfo.refreshRate);
    }
    return 0;
}

static bool ActivateWhere(const std::function<bool(const DISPLAYCONFIG_PATH_INFO&)>& wanted, const wchar_t* what)
{
    std::vector<DISPLAYCONFIG_PATH_INFO> all;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    for (int attempt = 0; attempt < 5; attempt++)
    {
        UINT32 np = 0, nm = 0;
        if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &np, &nm) != ERROR_SUCCESS) return false;
        all.resize(np);
        modes.resize(nm);
        LONG r = QueryDisplayConfig(QDC_ALL_PATHS, &np, all.data(), &nm, modes.data(), nullptr);
        if (r == ERROR_INSUFFICIENT_BUFFER) continue;
        if (r != ERROR_SUCCESS) return false;
        all.resize(np);
        modes.resize(nm);
        break;
    }

    auto sameSource = [](const DISPLAYCONFIG_PATH_INFO& a, const DISPLAYCONFIG_PATH_INFO& b) {
        return a.sourceInfo.adapterId.LowPart == b.sourceInfo.adapterId.LowPart && a.sourceInfo.adapterId.HighPart == b.sourceInfo.adapterId.HighPart &&
               a.sourceInfo.id == b.sourceInfo.id;
    };
    auto sameTarget = [](const DISPLAYCONFIG_PATH_INFO& a, const DISPLAYCONFIG_PATH_INFO& b) {
        return a.targetInfo.adapterId.LowPart == b.targetInfo.adapterId.LowPart && a.targetInfo.adapterId.HighPart == b.targetInfo.adapterId.HighPart &&
               a.targetInfo.id == b.targetInfo.id;
    };

    // Keep everything that is active now, and add one path (with a free source) per wanted target.
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    for (auto& p : all)
        if (p.flags & DISPLAYCONFIG_PATH_ACTIVE) paths.push_back(p);
    int added = 0;
    for (auto& p : all)
    {
        if ((p.flags & DISPLAYCONFIG_PATH_ACTIVE) || !p.targetInfo.targetAvailable) continue;
        if (!wanted(p)) continue;
        bool busy = false;
        for (auto& q : paths) busy |= sameSource(p, q) || sameTarget(p, q);
        if (busy) continue;
        DISPLAYCONFIG_PATH_INFO n = p;
        n.flags |= DISPLAYCONFIG_PATH_ACTIVE;
        n.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        n.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        paths.push_back(n);
        added++;
    }
    if (!added) return false;
    LONG r = SetDisplayConfig((UINT32)paths.size(), paths.data(), (UINT32)modes.size(), modes.data(),
        SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE);
    Log(L"Windows left %d %s off the desktop; activating: %ld", added, what, r);
    return r == ERROR_SUCCESS;
}

bool ActivateMonitors(const std::vector<std::wstring>& names)
{
    return ActivateWhere([&](const DISPLAYCONFIG_PATH_INFO& p) { return std::find(names.begin(), names.end(), TargetName(p)) != names.end(); },
        L"split monitor(s)");
}

bool ActivateTarget(LUID adapter, UINT32 targetId)
{
    return ActivateWhere([&](const DISPLAYCONFIG_PATH_INFO& p) { return IsTarget(p, adapter, targetId); }, L"panel(s)");
}

bool IsTargetActive(const wchar_t* namePrefix)
{
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActive(paths, modes)) return false;
    for (auto& p : paths)
        if (StartsWith(TargetName(p), namePrefix)) return true;
    return false;
}

void ForceExtendTopology()
{
    LONG r = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
    Log(L"force extend topology: %ld", r);
}

bool FoldSplitIntoPanels(const std::vector<SplitGroup>& groups)
{
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActive(paths, modes)) return false;
    auto source = [&](const DISPLAYCONFIG_PATH_INFO& p) -> DISPLAYCONFIG_SOURCE_MODE* {
        if (p.sourceInfo.modeInfoIdx >= modes.size()) return nullptr;
        auto& mi = modes[p.sourceInfo.modeInfoIdx];
        return mi.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE ? &mi.sourceMode : nullptr;
    };

    std::vector<DISPLAYCONFIG_PATH_INFO> keep;
    std::vector<std::pair<UINT, POINTL>> split; // split monitor index -> where it is on the desktop
    for (auto& p : paths)
    {
        auto n = TargetName(p);
        if (!StartsWith(n, L"Split "))
        {
            keep.push_back(p);
            continue;
        }
        if (auto* s = source(p)) split.push_back({ (UINT)_wtoi(n.c_str() + 6) - 1, s->position });
    }
    if (split.empty() || keep.empty()) return false;

    for (auto& g : groups)
    {
        bool any = false;
        POINTL origin{};
        for (auto& [i, at] : split)
        {
            if (i < g.first || i >= g.first + g.count) continue;
            origin = any ? POINTL{ std::min(origin.x, at.x), std::min(origin.y, at.y) } : at;
            any = true;
        }
        if (!any) continue;
        for (auto& p : keep)
        {
            if (_wcsicmp(TargetDevicePath(p).c_str(), g.panelPath.c_str()) != 0) continue;
            if (auto* s = source(p)) s->position = origin;
        }
    }
    // Not saved: Windows would keep the split monitors switched off the next time they are plugged.
    LONG r = SetDisplayConfig((UINT32)keep.size(), keep.data(), (UINT32)modes.size(), modes.data(),
        SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
    Log(L"revert: %zu split monitors off the desktop, panels in their place: %ld", paths.size() - keep.size(), r);
    return r == ERROR_SUCCESS;
}

std::wstring GdiNameOfTarget(LUID adapter, UINT32 targetId)
{
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActive(paths, modes)) return L"";
    for (auto& p : paths)
    {
        if (p.targetInfo.id != targetId || p.targetInfo.adapterId.LowPart != adapter.LowPart || p.targetInfo.adapterId.HighPart != adapter.HighPart)
            continue;
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = p.sourceInfo.adapterId;
        src.header.id = p.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) == ERROR_SUCCESS) return src.viewGdiDeviceName;
    }
    return L"";
}

std::vector<MonitorSnapshot> SnapshotMonitors()
{
    std::vector<MonitorSnapshot> out;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActive(paths, modes)) return out;
    for (auto& p : paths)
    {
        MonitorSnapshot s;
        s.name = TargetName(p);
        s.devicePath = TargetDevicePath(p);
        s.adapter = p.targetInfo.adapterId;
        s.targetId = p.targetInfo.id;
        s.sourceId = p.sourceInfo.id;
        s.refreshMilliHz = MilliHz(p.targetInfo.refreshRate);
        s.rotation = p.targetInfo.rotation;
        s.scalePercent = ScalePercentForSource(p.sourceInfo.adapterId, p.sourceInfo.id, nullptr);
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = p.sourceInfo.adapterId;
        src.header.id = p.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) == ERROR_SUCCESS) s.gdiName = src.viewGdiDeviceName;
        if (p.sourceInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && p.sourceInfo.modeInfoIdx < modes.size())
        {
            auto& mi = modes[p.sourceInfo.modeInfoIdx];
            if (mi.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
            {
                s.position = { mi.sourceMode.position.x, mi.sourceMode.position.y };
                s.width = mi.sourceMode.width;
                s.height = mi.sourceMode.height;
            }
        }
        out.push_back(std::move(s));
    }
    return out;
}

const MonitorSnapshot* FindInSnapshot(const std::vector<MonitorSnapshot>& snap, const std::wstring& name)
{
    for (auto& s : snap)
        if (s.name == name) return &s;
    return nullptr;
}

std::wstring GdiNameOfMonitor(const std::wstring& name)
{
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActive(paths, modes)) return L"";
    for (auto& p : paths)
    {
        if (TargetName(p) != name) continue;
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = p.sourceInfo.adapterId;
        src.header.id = p.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) == ERROR_SUCCESS) return src.viewGdiDeviceName;
    }
    return L"";
}

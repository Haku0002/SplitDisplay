// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

// Giving panels back to the desktop: the revert and stop commands, crash and hang dumps, and the
// watchdog process that reverts when the compositor dies or hangs.

#include <Windows.h>
#include <DbgHelp.h>

#include <algorithm>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "log.h"
#include "names.h"
#include "panel.h"
#include "session.h"
#include "shm.h"
#include "topology.h"

bool TargetActive(LUID luid, UINT32 targetId)
{
    for (auto& t : EnumTargets())
        if (t.adapter.LowPart == luid.LowPart && t.adapter.HighPart == luid.HighPart && t.targetId == targetId) return t.active;
    return false;
}

static void UnplugVirtual()
{
    SharedView v;
    if (!v.Open()) return;
    InterlockedExchange(&v->desiredPlugged, 0);
    v.Kick();
    auto anyPlugged = [&] { return std::any_of(std::begin(v->mon), std::end(v->mon), [](auto& m) { return m.plugged != 0; }); };
    for (int i = 0; i < 50 && anyPlugged(); i++)
    {
        Beat();
        Sleep(100);
    }
    Log(L"revert: virtual monitors unplugged%s", anyPlugged() ? L" (some still plugged)" : L"");
}

// Maps each key to the target its panel is on now. A panel that is not listed (e.g. for a moment during
// a GPU reset) is waited for a few seconds, then dropped: there is nothing to give back.
static std::vector<std::pair<LUID, UINT32>> CurrentKeys(const std::vector<PanelKey>& keys)
{
    std::vector<std::pair<LUID, UINT32>> out;
    std::vector<bool> found(keys.size());
    for (int attempt = 0; attempt < 16; attempt++)
    {
        auto targets = EnumTargets();
        for (size_t k = 0; k < keys.size(); k++)
        {
            if (found[k]) continue;
            auto& key = keys[k];
            for (auto& t : targets)
            {
                bool same = t.targetId == key.targetId && t.adapter.LowPart == key.adapter.LowPart && t.adapter.HighPart == key.adapter.HighPart;
                bool moved = !same && !key.path.empty() && _wcsicmp(t.monitorDevicePath.c_str(), key.path.c_str()) == 0;
                if (!same && !moved) continue;
                if (moved) Log(L"revert: panel %u is now target %u on adapter %08X:%08X", key.targetId, t.targetId, t.adapter.HighPart, t.adapter.LowPart);
                out.push_back({ t.adapter, t.targetId });
                found[k] = true;
                break;
            }
        }
        if (std::all_of(found.begin(), found.end(), [](bool f) { return f; })) return out;
        Beat();
        Sleep(250);
    }
    for (size_t k = 0; k < keys.size(); k++)
        if (!found[k]) Log(L"revert: panel %u is not connected", keys[k].targetId);
    return out;
}

// Idempotent: panels back on the desktop first, then remove the virtual monitors.
void RevertTargets(const std::vector<PanelKey>& keys)
{
    auto targets = CurrentKeys(keys);
    bool givenBack = false;
    for (auto& [luid, id] : targets)
    {
        auto spec = GetSpecialization(luid, id);
        if (spec.ok && !spec.enabled) continue; // never removed (window mode) or already back
        givenBack = true;
        for (int i = 0; i < 10; i++)
        {
            Beat();
            LONG r = SetSpecialization(luid, id, false);
            if (r == ERROR_SUCCESS) Log(L"revert: panel %u returned to the desktop", id);
            if (r == ERROR_SUCCESS || r == ERROR_GEN_FAILURE) break; // GEN_FAILURE: nothing to undo
            Log(L"revert: SetSpecialization(false) -> %ld", r);
            Sleep(500);
        }
    }
    for (auto& [luid, id] : targets)
        for (int i = 0; i < 20 && !TargetActive(luid, id); i++)
        {
            Beat();
            Sleep(250);
        }

    // Window mode: the panels are on the desktop, parked beside their split monitors. Unplugged
    // while they were part of the desktop, the split monitors of two displays left Windows busy
    // rebuilding it: window calls of any program waited 3 s and more, usually twice in a row
    // (0.6.1, measured from another process). With the desktop given its final shape in one change
    // first, what is unplugged is no longer part of it, and the same calls wait under a second.
    if (!givenBack) FoldSplitIntoPanels(RuntimeGroups());
    UnplugVirtual();
    ClearRuntime();

    bool allActive = true;
    for (auto& [luid, id] : targets) allActive &= TargetActive(luid, id);
    if (!allActive)
    {
        Beat();
        Sleep(1000);
        Beat();
        allActive = true;
        for (auto& [luid, id] : targets) allActive &= TargetActive(luid, id);
        if (!allActive) ForceExtendTopology();
    }
    Log(L"revert: done, all panels active=%d", allActive);
}

std::vector<PanelKey> Keys(const std::vector<PanelTarget>& ts)
{
    std::vector<PanelKey> out;
    for (auto& t : ts) out.push_back({ t.adapter, t.targetId, t.monitorDevicePath });
    return out;
}

int CmdRevert()
{
    std::vector<PanelTarget> ts;
    auto panels = SelectedPanels();
    for (auto& t : EnumTargets())
        for (auto& c : panels)
            if (Matches(c, t)) ts.push_back(t);
    RevertTargets(Keys(ts));
    return ts.empty() ? 1 : 0;
}

int CmdStop()
{
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, kStopEventName);
    if (!e)
    {
        Log(L"stop: no running instance");
        return 1;
    }
    SetEvent(e);
    CloseHandle(e);
    Log(L"stop: signalled");
    return 0;
}

// Dumps go next to the logs. They are tens of MB each, so only the newest few are kept.
static void PruneDumps(size_t keep)
{
    wchar_t dir[MAX_PATH];
    ExpandEnvironmentStringsW(L"%ProgramData%\\SplitDisplay", dir, MAX_PATH);
    std::vector<std::pair<ULONGLONG, std::wstring>> found;
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((std::wstring(dir) + L"\\*.dmp").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do found.push_back({ ((ULONGLONG)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime, std::wstring(dir) + L"\\" + fd.cFileName });
    while (FindNextFileW(find, &fd));
    FindClose(find);
    std::sort(found.rbegin(), found.rend());
    for (size_t i = keep; i < found.size(); i++) DeleteFileW(found[i].second.c_str());
}

// Writes a minidump of `proc` to %ProgramData%\SplitDisplay\<kind>-<pid>-<tick>.dmp. Used for
// crashes (in process, with the exception record) and for hangs (the watchdog dumps the stuck
// compositor before ending it): without one, a failure in the field leaves nothing to look at.
// No heap use, so it is safe from a crash handler.
bool WriteDump(HANDLE proc, DWORD pid, const wchar_t* kind, EXCEPTION_POINTERS* ep, wchar_t (&path)[MAX_PATH])
{
    wchar_t dir[MAX_PATH];
    ExpandEnvironmentStringsW(L"%ProgramData%\\SplitDisplay", dir, MAX_PATH);
    CreateDirectoryW(dir, nullptr);
    swprintf_s(path, L"%s\\%s-%lu-%llu.dmp", dir, kind, pid, GetTickCount64());
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId = GetCurrentThreadId();
    mei.ExceptionPointers = ep;
    mei.ClientPointers = FALSE;
    auto type = (MINIDUMP_TYPE)(MiniDumpWithThreadInfo | MiniDumpWithHandleData | MiniDumpWithUnloadedModules |
                                MiniDumpWithIndirectlyReferencedMemory | MiniDumpScanMemory);
    BOOL ok = MiniDumpWriteDump(proc, pid, f, type, ep ? &mei : nullptr, nullptr, nullptr);
    CloseHandle(f);
    if (!ok) DeleteFileW(path);
    return ok != FALSE;
}

// watchdog <parentPid> <maxSeconds> <luidLow>:<luidHigh>:<targetId> ...
int CmdWatchdog(int argc, wchar_t** argv)
{
    DWORD parentPid = wcstoul(argv[2], nullptr, 10);
    DWORD maxSeconds = wcstoul(argv[3], nullptr, 10);
    std::vector<PanelKey> targets; // each "lo:hi:id", then the monitor device path
    for (int i = 4; i < argc; i++)
    {
        unsigned long lo = 0, id = 0;
        long hi = 0;
        if (swscanf_s(argv[i], L"%lu:%ld:%lu", &lo, &hi, &id) != 3) continue;
        std::wstring path = i + 1 < argc && wcschr(argv[i + 1], L'#') ? argv[++i] : L"";
        targets.push_back({ LUID{ lo, hi }, (UINT32)id, path });
    }

    HANDLE parent = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, parentPid);
    const wchar_t* reason = L"compositor exited";
    if (parent)
    {
        volatile LONG64* hb = nullptr;
        ULONGLONG start = GetTickCount64();
        for (;;)
        {
            if (WaitForSingleObject(parent, 250) == WAIT_OBJECT_0) break;
            if (!hb)
            {
                HANDLE map = OpenFileMappingW(FILE_MAP_READ, FALSE, HeartbeatName(parentPid).c_str());
                if (map) hb = (volatile LONG64*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, sizeof(LONG64));
            }
            ULONGLONG now = GetTickCount64();
            LONG64 last = hb ? *hb : 0; // 0: not beating yet, or reverted by itself and on its way out
            if (last && now - (ULONGLONG)last > 6000)
            {
                reason = L"heartbeat lost";
                // Capture where it is stuck before ending it: a hang leaves no other trace.
                if (HANDLE dumpable = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE, FALSE, parentPid))
                {
                    PruneDumps(4);
                    wchar_t dump[MAX_PATH];
                    if (WriteDump(dumpable, parentPid, L"hang", nullptr, dump)) Log(L"watchdog: compositor stopped responding; hang dump written to %s", dump);
                    else Log(L"watchdog: compositor stopped responding; hang dump failed (%lu)", GetLastError());
                    CloseHandle(dumpable);
                }
                TerminateProcess(parent, 0xDEAD);
                break;
            }
            if (maxSeconds && now - start > maxSeconds * 1000ULL)
            {
                reason = L"test time limit";
                TerminateProcess(parent, 0xDEAD);
                break;
            }
        }
        WaitForSingleObject(parent, 5000);
    }
    Log(L"watchdog: %s, reverting %zu panel(s)", reason, targets.size());
    RevertTargets(targets);
    return 0;
}

void SpawnWatchdog(const std::vector<PanelTarget>& ts, DWORD maxSeconds)
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" watchdog " + std::to_wstring(GetCurrentProcessId()) + L" " + std::to_wstring(maxSeconds);
    for (auto& t : ts)
        cmd += L" " + std::to_wstring(t.adapter.LowPart) + L":" + std::to_wstring(t.adapter.HighPart) + L":" + std::to_wstring(t.targetId) + L" \"" +
               t.monitorDevicePath + L"\"";
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &si, &pi) &&
        !CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si, &pi))
        throw std::runtime_error("failed to start watchdog");
    Log(L"watchdog pid %lu armed for %zu panel(s) (limit %lus)", pi.dwProcessId, ts.size(), maxSeconds);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

// splitdisplay: turns physical displays into several native Windows monitors each.
//
//   splitdisplay run [--test SECONDS]   plug virtual monitors, take over the panels, composite;
//                                       without --test it keeps running and heals itself
//   splitdisplay stop                   ask a running instance to exit (it reverts on the way out)
//   splitdisplay revert                 give the panels back to the desktop, unplug virtual monitors
//   splitdisplay configure --panel NAME split only the display called NAME (config.ini)
//   splitdisplay autodetect             select a display if none is selected yet
//   splitdisplay autostart on|off|keep  create the logon task with its sign-in start on or off;
//                                       keep: as it is now, on if there is no task yet
//   splitdisplay watchdog ...           (internal) guards a running compositor
//   splitdisplay stage-install ...      (internal) elevated half of install / update, see updater.h
//   splitdisplay                        (no arguments) open the settings window
//
// Any command accepts --panel "<monitor name prefix>" to work on that display only (not saved).
//
// Exclusive mode owns each panel through DisplayManager; window mode (Windows editions without
// display specialization, or mode=window in config.ini) shows the split monitors in a window on it.
//
// Emergency exit while running: Ctrl+Alt+Shift+F12.

#include <Windows.h>
#include <Shellapi.h>

#include <string>
#include <vector>

#include "autostart.h"
#include "log.h"
#include "panel.h"
#include "session.h"
#include "updater.h"

int RunGui();

// A crash leaves a minidump next to the logs. The watchdog restores the display either way,
// but without a dump a field crash is undiagnosable.
static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep)
{
    static volatile LONG inside = 0;
    if (InterlockedExchange(&inside, 1)) return EXCEPTION_EXECUTE_HANDLER;
    wchar_t path[MAX_PATH];
    if (WriteDump(GetCurrentProcess(), GetCurrentProcessId(), L"crash", ep, path)) Log(L"crashed; minidump written to %s", path);
    return EXCEPTION_EXECUTE_HANDLER;
}

static bool IsElevated()
{
    HANDLE tok;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION e{};
    DWORD len = 0;
    bool ok = GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &len) && e.TokenIsElevated;
    CloseHandle(tok);
    return ok;
}

static std::wstring QuoteArg(const std::wstring& arg)
{
    if (arg.empty()) return L"\"\"";
    if (arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    for (wchar_t c : arg)
    {
        if (c == L'\\' || c == L'"') out += L'\\';
        out += c;
    }
    return out + L"\"";
}

// The binary is asInvoker: the settings window (and the links it opens) run unprivileged,
// and only the commands that truly need it (composing, reverting, the logon task) ask for
// elevation by relaunching themselves. Returns the elevated process's exit code when
// waited for, 0 when detached (the run command: the elevated twin is the real instance).
static int RelaunchElevated(int argc, wchar_t** argv, bool wait)
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring params;
    for (int i = 1; i < argc; i++) params += (params.empty() ? L"" : L" ") + QuoteArg(argv[i]);
    SHELLEXECUTEINFOW sei{ sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exe;
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei))
    {
        Log(L"elevation declined or failed: %lu", GetLastError());
        return 1;
    }
    int code = 0;
    if (sei.hProcess)
    {
        if (wait)
        {
            WaitForSingleObject(sei.hProcess, INFINITE);
            DWORD ec = 1;
            GetExitCodeProcess(sei.hProcess, &ec);
            code = (int)ec;
        }
        CloseHandle(sei.hProcess);
    }
    return code;
}

int wmain(int argc, wchar_t** argv)
{
    LogInit(L"splitdisplay.log");
    SetUnhandledExceptionFilter(CrashFilter);
    // Elevation must be decided before ParsePanelOption rewrites argv, so the elevated twin
    // receives the original command line including --panel.
    {
        std::wstring rawCmd;
        for (int i = 1; i < argc; i++)
        {
            if (_wcsicmp(argv[i], L"--panel") == 0) i++; // skip its value
            else rawCmd = argv[i];
            if (!rawCmd.empty()) break;
        }
        bool needsAdmin = rawCmd == L"run" || rawCmd == L"revert" || rawCmd == L"autostart" || rawCmd == L"watchdog" || rawCmd == L"stage-install";
        if (needsAdmin && !IsElevated()) return RelaunchElevated(argc, argv, rawCmd != L"run" && rawCmd != L"watchdog");
    }
    SetConsoleCtrlHandler(OnCtrl, TRUE);
    ParsePanelOption(argc, argv);
    if (argc == 1) return RunGui();
    std::wstring cmd = argv[1];

    if (cmd == L"configure")
    {
        // Split only the named display; remembered by device path when the name is unambiguous.
        auto sel = SelectedPanels();
        if (sel.empty())
        {
            Log(L"configure: pass --panel NAME");
            return 1;
        }
        std::vector<PanelTarget> hits;
        for (auto& t : EnumTargets())
            if (Matches(sel[0], t)) hits.push_back(t);
        PanelConfig c = hits.size() == 1 ? ConfigFor(hits[0]) : sel[0];
        c.layout = sel[0].layout;
        SavePanels({ c });
        Log(L"configure: split '%s' %s", c.name.c_str(), c.id.empty() ? L"(by name)" : c.id.c_str());
        return 0;
    }
    if (cmd == L"autodetect")
    {
        // Keeps an existing selection; otherwise picks the only tall display, or the only display.
        if (!LoadPanels().empty())
        {
            Log(L"autodetect: keeping the existing selection");
            return 0;
        }
        auto t = AutodetectPanel();
        if (!t)
        {
            Log(L"autodetect: several displays, choose in the settings window");
            return 2;
        }
        SavePanels({ ConfigFor(*t) });
        Log(L"autodetect: selected '%s' (%s)", t->friendlyName.c_str(), t->monitorDevicePath.c_str());
        return 0;
    }
    if (cmd == L"autostart" && argc > 2)
    {
        // The installer uses "keep": an upgrade must not turn sign-in start back on.
        bool on = _wcsicmp(argv[2], L"keep") == 0 ? GetAutostart() != AutostartState::Disabled : _wcsicmp(argv[2], L"on") == 0;
        return SetAutostart(on) ? 0 : 1;
    }
    if (cmd == L"run")
    {
        DWORD test = 0;
        if (argc > 3 && std::wstring(argv[2]) == L"--test") test = (DWORD)_wtoi(argv[3]);
        return CmdRun(test);
    }
    if (cmd == L"install")
    {
        std::wstring err;
        if (!RunLocalInstall([](const std::wstring& s) { Log(L"install: %s", s.c_str()); }, err))
        {
            Log(L"install failed: %s", err.c_str());
            return 1;
        }
        return 0;
    }
    if (cmd == L"update")
    {
        auto rel = CheckForGitHubUpdate();
        if (!rel.ok)
        {
            Log(L"update check failed: %s", rel.error.c_str());
            return 1;
        }
        if (!rel.hasUpdate)
        {
            Log(L"already up to date (%s)", rel.tag.c_str());
            return 0;
        }
        std::wstring err;
        if (!RunGitHubUpgrade(rel, [](const std::wstring& s) { Log(L"update: %s", s.c_str()); }, err))
        {
            Log(L"update failed: %s", err.c_str());
            return 1;
        }
        return 0;
    }
    if (cmd == L"stage-install") return RunStagedInstall(argc, argv);
    if (cmd == L"stop") return CmdStop();
    if (cmd == L"revert") return CmdRevert();
    if (cmd == L"watchdog" && argc >= 4) return CmdWatchdog(argc, argv);
    Log(L"usage: splitdisplay [--panel NAME] run [--test SECONDS] | stop | revert | install | update | configure | autodetect | autostart on|off|keep");
    return 1;
}

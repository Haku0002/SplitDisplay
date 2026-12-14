// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once
// Declarations shared by the files that implement a split session:
//   main.cpp              entry point: command line, elevation
//   session.cpp           the "run" command, and the state it shares with the compositors
//   composite.cpp         exclusive-mode compositor, helpers common to both compositors
//   composite_window.cpp  window-mode compositor
//   revert.cpp            revert / stop commands, crash and hang dumps, the watchdog process

#include <Windows.h>

#include <atomic>
#include <string>
#include <vector>

#include "panel.h"
#include "protocol.h"
#include "shm.h"
#include "topology.h"

struct PanelSession
{
    PanelConfig cfg;
    PanelTarget target;
    std::vector<RECT> regions; // on the panel
    UINT first = 0;            // index of its first virtual monitor
    int index = 0;             // slot in the session arrays (g_desiredMilliHz, beats, ...)
    int scale = 0;             // scale inherited from the physical panel, percent
    std::vector<int> scales;   // per-region scale actually in effect (persisted on user change)
    int refreshMilliHz = 0;    // milli-Hz for the panel and all of its split monitors (session start)
    std::vector<int> rates;    // rates the panel supports in milli-Hz (offered on the split monitors)
    POINT parkOffset{};        // window mode: the parked panel's position relative to the panel's corner in the split
};

// A panel to give back to the desktop. The adapter LUID changes when the GPU driver is reset or
// updated; the monitor device path does not, so it finds the panel again.
struct PanelKey
{
    LUID adapter;
    UINT32 targetId;
    std::wstring path;
};

enum class Outcome
{
    Stop,           // user asked to stop, test finished, or another panel ended the session
    DisplaysOff,    // Windows powered the virtual monitors off; panel released so it can sleep
    RefreshChanged, // panel rate changed and could not be re-applied in place; restart this panel only
    Lost,           // panel/GPU/driver went away; caller reverts and retries
};

// session.cpp
extern std::atomic_bool g_stop;
extern std::atomic<int> g_desiredMilliHz[SD_MAX_MONITORS]; // refresh rate the panel should run at now
extern std::atomic<int> g_rotations[SD_MAX_MONITORS];      // DISPLAYCONFIG_ROTATION per virtual monitor
void Beat();
bool ShouldExit();
bool Nap(DWORD ms);
BOOL WINAPI OnCtrl(DWORD);
void EnableDebugPrivilege();
std::wstring HeartbeatName(DWORD pid);
std::wstring VirtualName(size_t index);
bool SpecializedDisplaysLicensed();
void ClearRuntime();
std::vector<SplitGroup> RuntimeGroups(); // the running split's panels and their split monitors, from runtime.ini
int CmdRun(DWORD testSeconds);

// composite.cpp
bool DriverAlive(SharedView& shm, ULONGLONG& nextCheck);
void HotkeyThread();
bool AnyVirtualSignal(SdShared* s, const PanelSession& p);
Outcome Composite(SharedView& shm, const PanelSession& p, ULONGLONG deadline);

// composite_window.cpp
Outcome CompositeWindow(SharedView& shm, const PanelSession& p, ULONGLONG deadline);

// revert.cpp
bool TargetActive(LUID luid, UINT32 targetId);
void RevertTargets(const std::vector<PanelKey>& keys);
std::vector<PanelKey> Keys(const std::vector<PanelTarget>& ts);
int CmdRevert();
int CmdStop();
bool WriteDump(HANDLE proc, DWORD pid, const wchar_t* kind, EXCEPTION_POINTERS* ep, wchar_t (&path)[MAX_PATH]);
int CmdWatchdog(int argc, wchar_t** argv);
void SpawnWatchdog(const std::vector<PanelTarget>& ts, DWORD maxSeconds);

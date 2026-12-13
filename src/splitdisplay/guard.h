// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once
// Window-mode desktop guard: the physical panels stay on the desktop, parked in a corner
// behind their compositor windows. The guard keeps the cursor and stray application
// windows off them, and remembers window placements across the short periods where the
// split steps aside for another desktop (lock screen, secure prompts).

#include <Windows.h>

#include <atomic>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

// Finds a parked panel's desktop rect. Resolving the GDI name goes through QueryDisplayConfig,
// which takes about a millisecond, so it is cached and only re-resolved now and then, or when
// it stops matching a monitor (the rect lookup itself is cheap).
struct PanelLocator
{
    LUID adapter{};
    UINT32 targetId = 0;
    std::wstring gdi;
    int uses = 0;

    bool Rect(RECT& out);
};

struct ParkedPanel
{
    PanelLocator where;
    std::wstring homeName; // the panel's first split monitor ("Split N"): stray windows are moved there
    RECT home{};           // its desktop rect (the split monitors can be moved around as a group)
    RECT rect{};           // where the panel is on the desktop now (refreshed by the guard)
};

// Owns two threads. The hook thread installs the low-level mouse hook and does nothing that can
// take time: Windows runs the hook on the thread that installed it, for every mouse event of the
// session, and holds the event back until the hook returns. The sweep thread does the periodic
// work (locating the panels, looking through every top-level window) and hands the hook thread
// the rects it needs under a lock that is only ever held to copy or swap a few rects.
// The hook reaches the guard through a file-static pointer to the one active guard.
class WindowGuard
{
public:
    void Start(std::vector<ParkedPanel> parked);
    void Stop();
    ~WindowGuard() { Stop(); }

private:
    struct CursorRects
    {
        std::vector<RECT> parked; // where the cursor must not be
        std::vector<RECT> open;   // every monitor the cursor may use
    };

    void HookLoop();
    void SweepLoop();
    void RefreshRects(bool homes);
    const ParkedPanel* ParkedAt(POINT pt) const;
    bool KeepOff(POINT pt, POINT& to);
    static LRESULT CALLBACK MouseProc(int code, WPARAM wp, LPARAM lp);
    static BOOL CALLBACK SweepWindow(HWND hwnd, LPARAM self);

    std::thread m_HookThread;
    std::thread m_SweepThread;
    std::atomic_bool m_Quit = false;
    SRWLOCK m_RectsLock = SRWLOCK_INIT;
    CursorRects m_Rects;              // guarded by m_RectsLock: written by the sweep thread, read by the hook thread
    // Sweep thread only:
    std::vector<ParkedPanel> m_Parked;
    std::set<HWND> m_Remaximize;      // restored on a parked panel, to maximize again once moved
    std::map<HWND, int> m_MoveTries;  // windows the guard tried to move off a parked panel
};

// Window placement memory for step-asides: taken before the split monitors are unplugged
// (which piles every window onto the remaining display) and reapplied once they are back.
void SaveWindowLayout();
void RestoreWindowLayout(); // runs the actual moves on its own thread

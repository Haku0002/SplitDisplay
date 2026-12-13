// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once
// Desktop placement of one panel's split monitors: pure geometry, no display access, shared by
// the session and the unit tests. `regions` are the monitors' rectangles on the panel, `now`
// their desktop positions in the same order.

#include <Windows.h>

#include <cstdlib>
#include <vector>

// The monitor of the group sitting on the desktop origin, or -1. Windows treats the display at
// (0,0) as the primary one.
inline int MemberAtOrigin(const std::vector<POINT>& now)
{
    for (size_t i = 0; i < now.size(); i++)
        if (now[i].x == 0 && now[i].y == 0) return (int)i;
    return -1;
}

// Desktop position of the panel's top-left corner, as implied by where its split monitors are.
// The monitor on the origin is the anchor: it is the primary display, and SetDisplayConfig
// rejects an arrangement without a display at (0,0) (ERROR_INVALID_PARAMETER). With the primary
// elsewhere the first monitor anchors the group, so the group can still be moved as a whole.
inline POINT GroupOrigin(const std::vector<RECT>& regions, const std::vector<POINT>& now)
{
    int at = MemberAtOrigin(now);
    size_t anchor = at >= 0 ? (size_t)at : 0;
    return { now[anchor].x - regions[anchor].left, now[anchor].y - regions[anchor].top };
}

// Where monitor `i` belongs for the group to touch exactly as its regions do on the panel.
inline POINT MemberPosition(const std::vector<RECT>& regions, POINT origin, size_t i)
{
    return { origin.x + regions[i].left, origin.y + regions[i].top };
}

inline bool GroupAligned(const std::vector<RECT>& regions, const std::vector<POINT>& now, POINT origin)
{
    for (size_t i = 0; i < regions.size(); i++)
    {
        POINT want = MemberPosition(regions, origin, i);
        if (now[i].x != want.x || now[i].y != want.y) return false;
    }
    return true;
}

inline bool Near(POINT a, POINT b, LONG slack)
{
    return std::abs(a.x - b.x) <= slack && std::abs(a.y - b.y) <= slack;
}

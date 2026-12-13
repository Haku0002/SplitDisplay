// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

// Unit tests for the desktop placement of a panel's split monitors (no display access).
// Run: build\Release\placement_test.exe
#include <cstdio>
#include <vector>

#include "placement.h"

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do                                                                       \
    {                                                                        \
        if (!(cond))                                                         \
        {                                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);      \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static bool Eq(POINT p, LONG x, LONG y)
{
    return p.x == x && p.y == y;
}

// Where every monitor of the group goes after a correction.
static std::vector<POINT> Corrected(const std::vector<RECT>& regions, const std::vector<POINT>& now)
{
    std::vector<POINT> out;
    POINT origin = GroupOrigin(regions, now);
    for (size_t i = 0; i < regions.size(); i++) out.push_back(MemberPosition(regions, origin, i));
    return out;
}

int main()
{
    // A 3840x2160 panel cut into a 2x2 grid of 1920x1080 monitors.
    const std::vector<RECT> grid = { { 0, 0, 1920, 1080 }, { 1920, 0, 3840, 1080 }, { 0, 1080, 1920, 2160 }, { 1920, 1080, 3840, 2160 } };

    // As arranged at session start: the first monitor is at the origin, nothing to correct.
    {
        std::vector<POINT> now = { { 0, 0 }, { 1920, 0 }, { 0, 1080 }, { 1920, 1080 } };
        CHECK(MemberAtOrigin(now) == 0);
        CHECK(Eq(GroupOrigin(grid, now), 0, 0));
        CHECK(GroupAligned(grid, now, GroupOrigin(grid, now)));
    }

    // The bottom-left monitor was made the primary display in Windows Settings (issue #2): Windows
    // moved the desktop so that it sits at the origin, and nudged the others by a pixel. The
    // correction must keep the primary at the origin; anchoring at the first monitor moved it to
    // (1,0), and Windows rejects a desktop without a display at the origin.
    {
        std::vector<POINT> now = { { 1, -1080 }, { 1921, -1079 }, { 0, 0 }, { 1921, 1 } };
        CHECK(MemberAtOrigin(now) == 2);
        POINT origin = GroupOrigin(grid, now);
        CHECK(Eq(origin, 0, -1080));
        CHECK(!GroupAligned(grid, now, origin));
        auto fixed = Corrected(grid, now);
        CHECK(Eq(fixed[0], 0, -1080) && Eq(fixed[1], 1920, -1080) && Eq(fixed[2], 0, 0) && Eq(fixed[3], 1920, 0));
        CHECK(MemberAtOrigin(fixed) == 2);
        CHECK(GroupAligned(grid, fixed, GroupOrigin(grid, fixed)));

        // The panel was parked at (3840,2160) while the group's corner was at (0,0); Windows left
        // it at (3841,1081). It still counts as parked, and the correction puts it back exactly.
        POINT parkOffset{ 3840, 2160 };
        POINT park{ origin.x + parkOffset.x, origin.y + parkOffset.y };
        CHECK(Eq(park, 3840, 1080));
        CHECK(Near({ 3841, 1081 }, park, 4));
        CHECK(!Near({ 3840, 0 }, park, 4)); // moved next to the split monitors: not parked any more
    }

    // The primary display was moved to a display outside the group: the whole group shifted, with
    // no member at the origin. A plain translation is not drift.
    {
        std::vector<POINT> now = { { 2560, -300 }, { 4480, -300 }, { 2560, 780 }, { 4480, 780 } };
        CHECK(MemberAtOrigin(now) == -1);
        CHECK(Eq(GroupOrigin(grid, now), 2560, -300));
        CHECK(GroupAligned(grid, now, GroupOrigin(grid, now)));
    }

    // Drift with the primary elsewhere: the first monitor anchors the group.
    {
        std::vector<POINT> now = { { 2560, 0 }, { 4500, 0 }, { 2560, 1080 }, { 4480, 1100 } };
        CHECK(!GroupAligned(grid, now, GroupOrigin(grid, now)));
        auto fixed = Corrected(grid, now);
        CHECK(Eq(fixed[0], 2560, 0) && Eq(fixed[1], 4480, 0) && Eq(fixed[2], 2560, 1080) && Eq(fixed[3], 4480, 1080));
    }

    // A group whose regions do not start at the panel's corner in list order still resolves the
    // panel corner from whichever member is the anchor.
    {
        const std::vector<RECT> halves = { { 0, 0, 2560, 1440 }, { 0, 1440, 2560, 2880 } };
        std::vector<POINT> now = { { 0, -1440 }, { 0, 0 } }; // the bottom half is the primary display
        CHECK(MemberAtOrigin(now) == 1);
        CHECK(Eq(GroupOrigin(halves, now), 0, -1440));
        CHECK(GroupAligned(halves, now, GroupOrigin(halves, now)));
    }

    std::printf(g_failures ? "%d FAILED\n" : "all placement tests passed\n", g_failures);
    return g_failures ? 1 : 0;
}

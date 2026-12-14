// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#include "card_flow.h"
#include "cursor_rate.h"
#include "log.h"
#include "panel_edit.h"
#include "window_fit.h"
#include "window_stats.h"

#include <cstdarg>
#include <cstdio>
#include <memory>
#include <type_traits>

static int failures = 0;
#define CHECK(test) do { if (!(test)) { std::printf("FAIL line %d: %s\n", __LINE__, #test); ++failures; } } while (0)

static std::wstring output;

void Log(const wchar_t* fmt, ...)
{
    wchar_t line[2048];
    va_list args;
    va_start(args, fmt);
    vswprintf_s(line, fmt, args);
    va_end(args);
    output += line;
    output += L'\n';
}

static void TestRates()
{
    CHECK(ParseCursorRate(L"auto") == kAutoCursorRate);
    CHECK(ParseCursorRate(L"") == kAutoCursorRate);
    CHECK(ParseCursorRate(L"500x") == kAutoCursorRate);
    CHECK(ParseCursorRate(L"-1") == kAutoCursorRate);
    CHECK(ParseCursorRate(L" 360 ") == 360);
    CHECK(ParseCursorRate(L"0") == 0);
    CHECK(ParseCursorRate(L"999999999999") == 100000);

    ULONGLONG now = 0;
    auto feed = [&](CursorPacer& pace, int count, double cost) {
        for (int i = 0; i < count; ++i) pace.Observe(now += 9, cost);
    };
    for (int rate : { 0, 120, 250, 360, 500, 1000 })
    {
        CursorPacer fixed(rate, 3840, 2160, 60000);
        feed(fixed, 400, 3.5);
        fixed.Refresh(165000);
        CHECK(fixed.Rate() == rate && !fixed.Automatic());
        CHECK(fixed.Hold(true, true, 1, 1, 10000000) == 0);
        CHECK(fixed.Hold(false, false, 1, 1, 10000000) == 0);
        CHECK(fixed.Hold(false, true, 1, 1, 10000000) == (rate ? (10000000 + rate - 1) / rate : 0));
    }

    CursorPacer tv(kAutoCursorRate, 3840, 2160, 59940);
    CHECK(tv.Automatic() && tv.Rate() == 250);
    CHECK(tv.Hold(false, true, 0, 1, 10000000) == 0);
    CHECK(tv.Hold(false, true, 20, 21, 10000000) == 39999);
    CHECK(tv.Hold(false, true, 20, 40020, 10000000) == 0);
    feed(tv, 60, 3.0);
    now += 1000;
    feed(tv, 95, 3.0);
    CHECK(tv.Rate() == 250);
    feed(tv, 1, 3.0);
    CHECK(tv.Rate() == 120);
    CHECK(tv.Hold(true, true, 1, 2, 10000000) == 0);
    feed(tv, 480, 0.8);
    CHECK(tv.Rate() == 120);
    feed(tv, 383, 0.2);
    CHECK(tv.Rate() == 120);
    feed(tv, 1, 0.2);
    CHECK(tv.Rate() == 250);
    feed(tv, 480, 0.1);
    CHECK(tv.Rate() == 250);
    tv.Refresh(144000);
    CHECK(tv.Rate() == 500);
    feed(tv, 480, 3.0);
    CHECK(tv.Rate() == 250);
    tv.Refresh(144000);
    CHECK(tv.Rate() == 250);

    CursorPacer desk(kAutoCursorRate, 1920, 1080, 60000);
    CHECK(desk.Rate() == 500);
    feed(desk, 96, 0.7);
    CHECK(desk.Rate() == 250);
    feed(desk, 96, 1.5);
    CHECK(desk.Rate() == 120);
    feed(desk, 768, 0.1);
    CHECK(desk.Rate() == 500);
}

static void TestCounters()
{
    auto shm = std::make_unique<SdShared>();
    std::vector<FrameSource> src(2);
    src[0].index = 2;
    src[1].index = 3;
    shm->driverEpoch = 0x80000101u;
    shm->mon[2].handleGeneration = 4;
    static_assert(std::is_unsigned_v<decltype(FrameRingKey(shm.get(), 2))>);
    CHECK(FrameRingKey(shm.get(), 2) == 0x8000010100000004ull);
    src[0].seenKey = FrameRingKey(shm.get(), 2);
    CHECK(!src[0].Attached());
    shm->mon[2].frameSeq = 100;
    shm->mon[3].frameSeq = 60;

    WindowStats stats;
    stats.Start(nullptr, shm.get(), src, 500);
    stats.copies = { 1, 2, 0, 2, 1024 };
    stats.Submitted(true, 1.0);
    stats.Submitted(false, 3.0);
    stats.Waited(2.0);
    shm->mon[2].frameSeq = 320;
    shm->mon[3].frameSeq = 2;
    stats.ReportIfDue(5, 250, shm.get(), src, nullptr, 10499);
    CHECK(output.empty());
    stats.ReportIfDue(5, 250, shm.get(), src, nullptr, 11500);
    CHECK(output.find(L"3=20.0 4=0.0") != std::wstring::npos);
    CHECK(output.find(L"content=1 cursor-only=1 cursor cap=250 grouped=1") != std::wstring::npos);
    CHECK(output.find(L"whole=1 partial rects=2 blits=0 pixels=1024") != std::wstring::npos);
    CHECK(output.find(L"1.000/3.000/3.000") != std::wstring::npos);
    CHECK(output.find(L"GPU draw samples n/a") != std::wstring::npos);
    CHECK(output.find(L"fence waits 2.000") != std::wstring::npos);
    output.clear();
    stats.ReportIfDue(5, 120, shm.get(), src, nullptr, 21500);
    CHECK(output.find(L"content=0 cursor-only=0") != std::wstring::npos);
    CHECK(output.find(L"grouped=0 canvas copies=0") != std::wstring::npos);
    CHECK(output.find(L"fence waits n/a") != std::wstring::npos);
}

// The settings window: the smallest layout is a 240x300 client area at 96 DPI.
static void TestFit()
{
    // Issue #3: a primary display 640 pixels wide. The layout rearranges, so nothing is drawn smaller.
    CHECK(FitLayoutDpi(96, 240, 300, 624, 1361) == 96);
    CHECK(FitLayoutDpi(144, 240, 300, 624, 1361) == 144); // the same display at 150 %: 360 of 624 pixels
    CHECK(FitLayoutDpi(120, 240, 300, 302, 1361) == 120); // a region 320 wide at 125 %: 300 of 302 pixels
    CHECK(FitLayoutDpi(144, 240, 300, 298, 1361) == 119); // the same at 150 %: no room for 360
    CHECK(FitLayoutDpi(96, 240, 300, 304, 233) == 74);    // a strip 320 high with a taskbar: the height is short
    CHECK(FitLayoutDpi(96, 240, 300, 100, 100) == kMinLayoutDpi);
    for (int dpi : { 96, 120, 144, 192 })
        for (int avail = 150; avail <= 1000; ++avail)
        {
            int fit = FitLayoutDpi(dpi, 240, 300, avail, avail);
            CHECK(fit <= dpi && MulDiv(240, fit, 96) <= avail && MulDiv(300, fit, 96) <= avail);
        }

    CHECK(KeepInside(500, 300, 0, 640) == 340);
    CHECK(KeepInside(-50, 300, 0, 640) == 0);
    CHECK(KeepInside(200, 300, 0, 640) == 200);
    CHECK(KeepInside(100, 800, 0, 640) == 0);
}

// The cards of the Displays tab: preferred 380, 256 and 188 wide, 12 apart.
static void TestFlow()
{
    const std::vector<FlowCard> cards{ { 380, 200, 640, 2 }, { 256, 200, 560, 2 }, { 188, 188, 1600, 1 } };
    auto rows = [&](int width) {
        auto s = FlowCards(cards, width, 12);
        return std::vector<int>{ s[0].row, s[1].row, s[2].row };
    };
    auto fills = [&](int width) {
        // Each row starts at the left, keeps the gap, and ends inside the strip; no card under its least width.
        auto s = FlowCards(cards, width, 12);
        for (size_t i = 0; i < s.size(); ++i)
        {
            bool first = i == 0 || s[i].row != s[i - 1].row;
            if (first ? s[i].x != 0 : s[i].x != s[i - 1].x + s[i - 1].w + 12) return false;
            if (s[i].w < cards[i].min || s[i].w > cards[i].max) return false;
            if (s[i].x + s[i].w > width && !(first && s[i].w == cards[i].min)) return false;
        }
        return true;
    };
    // The strip is the client width less the margins (16 each side, 8 under 480) and less a scroll bar.
    // A window 900 pixels wide at 100 % has 852: all three side by side.
    CHECK(rows(852) == (std::vector<int>{ 0, 0, 0 }));
    // Spare width is shared 2 : 2 : 1.
    auto wide = FlowCards(cards, 1000, 12);
    CHECK(wide[0].w == 440 && wide[1].w == 316 && wide[2].w == 218);
    CHECK(wide[1].x == 452 && wide[2].x == 780);
    // A display 640 wide (592): the map on top, the preview and its tools under it.
    CHECK(rows(592) == (std::vector<int>{ 0, 1, 1 }));
    CHECK(FlowCards(cards, 592, 12)[0].w == 592);
    // The preview and its tools share a row down to 256 + 12 + 188. A window 480 wide has 448, one 320 wide
    // has 288: one column.
    CHECK(rows(456) == (std::vector<int>{ 0, 1, 1 }));
    CHECK(rows(455) == (std::vector<int>{ 0, 1, 2 }));
    CHECK(rows(448) == (std::vector<int>{ 0, 1, 2 }));
    CHECK(rows(288) == (std::vector<int>{ 0, 1, 2 }));
    auto narrow = FlowCards(cards, 288, 12);
    CHECK(narrow[0].w == 288 && narrow[1].w == 288 && narrow[2].w == 288);
    // The narrowest window, with a scroll bar: 207.
    auto least = FlowCards(cards, 207, 12);
    CHECK(least[0].w == 207 && least[1].w == 207 && least[2].w == 207);
    // Narrower than a card can be: it keeps its least width and sticks out.
    CHECK(FlowCards(cards, 150, 12)[0].w == 200 && FlowCards(cards, 150, 12)[2].w == 188);
    // A window 900 pixels wide at 125 % has 673: the third card is alone in its row and takes all of it.
    auto third = FlowCards(cards, 673, 12);
    CHECK(third[2].row == 1 && third[2].x == 0 && third[2].w == 673);
    CHECK(third[0].w + 12 + third[1].w <= 673 && third[0].w + 12 + third[1].w >= 672);
    // Very wide: the cards stop growing at their maximum.
    auto huge = FlowCards(cards, 4000, 12);
    CHECK(huge[0].w == 640 && huge[1].w == 560 && huge[2].w == 1600);
    for (int width = 200; width <= 2000; ++width) CHECK(fills(width));
    CHECK(FlowCards({}, 500, 12).empty());
}

// One Apply for the drafts of all displays. Two displays of the same model, told apart by their device path.
static void TestPanelEdits()
{
    auto panel = [](const wchar_t* id, const wchar_t* layout, int refresh, int primary, std::vector<int> scales = {}) {
        PanelConfig c;
        c.id = id;
        c.name = L"Sculptor";
        c.layout = layout;
        c.refreshMilliHz = refresh;
        c.primary = primary;
        c.scales = std::move(scales);
        return c;
    };
    auto same = [](const PanelConfig& a, const PanelConfig& b) {
        return a.id == b.id && a.name == b.name && a.layout == b.layout && a.refreshMilliHz == b.refreshMilliHz && a.primary == b.primary &&
               a.scales == b.scales;
    };
    auto edit = [](int index, bool split, const wchar_t* layout, int regions, int refresh, int primary, bool chosen = false) {
        PanelEdit e;
        e.index = index;
        e.split = split;
        e.layout = layout;
        e.regions = regions;
        e.refreshMilliHz = refresh;
        e.primary = primary;
        e.primaryChosen = chosen;
        return e;
    };
    const std::vector<PanelConfig> two{ panel(L"A", L"C(1280:L,1280:L)", 120000, 0, { 100, 125 }), panel(L"B", L"C(640:L,1920:L)", 75000, 2, { 150, 100 }) };

    // No drafts: nothing changes.
    auto out = ApplyPanelEdits(two, {});
    CHECK(out.size() == 2 && same(out[0], two[0]) && same(out[1], two[1]));

    // The owner's case: the last cut of the first display is undone. It leaves the list; the second
    // display, same name, keeps its layout, refresh rate, main display and scales.
    out = ApplyPanelEdits(two, { edit(0, false, L"L", 1, 120000, 0) });
    CHECK(out.size() == 1 && same(out[0], two[1]));
    // The same for the second display.
    out = ApplyPanelEdits(two, { edit(1, false, L"L", 1, 75000, 0) });
    CHECK(out.size() == 1 && same(out[0], two[0]));
    // Both: the list is empty.
    CHECK(ApplyPanelEdits(two, { edit(0, false, L"L", 1, 0, 0), edit(1, false, L"L", 1, 0, 0) }).empty());

    // Refresh rates of both displays in one Apply; layouts, main display and scales stay.
    out = ApplyPanelEdits(two, { edit(1, true, L"C(640:L,1920:L)", 2, 60000, 2), edit(0, true, L"C(1280:L,1280:L)", 2, 144000, 0) });
    CHECK(out.size() == 2 && out[0].id == L"A" && out[1].id == L"B");
    CHECK(out[0].refreshMilliHz == 144000 && out[1].refreshMilliHz == 60000);
    CHECK(out[0].layout == two[0].layout && out[1].layout == two[1].layout && out[1].primary == 2);
    CHECK(out[0].scales == two[0].scales && out[1].scales == two[1].scales);

    // A main display chosen on the first display takes the role from the second, which has no draft.
    out = ApplyPanelEdits(two, { edit(0, true, L"C(1280:L,1280:L)", 2, 120000, 1, true) });
    CHECK(out.size() == 2 && out[0].primary == 1 && out[1].primary == 0);
    CHECK(out[1].layout == two[1].layout && out[1].refreshMilliHz == 75000);
    // A draft that only carries the main display config.ini already had does not take it from anyone.
    out = ApplyPanelEdits(two, { edit(0, true, L"R(720:L,720:L)", 2, 120000, 0) });
    CHECK(out[0].layout == L"R(720:L,720:L)" && out[0].primary == 0 && out[1].primary == 2);
    // "Chosen by Windows" picked on the display that had the role: nobody has it.
    out = ApplyPanelEdits(two, { edit(1, true, L"C(640:L,1920:L)", 2, 75000, 0, true) });
    CHECK(out[0].primary == 0 && out[1].primary == 0);

    // A layout with fewer split monitors than the main display's number: Windows chooses again.
    out = ApplyPanelEdits({ panel(L"B", L"C(640:L,640:L,1280:L)", 0, 3) }, { edit(0, true, L"C(1280:L,1280:L)", 2, 0, 3) });
    CHECK(out.size() == 1 && out[0].primary == 0 && out[0].layout == L"C(1280:L,1280:L)");

    // A display that joins the list goes to its end with the entry made for it.
    PanelEdit join = edit(-1, true, L"R(720:L,720:L)", 2, 100000, 2, true);
    join.fresh = panel(L"C", L"", 0, 0);
    out = ApplyPanelEdits(two, { join });
    CHECK(out.size() == 3 && same(out[0], two[0]) && out[1].primary == 0 && out[2].id == L"C");
    CHECK(out[2].layout == L"R(720:L,720:L)" && out[2].refreshMilliHz == 100000 && out[2].primary == 2 && out[2].scales.empty());
    // One that is not in the list and is not to be split stays out.
    PanelEdit stay = edit(-1, false, L"L", 1, 0, 0);
    stay.fresh = panel(L"C", L"", 0, 0);
    out = ApplyPanelEdits(two, { stay });
    CHECK(out.size() == 2 && same(out[0], two[0]) && same(out[1], two[1]));
    // One leaves and one joins in the same Apply.
    out = ApplyPanelEdits(two, { edit(0, false, L"L", 1, 0, 0), join });
    CHECK(out.size() == 2 && out[0].id == L"B" && out[0].primary == 0 && out[1].id == L"C" && out[1].primary == 2);
}

int main()
{
    TestPanelEdits();
    TestRates();
    TestCounters();
    TestFit();
    TestFlow();
    if (!failures) std::printf("window tests passed\n");
    return failures ? 1 : 0;
}

// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#include "cursor_rate.h"
#include "log.h"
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

int main()
{
    TestRates();
    TestCounters();
    if (!failures) std::printf("window tests passed\n");
    return failures ? 1 : 0;
}

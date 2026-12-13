// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#include "window_stats.h"

#include <algorithm>
#include <string>

#include "log.h"
#include "ring.h"

void GpuSample::Init(ID3D11Device* device)
{
    D3D11_QUERY_DESC d{ D3D11_QUERY_TIMESTAMP, 0 };
    if (FAILED(device->CreateQuery(&d, m_Start.put())) || FAILED(device->CreateQuery(&d, m_End.put()))) return;
    d.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    device->CreateQuery(&d, m_Clock.put());
}

bool GpuSample::Begin(ID3D11DeviceContext* ctx, ULONGLONG now)
{
    if (!m_Clock || m_Pending || now < m_Next) return false;
    m_Next = now + 50;
    ctx->Begin(m_Clock.get());
    ctx->End(m_Start.get());
    return true;
}

void GpuSample::End(ID3D11DeviceContext* ctx)
{
    ctx->End(m_End.get());
    ctx->End(m_Clock.get());
    m_Pending = true;
}

bool GpuSample::Read(ID3D11DeviceContext* ctx, double& ms)
{
    if (!m_Pending) return false;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock{};
    UINT64 start = 0, end = 0;
    auto poll = [&](ID3D11Query* q, auto& out) {
        HRESULT hr = ctx->GetData(q, &out, sizeof(out), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (FAILED(hr)) m_Pending = false;
        return hr == S_OK;
    };
    if (!poll(m_Clock.get(), clock) || !poll(m_Start.get(), start) || !poll(m_End.get(), end)) return false;
    m_Pending = false;
    if (clock.Disjoint || !clock.Frequency || end < start) return false;
    ms = double(end - start) * 1000.0 / clock.Frequency;
    return true;
}

void WindowStats::Start(ID3D11Device* device, SdShared* shm, const std::vector<FrameSource>& src, ULONGLONG now)
{
    if (device) m_Timer.Init(device);
    m_Start = now;
    for (auto& f : src) m_Sequences[f.index] = SdReadI64(&shm->mon[f.index].frameSeq);
}

void WindowStats::BeginDraw(ID3D11DeviceContext* ctx, ULONGLONG now)
{
    m_Timing = m_Timer.Begin(ctx, now);
}

void WindowStats::EndDraw(ID3D11DeviceContext* ctx)
{
    if (m_Timing) m_Timer.End(ctx);
}

void WindowStats::Submitted(bool content, double ms)
{
    m_Submit.push_back(ms);
    if (content) ++m_Content;
    if (copies.regions - m_PreviousRegions > 1) ++m_Grouped;
    m_PreviousRegions = copies.regions;
}

static std::wstring Summarize(std::vector<double>& samples)
{
    if (samples.empty()) return L"n/a";
    std::sort(samples.begin(), samples.end());
    size_t n = samples.size();
    wchar_t result[120];
    swprintf_s(result, L"%.3f/%.3f/%.3f (n=%zu)", samples[(n - 1) / 2], samples[(95 * n - 1) / 100],
        samples[(99 * n - 1) / 100], n);
    samples.clear();
    return result;
}

void WindowStats::ReportIfDue(UINT panel, int cursorRate, SdShared* shm, const std::vector<FrameSource>& src,
    ID3D11DeviceContext* ctx, ULONGLONG now)
{
    double ms;
    if (m_Timer.Read(ctx, ms)) m_Gpu.push_back(ms);
    if (now - m_Start < 10000) return;
    double seconds = (now - m_Start) / 1000.0;
    LONG64 busiest = 0;
    wchar_t rates[512]{}, hist[192]{};
    for (auto& f : src)
    {
        LONG64 seq = SdReadI64(&shm->mon[f.index].frameSeq);
        LONG64& last = m_Sequences[f.index];
        LONG64 delta = std::max<LONG64>(0, seq - last);
        last = seq;
        busiest = std::max(busiest, delta);
        swprintf_s(rates + wcslen(rates), std::size(rates) - wcslen(rates), L" %d=%.1f", f.index + 1, delta / seconds);
    }
    for (auto count : arrivalAt)
        swprintf_s(hist + wcslen(hist), std::size(hist) - wcslen(hist), L" %llu", count);

    const size_t presents = m_Submit.size();
    Log(L"panel %u: %.2fs, busiest split monitor %.1f frames/s, %.1f presents/s, split fps:%s, content=%llu cursor-only=%llu "
        L"cursor cap=%d grouped=%llu canvas copies=%zu; ring to canvas: whole=%llu partial rects=%llu blits=%llu pixels=%llu",
        panel, seconds, busiest / seconds, presents / seconds, rates, m_Content, presents - m_Content, cursorRate, m_Grouped,
        presents, copies.wholeRegions, copies.partialRects, copies.blits, copies.pixels);
    Log(L"panel %u: p50/p95/p99 ms: CPU submit+Present %s, GPU draw samples %s, fence waits %s; "
        L"presents at scanout 0-10%%..90-100%%,vblank:%s",
        panel, Summarize(m_Submit).c_str(), Summarize(m_Gpu).c_str(), Summarize(m_Wait).c_str(), hist);
    copies = {};
    m_Content = m_Grouped = m_PreviousRegions = 0;
    std::fill(std::begin(arrivalAt), std::end(arrivalAt), 0);
    m_Start = now;
}

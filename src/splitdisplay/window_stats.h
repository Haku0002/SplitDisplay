// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once

#include "frames.h"

// One outstanding sample per panel. Never stall or flush the compositor for a reading.
class GpuSample
{
public:
    void Init(ID3D11Device* device);
    bool Begin(ID3D11DeviceContext* ctx, ULONGLONG now);
    void End(ID3D11DeviceContext* ctx);
    bool Read(ID3D11DeviceContext* ctx, double& ms);

private:
    winrt::com_ptr<ID3D11Query> m_Clock, m_Start, m_End;
    ULONGLONG m_Next = 0;
    bool m_Pending = false;
};

class WindowStats
{
public:
    FrameCopies copies;
    UINT64 arrivalAt[11]{}; // 10% steps plus vblank

    void Start(ID3D11Device* device, SdShared* shm, const std::vector<FrameSource>& src, ULONGLONG now);
    void BeginDraw(ID3D11DeviceContext* ctx, ULONGLONG now);
    void EndDraw(ID3D11DeviceContext* ctx);
    void Submitted(bool content, double ms);
    void Waited(double ms) { m_Wait.push_back(ms); }
    void ReportIfDue(UINT panel, int cursorRate, SdShared* shm, const std::vector<FrameSource>& src,
        ID3D11DeviceContext* ctx, ULONGLONG now);

private:
    GpuSample m_Timer;
    bool m_Timing = false;
    ULONGLONG m_Start = 0;
    UINT64 m_Content = 0, m_Grouped = 0, m_PreviousRegions = 0;
    LONG64 m_Sequences[SD_MAX_MONITORS]{};
    std::vector<double> m_Submit, m_Gpu, m_Wait;
};

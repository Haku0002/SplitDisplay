// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <string>

inline constexpr int kAutoCursorRate = -1;

inline int ParseCursorRate(const std::wstring& value)
{
    wchar_t* end = nullptr;
    long rate = std::wcstol(value.c_str(), &end, 10);
    if (end == value.c_str() || rate < 0) return kAutoCursorRate;
    while (std::iswspace(*end)) ++end;
    return *end ? kAutoCursorRate : static_cast<int>(std::min(100000L, rate));
}

class CursorPacer
{
public:
    CursorPacer(int setting, unsigned width, unsigned height, int milliHz)
        : m_Auto(setting == kAutoCursorRate), m_Large(uint64_t(width) * height >= 2ull * 1920 * 1080),
          m_Rate(setting)
    {
        Refresh(milliHz);
    }

    void Refresh(int milliHz)
    {
        if (!m_Auto) return;
        bool fast = milliHz > 120000;
        int ceiling = m_Large && !fast ? 250 : 500;
        int floor = fast ? 250 : 120;
        if (ceiling == m_Ceiling && floor == m_Floor) return;
        m_Ceiling = ceiling;
        m_Floor = floor;
        m_Rate = ceiling;
        Reset();
    }

    int Rate() const { return m_Rate; }
    bool Automatic() const { return m_Auto; }

    int64_t Hold(bool content, bool cursorDirty, int64_t last, int64_t now, int64_t frequency) const
    {
        if (content || !cursorDirty || !last || !m_Rate) return 0;
        return std::max<int64_t>(0, last + (frequency + m_Rate - 1) / m_Rate - now);
    }

    // Wall time for submission plus any fence wait. Ignore pauses between moves.
    // Step down above 25% of the cursor interval; only step up below 15% at the next rate.
    void Observe(uint64_t nowMs, double serviceMs)
    {
        if (!m_Auto) return;
        if (nowMs - m_LastMs > 150) Reset();
        m_LastMs = nowMs;
        m_TotalMs += std::clamp(serviceMs, 0.0, 10.0);
        if (++m_Samples < 48) return;
        const double mean = m_TotalMs / m_Samples;
        m_TotalMs = 0;
        m_Samples = 0;
        const int higher = m_Rate == 120 ? 250 : 500;
        if (m_Rate > m_Floor && mean * m_Rate > 250)
        {
            m_Light = 0;
            if (++m_Heavy >= 2)
            {
                m_Rate = m_Rate == 500 ? 250 : 120;
                Reset();
            }
        }
        else if (higher <= m_Ceiling && higher > m_Rate && mean * higher < 150)
        {
            m_Heavy = 0;
            if (++m_Light >= 8)
            {
                m_Rate = higher;
                Reset();
            }
        }
        else m_Heavy = m_Light = 0;
    }

private:
    void Reset()
    {
        m_Samples = m_Heavy = m_Light = 0;
        m_TotalMs = 0;
    }

    bool m_Auto, m_Large;
    int m_Rate, m_Ceiling = 0, m_Floor = 0;
    uint64_t m_LastMs = 0;
    int m_Samples = 0, m_Heavy = 0, m_Light = 0;
    double m_TotalMs = 0;
};

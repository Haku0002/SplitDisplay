// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once

#include <algorithm>

// The settings window rearranges itself for the width it has (card_flow.h) and scrolls when it is short, so
// it is laid out at the DPI of its monitor, with text at the size the user chose. There is still a smallest
// client area the layout is made for. On a display that cannot hold even that, the layout DPI goes below
// the monitor's, which draws everything smaller, until it fits.

// Half size. Smaller text cannot be read, so below this the window hangs over the edge of the display.
constexpr int kMinLayoutDpi = 48;

// The DPI to lay out at, so that a client area of minW x minH (at 96 DPI) fits availW x availH pixels.
inline int FitLayoutDpi(int monitorDpi, int minW, int minH, int availW, int availH)
{
    int fit = std::min(availW * 96 / minW, availH * 96 / minH);
    return std::min(monitorDpi, std::max(kMinLayoutDpi, fit));
}

// Where something `size` long goes to stay inside [lo, hi). Its start wins when it is longer than that.
inline int KeepInside(int pos, int size, int lo, int hi)
{
    return std::max(lo, std::min(pos, hi - size));
}

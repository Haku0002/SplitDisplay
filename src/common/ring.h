// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Haku0002
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
// associated documentation files (the "Software"), to deal in the Software without restriction,
// including without limitation the rights to use, copy, modify, merge, publish, distribute,
// sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all copies or
// substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
// NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
// NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
//
// This header belongs to the contract between the application (GPL) and the driver (MS-PL); MIT
// lets both include it.

#pragma once
// Pure slot-selection logic of the frame ring in protocol.h, shared by the driver
// (producer) and the unit tests. The compositor side lives in FrameSource.
//
// Invariants: latest is the newest complete buffer (or -1), reader is the buffer the
// consumer is copying out of (or -1). The producer must never write either of them:
// overwriting latest would tear the frame the consumer is about to take, overwriting
// reader would tear the copy in flight. With SD_BUFFERS >= 3 one slot always remains.

#include "protocol.h"
#include <vector>

// The producer copies from the newest surface. Repeating the same pending
// rectangle would count its area twice and can turn a partial copy into a full one.
inline void SdAccumulateDirty(std::vector<RECT>& pending, bool& full, const std::vector<RECT>& changes)
{
    if (full) return;
    if (changes.size() == 1 && !pending.empty())
    {
        const RECT& a = pending.back();
        const RECT& b = changes.front();
        if (a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom) return;
    }
    if (pending.size() + changes.size() > 256) full = true;
    else pending.insert(pending.end(), changes.begin(), changes.end());
}

// Returns the slot the producer may write next, or -1 if the inputs are out of range
// (shared memory is writable by other processes; never trust it blindly).
inline int SdPickWriteSlot(long latest, long reader)
{
    if (latest < -1 || latest >= SD_BUFFERS || reader < -1 || reader >= SD_BUFFERS) return -1;
    for (int w = 0; w < SD_BUFFERS; w++)
        if (w != latest && w != reader) return w;
    return -1; // unreachable for SD_BUFFERS >= 3 with in-range inputs
}

// Reads a 64-bit shared field atomically. A plain volatile read of a LONG64 is only
// de-facto atomic on x64; this is correct by construction on every platform.
inline long long SdReadI64(volatile long long* p)
{
    return InterlockedCompareExchange64(p, 0, 0);
}

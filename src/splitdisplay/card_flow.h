// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once

#include <algorithm>
#include <vector>

// The settings window shows each tab as cards. They stand side by side while the window is wide enough
// and move to further rows when it is not, so a narrow display gets a single column.

struct FlowCard
{
    int pref; // the width it is designed for
    int min;  // the narrowest it can be laid out
    int max;  // the widest it grows to
    int grow; // its share of the spare width in its row
};

struct FlowSlot
{
    int row, x, w;
};

// Places cards in reading order in a strip `width` wide, with `gap` between neighbours. A card goes to the
// next row when its preferred width does not fit behind the cards already in the row. Spare width in a row
// goes to its cards by their shares, up to each card's maximum. A card that is alone in its row and wider
// than the strip is narrowed to the strip, but not below its minimum.
inline std::vector<FlowSlot> FlowCards(const std::vector<FlowCard>& cards, int width, int gap)
{
    std::vector<FlowSlot> out(cards.size());
    int row = 0;
    for (size_t first = 0; first < cards.size(); ++row)
    {
        size_t end = first + 1;
        int used = cards[first].pref;
        while (end < cards.size() && used + gap + cards[end].pref <= width) used += gap + cards[end++].pref;

        for (size_t i = first; i < end; ++i) out[i].w = cards[i].pref;
        if (used > width) out[first].w = std::max(cards[first].min, width);
        for (int spare = width - used; spare > 0;)
        {
            int shares = 0, given = 0;
            for (size_t i = first; i < end; ++i)
                if (out[i].w < cards[i].max) shares += cards[i].grow;
            if (!shares) break;
            for (size_t i = first; i < end; ++i)
            {
                int add = std::min(cards[i].max - out[i].w, spare * cards[i].grow / shares);
                if (add <= 0) continue;
                out[i].w += add;
                given += add;
            }
            if (!given) break; // less than a pixel per card is left
            spare -= given;
        }

        int x = 0;
        for (size_t i = first; i < end; ++i)
        {
            out[i].row = row;
            out[i].x = x;
            x += out[i].w + gap;
        }
        first = end;
    }
    return out;
}

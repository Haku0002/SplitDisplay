// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once

#include <string>
#include <vector>

#include "panel.h"

// The settings window keeps what the user changes on the Displays tab as a draft for each display and
// writes all of them with one Apply. This is the step from the split list in config.ini and the drafts to
// the new split list.

// What one display is to be after Apply.
struct PanelEdit
{
    int index = -1;       // the display's place in the split list; -1: it is not in the list
    PanelConfig fresh;    // its entry (id and name) when it joins the list
    bool split = false;   // to be split: stays in the list or joins it; false: leaves it or stays out
    std::wstring layout;  // SerializeLayout() text
    int regions = 0;      // split monitors that layout makes
    int refreshMilliHz = 0;
    int primary = 0;            // 1-based region that is the main display; 0: Windows chooses
    bool primaryChosen = false; // the user picked `primary` in this draft
};

// The split list after the edits. Displays without an edit keep their entry as it is, and so does every
// setting of an edited display that an edit does not carry (the scales). A main display chosen in a draft
// takes that role from every other display: a desktop has one primary display.
inline std::vector<PanelConfig> ApplyPanelEdits(const std::vector<PanelConfig>& panels, const std::vector<PanelEdit>& edits)
{
    auto write = [](PanelConfig& c, const PanelEdit& e) {
        c.layout = e.layout;
        c.refreshMilliHz = e.refreshMilliHz;
        c.primary = e.primary >= 1 && e.primary <= e.regions ? e.primary : 0;
    };
    std::vector<PanelConfig> out;
    int chosen = -1; // index in `out` of the display whose main display the user picked
    for (int i = 0; i < (int)panels.size(); ++i)
    {
        const PanelEdit* edit = nullptr;
        for (auto& e : edits)
            if (e.index == i) edit = &e;
        if (edit && !edit->split) continue;
        out.push_back(panels[i]);
        if (!edit) continue;
        write(out.back(), *edit);
        if (edit->primaryChosen && out.back().primary) chosen = (int)out.size() - 1;
    }
    for (auto& e : edits)
    {
        if (e.index >= 0 || !e.split) continue;
        out.push_back(e.fresh);
        write(out.back(), e);
        if (e.primaryChosen && out.back().primary) chosen = (int)out.size() - 1;
    }
    if (chosen >= 0)
        for (int i = 0; i < (int)out.size(); ++i)
            if (i != chosen) out[i].primary = 0;
    return out;
}

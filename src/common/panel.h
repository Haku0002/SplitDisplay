// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once
#include <Windows.h>
#include <optional>
#include <objbase.h>
#include <string>
#include <vector>

// %ProgramData%\SplitDisplay\config.ini
std::wstring LoadConfigValue(const wchar_t* key);
bool SaveConfigValue(const wchar_t* key, const std::wstring& value);
// Integer setting from config.ini [SplitDisplay]; `def` if the key is missing or empty.
int ReadConfigInt(const wchar_t* key, int def);

// A connected display target (CCD, plus DisplayCore for displays removed from the desktop).
struct PanelTarget
{
    LUID adapter{};
    UINT32 targetId = 0;
    std::wstring friendlyName;      // EDID name, may carry trailing spaces
    std::wstring monitorDevicePath; // stable per monitor and port: the selection key
    bool active = false;            // part of the desktop right now
    bool primary = false;
    POINT position{};               // desktop position (active targets)
    UINT32 width = 0, height = 0;   // desktop mode, or native resolution when not active
    UINT32 widthMm = 0, heightMm = 0; // physical size (EDID via DisplayCore), 0 if unknown
    double refreshHz = 0;
    DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY connector = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_OTHER;
    bool isVirtual = false;         // one of our own "Split N" monitors
    std::wstring gdiName;           // \\.\DISPLAYn of an active target (for mode queries)
};

// Refresh rates (milli-Hz, highest first) the display supports at its current resolution.
// Needs an active target; empty otherwise. EnumDisplaySettings only knows whole Hz, so the
// entry matching the current mode is refined with the exact rational rate from CCD.
std::vector<int> SupportedRefreshRatesMilli(const PanelTarget& t);

// The supported rate closest to `want` (or `want` itself if the list is empty).
int ClosestRate(const std::vector<int>& rates, int want);

// All targets with a connected monitor (active or not).
std::vector<PanelTarget> EnumTargets();

// Displays to split, each with its own layout. Stored in config.ini as [Panel1]..[PanelN]
// (id = monitor device path, name, layout); the single-panel keys of v0.1 are migrated.
struct PanelConfig
{
    std::wstring id;     // monitor device path (preferred key)
    std::wstring name;   // EDID name; case-insensitive prefix match when id is empty
    std::wstring layout;     // SerializeLayout() text; empty = default halves
    int refreshMilliHz = 0;  // milli-Hz for the whole display (all of its split monitors); 0 = keep Windows' setting
    std::vector<int> scales; // per-region scale percent in layout order; empty/0 = inherit the panel's scale
    int primary = 0;         // 1-based region that is the Windows primary display; 0 = leave that to Windows
};

std::vector<PanelConfig> LoadPanels();
// Whether config.ini holds a list of displays to split, an emptied one included. False before the
// first selection, the only time a display is picked automatically (AutodetectPanel).
bool PanelsChosen();
bool SavePanels(const std::vector<PanelConfig>& panels);
bool Matches(const PanelConfig& c, const PanelTarget& t);
PanelConfig ConfigFor(const PanelTarget& t);

// The panels to work on: "--panel <name>" from the command line (not saved), else config.ini.
std::vector<PanelConfig> SelectedPanels();
void ParsePanelOption(int& argc, wchar_t** argv);

// Picks a display when none is selected: the only taller-than-wide display, else the only display.
std::optional<PanelTarget> AutodetectPanel();

// The connected target for a panel config, preferring an active target over an inactive one.
std::optional<PanelTarget> FindTarget(const PanelConfig& c);

std::wstring ConnectorName(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY t);

struct SpecializationState
{
    bool ok = false;
    bool enabled = false;
    bool availableForMonitor = false;
    bool availableForSystem = false;
};

SpecializationState GetSpecialization(LUID adapter, UINT32 targetId);

// enable=true removes the panel from the Windows desktop so a DisplayManager
// client can own it; enable=false gives it back to the desktop.
LONG SetSpecialization(LUID adapter, UINT32 targetId, bool enable);

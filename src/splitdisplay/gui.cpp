// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

// Settings window, shown when splitdisplay.exe is started without arguments.
//
// Four tabs under the title:
//   Displays  status, the displays to split, start/stop, and the layout editor. Edits go to a
//             draft shown in the preview; "Apply layout" saves it and restarts a running split.
//   General   start at sign-in, updates, install / uninstall.
//   Advanced  the display method and the window-mode options of config.ini.
//   Debug     logs, frame statistics, a timed test split, restoring the displays.
// The line at the bottom (install / update progress and notices) is on every tab. What an option
// does is a tooltip (kTips), not text in the window.

#include <Windows.h>
#include <CommCtrl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <ShellScalingApi.h>
#include <windowsx.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "autostart.h"
#include "cursor_rate.h"
#include "layout.h"
#include "log.h"
#include "names.h"
#include "panel.h"
#include "session.h"
#include "shm.h"
#include "topology.h"
#include "updater.h"

#ifndef SPLITDISPLAY_VERSION
#define SPLITDISPLAY_VERSION "dev"
#endif

namespace
{
enum : int
{
    IDC_TITLE = 100,
    IDC_VERSION,
    // tab strip: the four buttons are consecutive, in the order of enum Tab
    IDC_TAB_DISPLAYS,
    IDC_TAB_GENERAL,
    IDC_TAB_ADVANCED,
    IDC_TAB_DEBUG,
    IDC_TAB_LINE,
    IDC_FOOT_LINE,
    IDC_UPDATE_INFO,
    // Displays tab
    IDC_DRIVER_L,
    IDC_DRIVER,
    IDC_INSTALL_NOW,
    IDC_DISPLAY_L,
    IDC_DISPLAY,
    IDC_SPLIT_L,
    IDC_SPLIT,
    IDC_DISPLAYS_L,
    IDC_MAP,
    IDC_PICK_INFO,
    IDC_PICK,
    IDC_START,
    IDC_STOP,
    IDC_REFRESH_L,
    IDC_REFRESH,
    IDC_PRIMARY_L,
    IDC_PRIMARY,
    IDC_HINT,
    // Displays tab: layout editor
    IDC_LAYOUT_L,
    IDC_PRESET,
    IDC_CANVAS,
    IDC_SEL,
    IDC_EQUAL_L,
    IDC_EQUAL_DIR,
    IDC_EQUAL_N,
    IDC_EQUAL_GO,
    IDC_MERGE,
    IDC_MANUAL_L,
    IDC_MANUAL_INFO,
    IDC_MANUAL_POS,
    IDC_MANUAL_SET,
    IDC_LAYOUT_STATE,
    IDC_LAYOUT_APPLY,
    IDC_LAYOUT_DISCARD,
    // General tab
    IDC_STARTUP_L,
    IDC_AUTOSTART,
    IDC_AUTOSTART_L,
    IDC_UPDATES_L,
    IDC_UPDATE,
    IDC_SETUP_L,
    IDC_INSTALL,
    IDC_UNINSTALL,
    IDC_ABOUT_L,
    IDC_LINK,
    // Advanced tab
    IDC_MODE_L,
    IDC_MODE,
    IDC_WINDOW_L,
    IDC_NO_TEARING,
    IDC_COMPAT,
    IDC_CURSOR_L,
    IDC_CURSOR_RATE,
    // Debug tab
    IDC_FILES_L,
    IDC_FILES_PATH,
    IDC_LOGS,
    IDC_CONFIG,
    IDC_STATS,
    IDC_TEST_L,
    IDC_TEST,
    IDC_REVERT_L,
    IDC_REVERT,
};

constexpr UINT WM_APP_BUSY_DONE = WM_APP + 1;
constexpr UINT WM_APP_TRAY = WM_APP + 2;
constexpr UINT WM_APP_UPDATE_DONE = WM_APP + 3;
constexpr UINT WM_APP_PROGRESS_TEXT = WM_APP + 4;
constexpr UINT WM_APP_INSTALLER_LAUNCHED = WM_APP + 5;
constexpr int IDM_TRAY_OPEN = 4001;
constexpr int IDM_TRAY_START = 4002;
constexpr int IDM_TRAY_STOP = 4003;
constexpr int IDM_TRAY_UPGRADE = 4004;
constexpr int IDM_TRAY_EXIT = 4005;
constexpr UINT_PTR kTimer = 1;       // status refresh, once a second while the window is on screen
constexpr UINT_PTR kUpdateTimer = 2; // GitHub release check, every 6 hours
constexpr wchar_t kCanvasClass[] = L"SplitDisplayLayoutCanvas";
constexpr wchar_t kMapClass[] = L"SplitDisplayMonitorMap";

// The tabs, in the order of their buttons. kEveryTab: a control shown on all of them.
enum Tab : int { kTabDisplays, kTabGeneral, kTabAdvanced, kTabDebug, kTabCount };
constexpr int kEveryTab = -1;

// One display on the monitor map, at its Windows desktop position.
struct MapItem
{
    PanelTarget target;
    RECT desk;         // desktop coordinates
    int splitInto = 0; // > 0: currently split into this many monitors ("Split first+1" ...)
    int first = 0;
};

struct Ui
{
    HWND wnd = nullptr;
    HWND tips = nullptr; // the tooltip control
    HFONT font = nullptr, bold = nullptr, title = nullptr, smallFont = nullptr, linkFont = nullptr;
    UINT dpi = 96;
    bool busy = false;
    bool splitActive = false;
    bool running = false;
    bool problem = false;
    bool dark = false;
    HBRUSH bgBrush = nullptr;
    HBRUSH inputBrush = nullptr;
    bool exiting = false;     // tray Exit really quits; the close box only hides to the tray
    bool trayTipShown = false;
    bool trayAdded = false;
    bool autostartFailed = false;
    bool checkingUpdate = false;
    bool manualUpdateCheck = false;
    bool promptOnUpdateFound = false;
    std::wstring notifiedUpdateTag;
    UpdateInfo updateInfo;
    std::mutex progressMutex;
    std::wstring progressText;
    std::wstring installError;
    int tick = 0;              // status timer ticks; the (expensive) map is rebuilt every 5th
    ULONGLONG statusTick = 0;  // GetTickCount64 of the last status refresh
    std::wstring trayTip;
    std::vector<PanelConfig> panels;  // config snapshot for painting; refreshed by UpdateStatus
    std::vector<int> pickRatesMilli;  // refresh rates offered for the picked display
    int tab = kTabDisplays;
    std::vector<int> modes;       // display methods listed on the Advanced tab (enum Mode)
    std::vector<int> cursorRates; // cursor rates listed there

    // layout editor
    int panelW = 2560, panelH = 2880;
    LayoutNode draft;
    std::wstring applied; // serialized layout in config.ini
    std::optional<NodePath> selRegion;
    std::optional<LayoutSplitter> selSplitter;
    bool dragging = false;
    int hoverSplitter = -1;

    // monitor map
    std::vector<MapItem> map;
    std::wstring pick;    // device path highlighted on the map
    std::wstring editing; // device path whose layout is in the editor
} g;

struct Item
{
    int id;
    const wchar_t* cls;
    const wchar_t* text;
    DWORD style;
    int x, y, w, h; // 96-DPI units
    int font;       // 0 normal, 1 bold, 2 title, 3 small, 4 link
    int tab;        // enum Tab, or kEveryTab
};

const Item kItems[] = {
    { IDC_TITLE, WC_STATIC, L"SplitDisplay", SS_LEFT, 16, 12, 250, 28, 2, kEveryTab },
    { IDC_VERSION, WC_STATIC, L"", SS_RIGHT, 700, 20, 184, 18, 3, kEveryTab },
    { IDC_TAB_DISPLAYS, WC_BUTTON, L"Displays", BS_OWNERDRAW | WS_TABSTOP, 16, 46, 88, 30, 0, kEveryTab },
    { IDC_TAB_GENERAL, WC_BUTTON, L"General", BS_OWNERDRAW | WS_TABSTOP, 104, 46, 84, 30, 0, kEveryTab },
    { IDC_TAB_ADVANCED, WC_BUTTON, L"Advanced", BS_OWNERDRAW | WS_TABSTOP, 188, 46, 96, 30, 0, kEveryTab },
    { IDC_TAB_DEBUG, WC_BUTTON, L"Debug", BS_OWNERDRAW | WS_TABSTOP, 284, 46, 76, 30, 0, kEveryTab },
    { IDC_TAB_LINE, WC_STATIC, L"", SS_OWNERDRAW, 0, 76, 900, 1, 0, kEveryTab },

    { IDC_DRIVER_L, WC_STATIC, L"Driver", SS_LEFT, 16, 90, 80, 20, 1, kTabDisplays },
    { IDC_DRIVER, WC_STATIC, L"", SS_LEFT | SS_ENDELLIPSIS, 100, 90, 204, 20, 0, kTabDisplays },
    { IDC_INSTALL_NOW, WC_BUTTON, L"Install now", BS_PUSHBUTTON | WS_TABSTOP, 314, 86, 116, 28, 0, kTabDisplays },
    { IDC_DISPLAY_L, WC_STATIC, L"Display", SS_LEFT, 16, 114, 80, 20, 1, kTabDisplays },
    { IDC_DISPLAY, WC_STATIC, L"", SS_LEFT | SS_ENDELLIPSIS, 100, 114, 330, 20, 0, kTabDisplays },
    { IDC_SPLIT_L, WC_STATIC, L"Split", SS_LEFT, 16, 138, 80, 20, 1, kTabDisplays },
    { IDC_SPLIT, WC_STATIC, L"", SS_LEFT | SS_ENDELLIPSIS, 100, 138, 330, 20, 0, kTabDisplays },
    { IDC_DISPLAYS_L, WC_STATIC, L"Displays: click one to choose and edit it", SS_LEFT, 16, 174, 414, 20, 1, kTabDisplays },
    { IDC_MAP, kMapClass, L"", WS_TABSTOP, 16, 196, 414, 158, 0, kTabDisplays },
    { IDC_PICK_INFO, WC_STATIC, L"", SS_LEFT | SS_ENDELLIPSIS, 16, 364, 270, 20, 0, kTabDisplays },
    { IDC_PICK, WC_BUTTON, L"Split this display", BS_PUSHBUTTON | WS_TABSTOP, 294, 359, 136, 28, 0, kTabDisplays },
    { IDC_START, WC_BUTTON, L"Start split", BS_PUSHBUTTON | WS_TABSTOP, 16, 400, 203, 34, 0, kTabDisplays },
    { IDC_STOP, WC_BUTTON, L"Stop split", BS_PUSHBUTTON | WS_TABSTOP, 227, 400, 203, 34, 0, kTabDisplays },
    { IDC_REFRESH_L, WC_STATIC, L"Refresh rate", SS_LEFT, 16, 448, 203, 20, 1, kTabDisplays },
    { IDC_REFRESH, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 16, 470, 203, 200, 0, kTabDisplays },
    { IDC_PRIMARY_L, WC_STATIC, L"Main display", SS_LEFT, 227, 448, 203, 20, 1, kTabDisplays },
    { IDC_PRIMARY, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 227, 470, 203, 200, 0, kTabDisplays },
    { IDC_HINT, WC_STATIC, L"Emergency exit while split: Ctrl+Alt+Shift+F12", SS_LEFT, 16, 510, 414, 20, 3, kTabDisplays },

    { IDC_LAYOUT_L, WC_STATIC, L"Layout", SS_LEFT, 452, 90, 100, 20, 1, kTabDisplays },
    { IDC_PRESET, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 452, 114, 250, 300, 0, kTabDisplays },
    { IDC_CANVAS, kCanvasClass, L"", WS_TABSTOP, 452, 148, 250, 382, 0, kTabDisplays },

    { IDC_SEL, WC_STATIC, L"", SS_LEFT, 716, 114, 168, 52, 0, kTabDisplays },
    { IDC_EQUAL_L, WC_STATIC, L"Equal split", SS_LEFT, 716, 176, 168, 20, 1, kTabDisplays },
    { IDC_EQUAL_DIR, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 716, 198, 168, 200, 0, kTabDisplays },
    { IDC_EQUAL_N, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 716, 230, 70, 300, 0, kTabDisplays },
    { IDC_EQUAL_GO, WC_BUTTON, L"Cut", BS_PUSHBUTTON | WS_TABSTOP, 794, 229, 90, 26, 0, kTabDisplays },
    { IDC_MERGE, WC_BUTTON, L"Undo this cut", BS_PUSHBUTTON | WS_TABSTOP, 716, 264, 168, 26, 0, kTabDisplays },
    { IDC_MANUAL_L, WC_STATIC, L"Manual", SS_LEFT, 716, 310, 168, 20, 1, kTabDisplays },
    { IDC_MANUAL_INFO, WC_STATIC, L"", SS_LEFT, 716, 332, 168, 52, 0, kTabDisplays },
    { IDC_MANUAL_POS, WC_EDIT, L"", ES_NUMBER | ES_RIGHT | WS_BORDER | WS_TABSTOP, 716, 388, 80, 24, 0, kTabDisplays },
    { IDC_MANUAL_SET, WC_BUTTON, L"Move line", BS_PUSHBUTTON | WS_TABSTOP, 804, 387, 80, 26, 0, kTabDisplays },
    { IDC_LAYOUT_STATE, WC_STATIC, L"", SS_LEFT, 716, 430, 168, 38, 3, kTabDisplays },
    { IDC_LAYOUT_APPLY, WC_BUTTON, L"Apply layout", BS_PUSHBUTTON | WS_TABSTOP, 716, 470, 168, 30, 0, kTabDisplays },
    { IDC_LAYOUT_DISCARD, WC_BUTTON, L"Discard changes", BS_PUSHBUTTON | WS_TABSTOP, 716, 504, 168, 26, 0, kTabDisplays },

    { IDC_STARTUP_L, WC_STATIC, L"Startup", SS_LEFT, 16, 90, 400, 20, 1, kTabGeneral },
    { IDC_AUTOSTART, WC_BUTTON, L"Start splitting automatically when I sign in", BS_AUTOCHECKBOX | WS_TABSTOP, 16, 114, 600, 22, 0, kTabGeneral },
    { IDC_UPDATES_L, WC_STATIC, L"Updates", SS_LEFT, 16, 156, 400, 20, 1, kTabGeneral },
    { IDC_UPDATE, WC_BUTTON, L"Check update", BS_PUSHBUTTON | WS_TABSTOP, 16, 180, 160, 28, 0, kTabGeneral },
    { IDC_SETUP_L, WC_STATIC, L"Installation", SS_LEFT, 16, 228, 400, 20, 1, kTabGeneral },
    { IDC_INSTALL, WC_BUTTON, L"Install now", BS_PUSHBUTTON | WS_TABSTOP, 16, 252, 160, 28, 0, kTabGeneral },
    { IDC_UNINSTALL, WC_BUTTON, L"Uninstall...", BS_PUSHBUTTON | WS_TABSTOP, 184, 252, 120, 28, 0, kTabGeneral },
    { IDC_ABOUT_L, WC_STATIC, L"About", SS_LEFT, 16, 300, 400, 20, 1, kTabGeneral },
    { IDC_LINK, WC_STATIC, L"github.com/Haku0002/SplitDisplay", SS_LEFT | SS_NOTIFY, 16, 324, 260, 20, 4, kTabGeneral },

    // SS_NOTIFY on a label: it takes the mouse, so its tooltip shows.
    { IDC_MODE_L, WC_STATIC, L"Display method", SS_LEFT | SS_NOTIFY, 16, 90, 160, 20, 1, kTabAdvanced },
    { IDC_MODE, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 16, 114, 380, 200, 0, kTabAdvanced },
    { IDC_WINDOW_L, WC_STATIC, L"Window mode", SS_LEFT, 16, 162, 720, 20, 1, kTabAdvanced },
    { IDC_NO_TEARING, WC_BUTTON, L"Prevent tearing (adds about one frame of latency)", BS_AUTOCHECKBOX | WS_TABSTOP, 16, 186, 600, 22, 0, kTabAdvanced },
    { IDC_COMPAT, WC_BUTTON, L"Compatibility mode (like 0.4.3: slower, most conservative)", BS_AUTOCHECKBOX | WS_TABSTOP, 16, 210, 600, 22, 0, kTabAdvanced },
    { IDC_CURSOR_L, WC_STATIC, L"Cursor updates", SS_LEFT | SS_NOTIFY, 16, 246, 160, 20, 0, kTabAdvanced },
    { IDC_CURSOR_RATE, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 16, 268, 380, 200, 0, kTabAdvanced },

    { IDC_FILES_L, WC_STATIC, L"Logs and settings", SS_LEFT, 16, 90, 400, 20, 1, kTabDebug },
    { IDC_FILES_PATH, WC_STATIC, L"", SS_LEFT | SS_PATHELLIPSIS, 16, 114, 720, 18, 3, kTabDebug },
    { IDC_LOGS, WC_BUTTON, L"Open folder", BS_PUSHBUTTON | WS_TABSTOP, 16, 138, 150, 28, 0, kTabDebug },
    { IDC_CONFIG, WC_BUTTON, L"Open config.ini", BS_PUSHBUTTON | WS_TABSTOP, 174, 138, 150, 28, 0, kTabDebug },
    { IDC_STATS, WC_BUTTON, L"Log frame statistics every 10 seconds", BS_AUTOCHECKBOX | WS_TABSTOP, 16, 178, 600, 22, 0, kTabDebug },
    { IDC_TEST_L, WC_STATIC, L"Test split", SS_LEFT, 16, 220, 400, 20, 1, kTabDebug },
    { IDC_TEST, WC_BUTTON, L"Split for 30 seconds", BS_PUSHBUTTON | WS_TABSTOP, 16, 244, 200, 28, 0, kTabDebug },
    { IDC_REVERT_L, WC_STATIC, L"Recovery", SS_LEFT, 16, 292, 400, 20, 1, kTabDebug },
    { IDC_REVERT, WC_BUTTON, L"Restore displays", BS_PUSHBUTTON | WS_TABSTOP, 16, 316, 200, 28, 0, kTabDebug },

    { IDC_FOOT_LINE, WC_STATIC, L"", SS_OWNERDRAW, 0, 542, 900, 1, 0, kEveryTab },
    { IDC_UPDATE_INFO, WC_STATIC, L"", SS_LEFT | SS_ENDELLIPSIS, 16, 550, 868, 18, 3, kEveryTab },
};
constexpr int kClientW = 900, kClientH = 576;

// What a control does, shown while the mouse rests on it. `also` is a second control with the same
// text: the option's label, which still answers while the option itself is greyed out.
struct Tip
{
    int id, also;
    const wchar_t* text;
};

const Tip kTips[] = {
    { IDC_INSTALL, IDC_INSTALL_NOW,
        L"Signs and installs the virtual display driver and copies SplitDisplay to Program Files. Doing it again repairs the installation." },
    { IDC_UNINSTALL, 0, L"Removes SplitDisplay, its driver and its certificate, and restores the display." },
    { IDC_UPDATE, 0,
        L"Looks on GitHub for a newer release; this also happens when the window starts and every six hours. An upgrade is downloaded, "
        L"verified and installed in place." },
    { IDC_LINK, 0, L"Source code, releases and the issue tracker." },
    { IDC_MODE, IDC_MODE_L,
        L"Exclusive mode takes the display off the desktop and draws on it directly; only some Windows editions allow that (Enterprise, "
        L"Pro for Workstations).\nWindow mode leaves the display on the desktop and covers it with a window.\nChanging this restarts a "
        L"running split." },
    { IDC_NO_TEARING, 0, L"Frames wait for the display's refresh, so fast motion shows no tear lines.\nRestarts a running split." },
    { IDC_COMPAT, 0,
        L"Windows draws the cursor, whole frames are copied and frames wait for the display's refresh. Try it if the picture or the cursor "
        L"misbehaves.\nRestarts a running split." },
    { IDC_CURSOR_RATE, IDC_CURSOR_L,
        L"Automatic adapts to resolution, refresh rate and sustained redraw cost. A lower limit saves GPU work at the cost of cursor "
        L"responsiveness. Application frames bypass the limit.\nChanging this restarts a running split." },
    { IDC_STATS, 0,
        L"Window mode logs per-monitor frame rates, cursor redraws, copies, GPU samples and fence waits to splitdisplay.log.\nRestarts "
        L"a running split." },
    { IDC_TEST, 0, L"Splits for 30 seconds, then restores the displays by itself. Asks for administrator rights." },
    { IDC_REVERT, 0,
        L"Stops the split, gives every display back to the desktop and unplugs the virtual monitors. Asks for administrator rights." },
};

// Region fill colors (light / dark) and the selection accent.
const COLORREF kRegionColors[] = { RGB(0xDC, 0xE9, 0xF8), RGB(0xE3, 0xF1, 0xDF), RGB(0xFB, 0xEB, 0xD7), RGB(0xEE, 0xE3, 0xF6),
    RGB(0xF9, 0xE0, 0xE3), RGB(0xDD, 0xF1, 0xF0), RGB(0xF3, 0xF0, 0xD6), RGB(0xE6, 0xE6, 0xE6) };
const COLORREF kRegionColorsDark[] = { RGB(0x24, 0x3A, 0x52), RGB(0x26, 0x42, 0x30), RGB(0x4A, 0x38, 0x24), RGB(0x3B, 0x2D, 0x4A),
    RGB(0x4A, 0x2B, 0x32), RGB(0x22, 0x40, 0x42), RGB(0x42, 0x3E, 0x24), RGB(0x36, 0x36, 0x36) };
const COLORREF kAccent = RGB(0x00, 0x67, 0xC0);
const COLORREF kAccentDark = RGB(0x4C, 0xA8, 0xFF);

int S(int v)
{
    return MulDiv(v, (int)g.dpi, 96);
}

HWND Ctl(int id)
{
    return GetDlgItem(g.wnd, id);
}

std::wstring ExeDir()
{
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s = p;
    return s.substr(0, s.find_last_of(L'\\'));
}

void MakeFonts()
{
    for (HFONT* f : { &g.font, &g.bold, &g.title, &g.smallFont, &g.linkFont })
        if (*f) DeleteObject(*f);
    NONCLIENTMETRICSW ncm{ sizeof(ncm) };
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, g.dpi);
    LOGFONTW lf = ncm.lfMessageFont;
    g.font = CreateFontIndirectW(&lf);
    LOGFONTW sm = lf;
    sm.lfHeight = sm.lfHeight * 9 / 10;
    g.smallFont = CreateFontIndirectW(&sm);
    LOGFONTW lnk = sm;
    lnk.lfUnderline = TRUE;
    g.linkFont = CreateFontIndirectW(&lnk);
    lf.lfWeight = FW_SEMIBOLD;
    g.bold = CreateFontIndirectW(&lf);
    lf.lfHeight = lf.lfHeight * 3 / 2;
    g.title = CreateFontIndirectW(&lf);
}

void CreateTips()
{
    g.tips = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, CW_USEDEFAULT, CW_USEDEFAULT,
        CW_USEDEFAULT, CW_USEDEFAULT, g.wnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    for (auto& tip : kTips)
    {
        for (int id : { tip.id, tip.also })
        {
            if (!id) continue;
            TOOLINFOW ti{ sizeof(ti) };
            ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
            ti.hwnd = g.wnd;
            ti.uId = (UINT_PTR)Ctl(id);
            ti.lpszText = const_cast<wchar_t*>(tip.text);
            SendMessageW(g.tips, TTM_ADDTOOLW, 0, (LPARAM)&ti);
        }
    }
    SendMessageW(g.tips, TTM_SETDELAYTIME, TTDT_AUTOPOP, 30000); // long enough to read a paragraph
}

void Layout()
{
    MakeFonts();
    if (g.tips)
    {
        SendMessageW(g.tips, WM_SETFONT, (WPARAM)g.font, FALSE);
        SendMessageW(g.tips, TTM_SETMAXTIPWIDTH, 0, S(380)); // a width makes the text wrap and honours line breaks
    }
    for (auto& it : kItems)
    {
        HWND h = Ctl(it.id);
        SetWindowPos(h, nullptr, S(it.x), S(it.y), S(it.w), S(it.h), SWP_NOZORDER | SWP_NOACTIVATE);
        HFONT f = it.font == 4 ? g.linkFont : it.font == 2 ? g.title : it.font == 1 ? g.bold : it.font == 3 ? g.smallFont : g.font;
        SendMessageW(h, WM_SETFONT, (WPARAM)f, TRUE);
    }
}

bool IsDarkMode()
{
    DWORD light = 1, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD,
        nullptr, &light, &size);
    return light == 0;
}

COLORREF BgColor() { return g.dark ? RGB(0x20, 0x20, 0x20) : GetSysColor(COLOR_WINDOW); }
COLORREF InputBgColor() { return g.dark ? RGB(0x2B, 0x2B, 0x2B) : GetSysColor(COLOR_WINDOW); }
COLORREF TextColor() { return g.dark ? RGB(0xF0, 0xF0, 0xF0) : GetSysColor(COLOR_WINDOWTEXT); }
COLORREF MutedTextColor() { return g.dark ? RGB(0xA6, 0xA6, 0xA6) : GetSysColor(COLOR_GRAYTEXT); }
COLORREF AccentColor() { return g.dark ? kAccentDark : kAccent; }

// Classic controls do not theme themselves dark; enabling uxtheme's dark-mode ordinals plus
// DarkMode_CFD for ComboBox/Edit and DarkMode_Explorer for buttons/scrollbars gives native
// dark controls across the whole window.
void ApplyTheme()
{
    g.dark = IsDarkMode();
    if (!g.wnd) return;

    using SetPreferredAppModeFn = int(WINAPI*)(int);
    using AllowDarkModeForWindowFn = bool(WINAPI*)(HWND, bool);
    using FlushMenuThemesFn = void(WINAPI*)();
    HMODULE ux = GetModuleHandleW(L"uxtheme.dll");
    if (!ux) ux = LoadLibraryW(L"uxtheme.dll");
    auto setAppMode = ux ? (SetPreferredAppModeFn)GetProcAddress(ux, MAKEINTRESOURCEA(135)) : nullptr;
    auto allowWindow = ux ? (AllowDarkModeForWindowFn)GetProcAddress(ux, MAKEINTRESOURCEA(133)) : nullptr;
    auto flushMenus = ux ? (FlushMenuThemesFn)GetProcAddress(ux, MAKEINTRESOURCEA(136)) : nullptr;
    if (setAppMode) setAppMode(g.dark ? 2 /*ForceDark*/ : 0 /*Default*/);
    if (allowWindow) allowWindow(g.wnd, g.dark);
    if (flushMenus) flushMenus();

    BOOL dark = g.dark ? TRUE : FALSE;
    DwmSetWindowAttribute(g.wnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    HBRUSH brush = CreateSolidBrush(BgColor());
    HBRUSH inBrush = CreateSolidBrush(InputBgColor());
    SetClassLongPtrW(g.wnd, GCLP_HBRBACKGROUND, (LONG_PTR)brush);
    if (g.bgBrush) DeleteObject(g.bgBrush);
    if (g.inputBrush) DeleteObject(g.inputBrush);
    g.bgBrush = brush;
    g.inputBrush = inBrush;
    if (g.tips) SetWindowTheme(g.tips, g.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    for (auto& it : kItems)
    {
        HWND h = Ctl(it.id);
        if (!h) continue;
        if (allowWindow) allowWindow(h, g.dark);
        if (wcscmp(it.cls, WC_COMBOBOX) == 0)
        {
            SetWindowTheme(h, g.dark ? L"DarkMode_CFD" : L"CFD", nullptr);
            COMBOBOXINFO cbi{ sizeof(cbi) };
            if (GetComboBoxInfo(h, &cbi) && cbi.hwndList)
            {
                if (allowWindow) allowWindow(cbi.hwndList, g.dark);
                SetWindowTheme(cbi.hwndList, g.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
            }
        }
        else if (wcscmp(it.cls, WC_EDIT) == 0)
        {
            SetWindowTheme(h, g.dark ? L"DarkMode_CFD" : L"Explorer", nullptr);
        }
        else
        {
            SetWindowTheme(h, g.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        }
    }
    InvalidateRect(g.wnd, nullptr, TRUE);
}

// Secondary text: explanations and state notes.
bool IsMutedText(int id)
{
    switch (id)
    {
    case IDC_VERSION:
    case IDC_HINT:
    case IDC_LAYOUT_STATE:
    case IDC_MANUAL_INFO:
    case IDC_UPDATE_INFO:
    case IDC_FILES_PATH: return true;
    }
    return false;
}

// "Install now" also sits next to the driver state on the Displays tab, for as long as the driver
// is missing: a first start needs nothing but that tab.
void ShowInstallNow()
{
    ShowWindow(Ctl(IDC_INSTALL_NOW), g.tab == kTabDisplays && g.problem ? SW_SHOW : SW_HIDE);
}

// The tabs are plain child controls of the one window: switching shows those of one tab.
void ShowTab(int tab)
{
    g.tab = tab;
    // WM_SETREDRAW would mark a hidden window visible, so only while it is on screen.
    bool visible = IsWindowVisible(g.wnd) != FALSE;
    if (visible) SendMessageW(g.wnd, WM_SETREDRAW, FALSE, 0);
    for (auto& it : kItems) ShowWindow(Ctl(it.id), it.tab == kEveryTab || it.tab == tab ? SW_SHOW : SW_HIDE);
    ShowInstallNow();
    if (visible)
    {
        SendMessageW(g.wnd, WM_SETREDRAW, TRUE, 0);
        RedrawWindow(g.wnd, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN);
    }
}

// Ctrl+Tab / Ctrl+Shift+Tab. The focus goes to the tab's button: the control that had it is hidden.
void NextTab(int step)
{
    ShowTab((g.tab + step + kTabCount) % kTabCount);
    SetFocus(Ctl(IDC_TAB_DISPLAYS + g.tab));
}

// A tab button: its name, and an accent bar under the current one. Owner-drawn because the
// common tab control has no dark theme.
void DrawTab(const DRAWITEMSTRUCT& di)
{
    bool current = (int)di.CtlID - IDC_TAB_DISPLAYS == g.tab;
    RECT rc = di.rcItem;
    FillRect(di.hDC, &rc, g.bgBrush ? g.bgBrush : GetSysColorBrush(COLOR_WINDOW));
    wchar_t text[32];
    GetWindowTextW(di.hwndItem, text, 32);
    HGDIOBJ oldFont = SelectObject(di.hDC, current ? g.bold : g.font);
    SetBkMode(di.hDC, TRANSPARENT);
    SetTextColor(di.hDC, current ? TextColor() : MutedTextColor());
    DrawTextW(di.hDC, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(di.hDC, oldFont);
    if (current)
    {
        RECT bar{ rc.left + S(8), rc.bottom - S(3), rc.right - S(8), rc.bottom };
        HBRUSH accent = CreateSolidBrush(AccentColor());
        FillRect(di.hDC, &bar, accent);
        DeleteObject(accent);
    }
    if ((di.itemState & ODS_FOCUS) && !(di.itemState & ODS_NOFOCUSRECT))
    {
        RECT focus = rc;
        InflateRect(&focus, -S(4), -S(5));
        SetBkColor(di.hDC, BgColor());
        SetTextColor(di.hDC, TextColor());
        DrawFocusRect(di.hDC, &focus);
    }
}

bool IsRunning()
{
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, kInstanceMutexName);
    if (!m) return false;
    CloseHandle(m);
    return true;
}

std::wstring Trimmed(std::wstring s)
{
    while (!s.empty() && s.back() == L' ') s.pop_back();
    return s;
}

std::wstring Describe(const PanelTarget& t)
{
    std::wstring d = Trimmed(t.friendlyName);
    if (d.empty()) d = L"Unknown display";
    d += L"  " + std::to_wstring(t.width) + L"x" + std::to_wstring(t.height);
    auto c = ConnectorName(t.connector);
    if (!c.empty()) d += L"  " + c;
    return d;
}

// Where the logs, config.ini and runtime.ini are.
std::wstring DataDir()
{
    wchar_t p[MAX_PATH];
    ExpandEnvironmentStringsW(L"%ProgramData%\\SplitDisplay", p, MAX_PATH);
    return p;
}

std::wstring RuntimePath()
{
    wchar_t p[MAX_PATH];
    ExpandEnvironmentStringsW(L"%ProgramData%\\SplitDisplay\\runtime.ini", p, MAX_PATH);
    return p;
}

// Index of the display in the split list (config.ini), or -1.
int ConfigIndex(const std::vector<PanelConfig>& panels, const PanelTarget& t)
{
    for (size_t i = 0; i < panels.size(); i++)
        if (Matches(panels[i], t)) return (int)i;
    return -1;
}

int VirtualIndex(const PanelTarget& t)
{
    return t.isVirtual ? _wtoi(Trimmed(t.friendlyName).c_str() + 6) : 0; // "Split N" -> N
}

// Every display on the desktop, plus each split display (drawn where its split monitors are,
// as recorded by the compositor in runtime.ini).
std::vector<MapItem> BuildMap()
{
    std::vector<MapItem> items;
    auto targets = EnumTargets();
    auto path = RuntimePath();
    int n = GetPrivateProfileIntW(L"Runtime", L"panels", 0, path.c_str());
    // Split displays: in window mode they stay on the desktop (parked in a corner), so they are
    // only drawn where their split monitors are, like in exclusive mode.
    std::vector<std::wstring> split;
    for (int i = 1; i <= n; i++)
    {
        wchar_t id[1024] = {};
        GetPrivateProfileStringW((L"Panel" + std::to_wstring(i)).c_str(), L"id", L"", id, 1024, path.c_str());
        split.push_back(id);
    }
    auto isSplit = [&](const PanelTarget& t) {
        for (auto& id : split)
            if (!id.empty() && _wcsicmp(t.monitorDevicePath.c_str(), id.c_str()) == 0) return true;
        return false;
    };
    for (auto& t : targets)
    {
        if (!t.active || !t.width || t.isVirtual || isSplit(t)) continue;
        items.push_back({ t, { t.position.x, t.position.y, t.position.x + (LONG)t.width, t.position.y + (LONG)t.height }, 0, 0 });
    }
    for (int i = 1; i <= n; i++)
    {
        auto sec = L"Panel" + std::to_wstring(i);
        const auto& id = split[i - 1];
        auto get = [&](const wchar_t* k) { return GetPrivateProfileIntW(sec.c_str(), k, 0, path.c_str()); };
        for (auto& t : targets)
        {
            if (t.isVirtual || _wcsicmp(t.monitorDevicePath.c_str(), id.c_str()) != 0) continue;
            int first = (int)get(L"first"), count = (int)get(L"count");
            RECT area{};
            bool any = false;
            for (auto& v : targets)
            {
                int vi = VirtualIndex(v);
                if (!v.active || vi <= first || vi > first + count) continue;
                RECT r{ v.position.x, v.position.y, v.position.x + (LONG)v.width, v.position.y + (LONG)v.height };
                area = any ? RECT{ std::min(area.left, r.left), std::min(area.top, r.top), std::max(area.right, r.right), std::max(area.bottom, r.bottom) } : r;
                any = true;
            }
            if (!any)
            {
                LONG x = (LONG)get(L"x"), y = (LONG)get(L"y");
                area = { x, y, x + (LONG)get(L"w"), y + (LONG)get(L"h") };
            }
            items.push_back({ t, area, count, first });
            break;
        }
    }
    return items;
}

const MapItem* PickedItem()
{
    for (auto& m : g.map)
        if (_wcsicmp(m.target.monitorDevicePath.c_str(), g.pick.c_str()) == 0) return &m;
    return nullptr;
}

struct MapTransform
{
    double scale, ox, oy;
    RECT ToCanvas(const RECT& r) const
    {
        return { (LONG)std::lround(ox + r.left * scale), (LONG)std::lround(oy + r.top * scale), (LONG)std::lround(ox + r.right * scale),
            (LONG)std::lround(oy + r.bottom * scale) };
    }
};

MapTransform MapTransformFor(HWND canvas)
{
    RECT rc;
    GetClientRect(canvas, &rc);
    if (g.map.empty()) return { 1, 0, 0 };
    RECT box = g.map[0].desk;
    for (auto& m : g.map)
        box = { std::min(box.left, m.desk.left), std::min(box.top, m.desk.top), std::max(box.right, m.desk.right), std::max(box.bottom, m.desk.bottom) };
    int margin = S(10);
    double sc = std::min((rc.right - 2.0 * margin) / std::max(1L, box.right - box.left), (rc.bottom - 2.0 * margin) / std::max(1L, box.bottom - box.top));
    double ox = (rc.right - (box.right - box.left) * sc) / 2 - box.left * sc;
    double oy = (rc.bottom - (box.bottom - box.top) * sc) / 2 - box.top * sc;
    return { sc, ox, oy };
}

void PaintMap(HWND canvas, HDC dc)
{
    RECT rc;
    GetClientRect(canvas, &rc);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);
    HBRUSH bg = CreateSolidBrush(g.dark ? RGB(0x2B, 0x2B, 0x2B) : RGB(0xF3, 0xF3, 0xF3));
    FillRect(mem, &rc, bg);
    DeleteObject(bg);
    SetBkMode(mem, TRANSPARENT);

    if (g.map.empty())
    {
        SelectObject(mem, g.font);
        SetTextColor(mem, MutedTextColor());
        DrawTextW(mem, L"No displays found", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    auto tf = MapTransformFor(canvas);
    const auto& panels = g.panels; // cached by UpdateStatus; painting must not hit the INI file
    for (auto& m : g.map)
    {
        RECT r = tf.ToCanvas(m.desk);
        InflateRect(&r, -S(2), -S(2));
        bool picked = _wcsicmp(m.target.monitorDevicePath.c_str(), g.pick.c_str()) == 0;
        bool selected = ConfigIndex(panels, m.target) >= 0;
        HBRUSH fill = CreateSolidBrush(picked ? (g.dark ? RGB(0x2D, 0x4A, 0x66) : RGB(0xCC, 0xE4, 0xF7)) : (g.dark ? RGB(0x3A, 0x3A, 0x3A) : RGB(0xFF, 0xFF, 0xFF)));
        FillRect(mem, &r, fill);
        DeleteObject(fill);
        HBRUSH edge = CreateSolidBrush(picked ? AccentColor() : RGB(0x80, 0x80, 0x80));
        RECT e = r;
        for (int k = 0; k < (picked ? S(3) : 1); k++)
        {
            FrameRect(mem, &e, edge);
            InflateRect(&e, -1, -1);
        }
        DeleteObject(edge);

        std::wstring label = Trimmed(m.target.friendlyName);
        if (label.empty()) label = L"Display";
        label += L"\n" + std::to_wstring(m.target.width) + L"x" + std::to_wstring(m.target.height);
        if (m.splitInto) label += L"\nsplit into " + std::to_wstring(m.splitInto);
        else if (selected) label += L"\nwill be split";
        else if (m.target.primary) label += L"\nprimary";
        SelectObject(mem, selected ? g.bold : g.font);
        SetTextColor(mem, g.dark ? RGB(0xF0, 0xF0, 0xF0) : RGB(0x20, 0x20, 0x20));
        RECT measure = r;
        DrawTextW(mem, label.c_str(), -1, &measure, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
        RECT t = r;
        t.top = std::max(r.top, (r.top + r.bottom - (measure.bottom - measure.top)) / 2);
        DrawTextW(mem, label.c_str(), -1, &t, DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS);
    }

    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

void LoadDraftFromConfig();
void UpdateRefreshControl();
void UpdatePrimaryControl();

void UpdatePick()
{
    const MapItem* m = PickedItem();
    SetWindowTextW(Ctl(IDC_PICK_INFO), m ? Describe(m->target).c_str() : L"Click a display above.");
    bool selected = m && ConfigIndex(g.panels, m->target) >= 0;
    SetWindowTextW(Ctl(IDC_PICK), selected ? L"Don't split this display" : L"Split this display");
    EnableWindow(Ctl(IDC_PICK), m && !g.busy);
    if (g.pick != g.editing) LoadDraftFromConfig(); // the editor follows the picked display
    InvalidateRect(Ctl(IDC_MAP), nullptr, FALSE);
}

void RefreshMap()
{
    g.map = BuildMap();
    if (g.pick.empty() || !PickedItem())
    {
        // Prefer a display that is (to be) split, else the first one.
        g.pick.clear();
        for (auto& m : g.map)
            if (g.pick.empty() && ConfigIndex(g.panels, m.target) >= 0) g.pick = m.target.monitorDevicePath;
        if (g.pick.empty() && !g.map.empty()) g.pick = g.map[0].target.monitorDevicePath;
    }
    UpdatePick();
}

LRESULT CALLBACK MapProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(wnd, &ps);
        PaintMap(wnd, dc);
        EndPaint(wnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_LBUTTONDOWN:
    {
        SetFocus(wnd);
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        auto tf = MapTransformFor(wnd);
        for (auto& m : g.map)
        {
            RECT r = tf.ToCanvas(m.desk);
            if (PtInRect(&r, pt)) g.pick = m.target.monitorDevicePath;
        }
        UpdatePick();
        return 0;
    }
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

void UpdateAutostart()
{
    auto s = GetAutostart();
    Button_SetCheck(Ctl(IDC_AUTOSTART), s == AutostartState::Enabled ? BST_CHECKED : BST_UNCHECKED);
}

// Display method (mode in config.ini); the compositor decides the same way in ChooseWindowMode().
enum Mode : int { kModeAuto, kModeExclusive, kModeWindow };
const wchar_t* const kModeValues[] = { L"auto", L"exclusive", L"window" };

int ConfiguredMode()
{
    auto mode = LoadConfigValue(L"mode");
    return _wcsicmp(mode.c_str(), L"exclusive") == 0 ? kModeExclusive : _wcsicmp(mode.c_str(), L"window") == 0 ? kModeWindow : kModeAuto;
}

const int kCursorRates[] = { kAutoCursorRate, 500, 250, 120, 1000, 0 };

// The Advanced tab, and the statistics box of the Debug tab, from [SplitDisplay] in config.ini.
// "Prevent tearing" (tearing=0), "Compatibility mode" (compat=1) and the cursor rate belong to
// window mode and are greyed out while the display method is exclusive. Compatibility mode is the
// 0.4.3 pipeline (OS-drawn cursor, whole frames, synced presents): it never tears and has no cursor
// of its own, so the tearing box is shown checked and both are greyed out while it is on.
void UpdateAdvancedOptions()
{
    bool licensed = SpecializedDisplaysLicensed();
    int mode = ConfiguredMode();
    bool window = mode == kModeWindow || (mode == kModeAuto && !licensed);

    g.modes = { kModeAuto };
    if (licensed || mode == kModeExclusive) g.modes.push_back(kModeExclusive); // not offered where Windows refuses it
    g.modes.push_back(kModeWindow);
    HWND modeBox = Ctl(IDC_MODE);
    SendMessageW(modeBox, CB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < g.modes.size(); i++)
    {
        const wchar_t* text = g.modes[i] == kModeAuto      ? (licensed ? L"Automatic (exclusive mode on this PC)" : L"Automatic (window mode on this PC)")
                            : g.modes[i] == kModeExclusive ? (licensed ? L"Exclusive mode" : L"Exclusive mode (not available on this Windows edition)")
                                                           : L"Window mode";
        SendMessageW(modeBox, CB_ADDSTRING, 0, (LPARAM)text);
        if (g.modes[i] == mode) SendMessageW(modeBox, CB_SETCURSEL, i, 0);
    }
    EnableWindow(modeBox, !g.busy);
    SetWindowTextW(Ctl(IDC_WINDOW_L), window ? L"Window mode" : L"Window mode (not in use: the display method is exclusive)");

    bool compat = ReadConfigInt(L"compat", 0) != 0;
    bool noTearing = ReadConfigInt(L"tearing", 1) == 0;
    Button_SetCheck(Ctl(IDC_COMPAT), compat ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(Ctl(IDC_NO_TEARING), compat || noTearing ? BST_CHECKED : BST_UNCHECKED);
    EnableWindow(Ctl(IDC_COMPAT), window && !g.busy);
    EnableWindow(Ctl(IDC_NO_TEARING), window && !compat && !g.busy);

    int rate = ParseCursorRate(LoadConfigValue(L"cursor_rate"));
    g.cursorRates.assign(std::begin(kCursorRates), std::end(kCursorRates));
    if (std::find(g.cursorRates.begin(), g.cursorRates.end(), rate) == g.cursorRates.end()) g.cursorRates.push_back(rate); // typed into config.ini
    HWND rateBox = Ctl(IDC_CURSOR_RATE);
    SendMessageW(rateBox, CB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < g.cursorRates.size(); i++)
    {
        int r = g.cursorRates[i];
        std::wstring text;
        if (r == kAutoCursorRate) text = L"Automatic (default)";
        else if (r == 500) text = L"Low latency (500 per second)";
        else if (r == 250) text = L"Balanced (250 per second)";
        else if (r == 120) text = L"Power saving (120 per second)";
        else if (r == 0) text = L"Every mouse report (no limit)";
        else text = L"Up to " + std::to_wstring(r) + L" times a second";
        SendMessageW(rateBox, CB_ADDSTRING, 0, (LPARAM)text.c_str());
        if (r == rate) SendMessageW(rateBox, CB_SETCURSEL, i, 0);
    }
    EnableWindow(rateBox, window && !compat && !g.busy);

    Button_SetCheck(Ctl(IDC_STATS), ReadConfigInt(L"stats", 0) != 0 ? BST_CHECKED : BST_UNCHECKED);
    EnableWindow(Ctl(IDC_STATS), !g.busy);
}

void RestartIfRunning();

// Saves one [SplitDisplay] value of config.ini and restarts a running split: the compositor reads
// these when a session starts.
void SaveOption(const wchar_t* key, const wchar_t* value)
{
    if (!SaveConfigValue(key, value))
    {
        MessageBoxW(g.wnd, L"Could not save config.ini. Check write access to the SplitDisplay folder under ProgramData.", L"SplitDisplay", MB_ICONERROR);
        UpdateAdvancedOptions();
        return;
    }
    Log(L"gui: %s=%s", key, value);
    UpdateAdvancedOptions();
    RestartIfRunning();
}

void OnCheckOption(int id)
{
    bool on = Button_GetCheck(Ctl(id)) == BST_CHECKED;
    if (id == IDC_NO_TEARING) SaveOption(L"tearing", on ? L"0" : L"1");
    else SaveOption(id == IDC_COMPAT ? L"compat" : L"stats", on ? L"1" : L"0");
}

void OnMode()
{
    int sel = (int)SendMessageW(Ctl(IDC_MODE), CB_GETCURSEL, 0, 0);
    if (sel < 0 || sel >= (int)g.modes.size() || g.modes[sel] == ConfiguredMode()) return;
    SaveOption(L"mode", kModeValues[g.modes[sel]]);
}

void OnCursorRate()
{
    int sel = (int)SendMessageW(Ctl(IDC_CURSOR_RATE), CB_GETCURSEL, 0, 0);
    if (sel < 0 || sel >= (int)g.cursorRates.size()) return;
    int rate = g.cursorRates[sel];
    if (rate == ParseCursorRate(LoadConfigValue(L"cursor_rate"))) return;
    SaveOption(L"cursor_rate", rate == kAutoCursorRate ? L"auto" : std::to_wstring(rate).c_str());
}

#pragma region Layout editor

void InvalidateCanvas()
{
    InvalidateRect(Ctl(IDC_CANVAS), nullptr, FALSE);
}

void UpdateLayoutControls()
{
    int regions = CountRegions(g.draft);
    bool dirty = SerializeLayout(g.draft) != g.applied;
    wchar_t buf[160];
    swprintf_s(buf, L"%d region%s, %dx%d panel%s", regions, regions == 1 ? L"" : L"s", g.panelW, g.panelH,
        dirty ? L"\nUnsaved changes" : L"");
    SetWindowTextW(Ctl(IDC_LAYOUT_STATE), buf);
    EnableWindow(Ctl(IDC_LAYOUT_APPLY), dirty && !g.busy && regions >= 2);
    EnableWindow(Ctl(IDC_LAYOUT_DISCARD), dirty && !g.busy);

    auto regs = ResolveLayout(g.draft, g.panelW, g.panelH);
    if (g.selRegion)
    {
        auto it = std::find_if(regs.begin(), regs.end(), [](auto& r) { return r.path == *g.selRegion; });
        if (it == regs.end())
        {
            g.selRegion.reset();
        }
        else
        {
            const RECT& r = it->rc;
            swprintf_s(buf, L"Split %d\n%d x %d at (%d, %d)", (int)(it - regs.begin()) + 1, r.right - r.left, r.bottom - r.top, r.left, r.top);
            SetWindowTextW(Ctl(IDC_SEL), buf);
        }
    }
    if (!g.selRegion) SetWindowTextW(Ctl(IDC_SEL), L"Click a region in the preview to cut it.");
    EnableWindow(Ctl(IDC_EQUAL_GO), g.selRegion.has_value() && regions < kMaxRegions);
    EnableWindow(Ctl(IDC_MERGE), g.selRegion.has_value() && !g.selRegion->empty());

    if (g.selSplitter)
    {
        auto& s = *g.selSplitter;
        swprintf_s(buf, L"%s line at %s = %d\nAllowed: %d to %d", s.vertical ? L"Vertical" : L"Horizontal", s.vertical ? L"x" : L"y", s.pos, s.lo, s.hi);
        SetWindowTextW(Ctl(IDC_MANUAL_INFO), buf);
    }
    else
    {
        SetWindowTextW(Ctl(IDC_MANUAL_INFO), L"Drag a line in the preview, or click it and type an exact position.");
    }
    EnableWindow(Ctl(IDC_MANUAL_POS), g.selSplitter.has_value());
    EnableWindow(Ctl(IDC_MANUAL_SET), g.selSplitter.has_value());
}

void SetManualPos(int pos)
{
    SetWindowTextW(Ctl(IDC_MANUAL_POS), std::to_wstring(pos).c_str());
}

// Re-finds the selected splitter after the tree changed (positions and limits move).
void RefreshSelectedSplitter()
{
    if (!g.selSplitter) return;
    for (auto& s : ResolveSplitters(g.draft, g.panelW, g.panelH))
    {
        if (s.parent == g.selSplitter->parent && s.index == g.selSplitter->index)
        {
            g.selSplitter = s;
            return;
        }
    }
    g.selSplitter.reset();
}

void LayoutChanged()
{
    RefreshSelectedSplitter();
    UpdateLayoutControls();
    InvalidateCanvas();
}

// Loads the picked display's layout (or the default halves) into the editor.
void LoadDraftFromConfig()
{
    g.editing = g.pick;
    const MapItem* m = PickedItem();
    if (m && m->target.width && m->target.height)
    {
        g.panelW = (int)m->target.width;
        g.panelH = (int)m->target.height;
    }
    g.panels = LoadPanels();
    const auto& panels = g.panels;
    int idx = m ? ConfigIndex(panels, m->target) : -1;
    g.applied = idx >= 0 ? panels[idx].layout : L"";
    LayoutNode n;
    if (g.applied.empty() || !ParseLayout(g.applied, n)) n = DefaultLayout(g.panelW, g.panelH);
    NormalizeLayout(n, g.panelW, g.panelH);
    g.draft = n;
    // A split display with no stored layout runs the default; a display that is not split yet
    // stays "unsaved" so Apply adds it.
    if (idx >= 0 && g.applied.empty()) g.applied = SerializeLayout(g.draft);
    g.selRegion.reset();
    g.selSplitter.reset();
    SendMessageW(Ctl(IDC_PRESET), CB_SETCURSEL, 0, 0);
    LayoutChanged();
    UpdateRefreshControl();
    UpdatePrimaryControl();
}

struct CanvasMap
{
    double scale;
    double ox, oy;
    int ToX(int x) const { return (int)std::lround(ox + x * scale); }
    int ToY(int y) const { return (int)std::lround(oy + y * scale); }
    int FromX(int x) const { return (int)std::lround((x - ox) / scale); }
    int FromY(int y) const { return (int)std::lround((y - oy) / scale); }
};

CanvasMap MapFor(HWND canvas)
{
    RECT rc;
    GetClientRect(canvas, &rc);
    int m = S(8);
    double sx = (rc.right - 2.0 * m) / g.panelW, sy = (rc.bottom - 2.0 * m) / g.panelH;
    double sc = std::max(0.01, std::min(sx, sy));
    return { sc, (rc.right - g.panelW * sc) / 2, (rc.bottom - g.panelH * sc) / 2 };
}

int HitSplitter(HWND canvas, int mx, int my)
{
    auto map = MapFor(canvas);
    auto list = ResolveSplitters(g.draft, g.panelW, g.panelH);
    int tol = S(5);
    for (int i = (int)list.size() - 1; i >= 0; i--)
    {
        auto& s = list[i];
        if (s.vertical)
        {
            int x = map.ToX(s.pos);
            if (std::abs(mx - x) <= tol && my >= map.ToY(s.line.top) && my <= map.ToY(s.line.bottom)) return i;
        }
        else
        {
            int y = map.ToY(s.pos);
            if (std::abs(my - y) <= tol && mx >= map.ToX(s.line.left) && mx <= map.ToX(s.line.right)) return i;
        }
    }
    return -1;
}

void PaintCanvas(HWND canvas, HDC dc)
{
    RECT rc;
    GetClientRect(canvas, &rc);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);
    FillRect(mem, &rc, g.bgBrush ? g.bgBrush : GetSysColorBrush(COLOR_WINDOW));

    auto map = MapFor(canvas);
    RECT panel{ map.ToX(0), map.ToY(0), map.ToX(g.panelW), map.ToY(g.panelH) };
    HBRUSH frame = CreateSolidBrush(RGB(0x60, 0x60, 0x60));
    RECT outer = panel;
    InflateRect(&outer, S(3), S(3));
    FillRect(mem, &outer, frame);
    DeleteObject(frame);

    auto regs = ResolveLayout(g.draft, g.panelW, g.panelH);
    SetBkMode(mem, TRANSPARENT);
    HGDIOBJ oldFont = SelectObject(mem, g.bold);
    for (size_t i = 0; i < regs.size(); i++)
    {
        const RECT& r = regs[i].rc;
        RECT c{ map.ToX(r.left), map.ToY(r.top), map.ToX(r.right), map.ToY(r.bottom) };
        const COLORREF* pal = g.dark ? kRegionColorsDark : kRegionColors;
        HBRUSH b = CreateSolidBrush(pal[i % std::size(kRegionColors)]);
        FillRect(mem, &c, b);
        DeleteObject(b);

        if (g.selRegion && regs[i].path == *g.selRegion)
        {
            HBRUSH a = CreateSolidBrush(AccentColor());
            RECT in = c;
            InflateRect(&in, -S(1), -S(1));
            for (int k = 0; k < S(3); k++)
            {
                FrameRect(mem, &in, a);
                InflateRect(&in, -1, -1);
            }
            DeleteObject(a);
        }

        wchar_t label[64];
        swprintf_s(label, L"%zu\n%d x %d", i + 1, r.right - r.left, r.bottom - r.top);
        SetTextColor(mem, g.dark ? RGB(0xF0, 0xF0, 0xF0) : RGB(0x20, 0x20, 0x20));
        RECT measure = c;
        DrawTextW(mem, label, -1, &measure, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
        RECT t = c;
        t.top = (c.top + c.bottom - (measure.bottom - measure.top)) / 2;
        DrawTextW(mem, label, -1, &t, DT_CENTER | DT_WORDBREAK | DT_NOCLIP);
    }
    SelectObject(mem, oldFont);

    // Split lines: thin dark/light, hovered/selected thick accent.
    auto list = ResolveSplitters(g.draft, g.panelW, g.panelH);
    for (int i = 0; i < (int)list.size(); i++)
    {
        auto& s = list[i];
        bool sel = g.selSplitter && g.selSplitter->parent == s.parent && g.selSplitter->index == s.index;
        bool hot = sel || i == g.hoverSplitter;
        int w = hot ? S(4) : S(2);
        HBRUSH b = CreateSolidBrush(hot ? AccentColor() : (g.dark ? RGB(0x90, 0x90, 0x90) : RGB(0x40, 0x40, 0x40)));
        RECT l;
        if (s.vertical)
        {
            int x = map.ToX(s.pos);
            l = { x - w / 2, map.ToY(s.line.top), x - w / 2 + w, map.ToY(s.line.bottom) };
        }
        else
        {
            int y = map.ToY(s.pos);
            l = { map.ToX(s.line.left), y - w / 2, map.ToX(s.line.right), y - w / 2 + w };
        }
        FillRect(mem, &l, b);
        DeleteObject(b);
    }

    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

LRESULT CALLBACK CanvasProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;
    case WM_KEYDOWN:
    {
        // Arrow keys move the selected split line (Shift = 1 px, otherwise 8 px), so the
        // layout does not need a steady mouse hand for its final adjustment.
        if (!g.selSplitter) break;
        int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 1 : 8;
        int pos = g.selSplitter->pos;
        switch (wp)
        {
        case VK_LEFT: if (g.selSplitter->vertical) pos -= step; break;
        case VK_RIGHT: if (g.selSplitter->vertical) pos += step; break;
        case VK_UP: if (!g.selSplitter->vertical) pos -= step; break;
        case VK_DOWN: if (!g.selSplitter->vertical) pos += step; break;
        default: return DefWindowProcW(wnd, msg, wp, lp);
        }
        pos = std::clamp(pos, g.selSplitter->lo, g.selSplitter->hi);
        if (pos != g.selSplitter->pos)
        {
            MoveSplitter(g.draft, *g.selSplitter, pos, g.panelW, g.panelH);
            RefreshSelectedSplitter();
            if (g.selSplitter) SetManualPos(g.selSplitter->pos);
            LayoutChanged();
        }
        return 0;
    }
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(wnd, &ps);
        PaintCanvas(wnd, dc);
        EndPaint(wnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_SETCURSOR:
    {
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(wnd, &pt);
        bool vertical = false;
        int hit = -1;
        if (g.dragging && g.selSplitter)
        {
            vertical = g.selSplitter->vertical;
        }
        else
        {
            hit = HitSplitter(wnd, pt.x, pt.y);
            if (hit >= 0) vertical = ResolveSplitters(g.draft, g.panelW, g.panelH)[hit].vertical;
        }
        SetCursor(LoadCursorW(nullptr, (g.dragging || hit >= 0) ? (vertical ? IDC_SIZEWE : IDC_SIZENS) : IDC_ARROW));
        return TRUE;
    }
    case WM_LBUTTONDOWN:
    {
        SetFocus(wnd);
        int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
        int hit = HitSplitter(wnd, mx, my);
        if (hit >= 0)
        {
            g.selSplitter = ResolveSplitters(g.draft, g.panelW, g.panelH)[hit];
            SetManualPos(g.selSplitter->pos);
            g.dragging = true;
            SetCapture(wnd);
        }
        else
        {
            auto map = MapFor(wnd);
            int px = map.FromX(mx), py = map.FromY(my);
            g.selRegion.reset();
            for (auto& r : ResolveLayout(g.draft, g.panelW, g.panelH))
                if (px >= r.rc.left && px < r.rc.right && py >= r.rc.top && py < r.rc.bottom) g.selRegion = r.path;
        }
        LayoutChanged();
        return 0;
    }
    case WM_MOUSEMOVE:
    {
        int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
        if (g.dragging && g.selSplitter)
        {
            auto map = MapFor(wnd);
            int pos = g.selSplitter->vertical ? map.FromX(mx) : map.FromY(my);
            if (!(GetKeyState(VK_SHIFT) & 0x8000)) pos = (pos + 4) / 8 * 8; // snap to 8 px; Shift = free
            pos = std::clamp(pos, g.selSplitter->lo, g.selSplitter->hi);
            if (pos != g.selSplitter->pos)
            {
                MoveSplitter(g.draft, *g.selSplitter, pos, g.panelW, g.panelH);
                RefreshSelectedSplitter();
                if (g.selSplitter) SetManualPos(g.selSplitter->pos);
                UpdateLayoutControls();
                InvalidateCanvas();
            }
            return 0;
        }
        int hit = HitSplitter(wnd, mx, my);
        if (hit != g.hoverSplitter)
        {
            g.hoverSplitter = hit;
            InvalidateCanvas();
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, wnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (g.hoverSplitter != -1)
        {
            g.hoverSplitter = -1;
            InvalidateCanvas();
        }
        return 0;
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
        if (g.dragging)
        {
            g.dragging = false;
            if (msg == WM_LBUTTONUP) ReleaseCapture();
            LayoutChanged();
        }
        return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

void OnPreset()
{
    int sel = (int)SendMessageW(Ctl(IDC_PRESET), CB_GETCURSEL, 0, 0);
    auto& presets = LayoutPresets();
    if (sel <= 0 || sel > (int)presets.size()) return;
    g.draft = presets[sel - 1].make(g.panelW, g.panelH);
    NormalizeLayout(g.draft, g.panelW, g.panelH);
    g.selRegion.reset();
    g.selSplitter.reset();
    LayoutChanged();
}

void OnEqualSplit()
{
    if (!g.selRegion) return;
    auto kind = SendMessageW(Ctl(IDC_EQUAL_DIR), CB_GETCURSEL, 0, 0) == 0 ? LayoutNode::Rows : LayoutNode::Cols;
    int parts = (int)SendMessageW(Ctl(IDC_EQUAL_N), CB_GETCURSEL, 0, 0) + 2;
    NodePath path = *g.selRegion;
    if (!SplitEqual(g.draft, path, kind, parts, g.panelW, g.panelH))
    {
        wchar_t msg[200];
        swprintf_s(msg, L"Cannot cut this region into %d parts: at most %d regions in total, each at least %d pixels.", parts, kMaxRegions, kMinRegionSize);
        MessageBoxW(g.wnd, msg, L"SplitDisplay", MB_ICONINFORMATION);
        return;
    }
    path.push_back(0); // select the first new piece so it can be cut further
    g.selRegion = path;
    g.selSplitter.reset();
    LayoutChanged();
}

void OnMerge()
{
    if (!g.selRegion || g.selRegion->empty()) return;
    NodePath parent(g.selRegion->begin(), g.selRegion->end() - 1);
    if (MergeParent(g.draft, *g.selRegion))
    {
        g.selRegion = parent;
        g.selSplitter.reset();
        NormalizeLayout(g.draft, g.panelW, g.panelH);
        LayoutChanged();
    }
}

void OnManualSet()
{
    if (!g.selSplitter) return;
    wchar_t text[32];
    GetWindowTextW(Ctl(IDC_MANUAL_POS), text, 32);
    MoveSplitter(g.draft, *g.selSplitter, _wtoi(text), g.panelW, g.panelH);
    RefreshSelectedSplitter();
    if (g.selSplitter) SetManualPos(g.selSplitter->pos);
    LayoutChanged();
}

// Fills the refresh-rate box for the picked display. Only meaningful for a display that is
// in the split list (the rate is a panel setting, applied to all of its split monitors).
void UpdateRefreshControl()
{
    HWND box = Ctl(IDC_REFRESH);
    SendMessageW(box, CB_RESETCONTENT, 0, 0);
    g.pickRatesMilli.clear();
    const MapItem* m = PickedItem();
    int idx = m ? ConfigIndex(g.panels, m->target) : -1;
    EnableWindow(box, idx >= 0 && !g.busy);
    if (!m || idx < 0) return;
    g.pickRatesMilli = SupportedRefreshRatesMilli(m->target);
    int current = g.panels[idx].refreshMilliHz ? g.panels[idx].refreshMilliHz : (int)lround(m->target.refreshHz * 1000);
    int sel = -1;
    for (size_t i = 0; i < g.pickRatesMilli.size(); i++)
    {
        SendMessageW(box, CB_ADDSTRING, 0, (LPARAM)(FormatHz(g.pickRatesMilli[i]) + L" Hz").c_str());
        if (std::abs(g.pickRatesMilli[i] - current) <= 100 && sel < 0) sel = (int)i;
    }
    if (sel >= 0) SendMessageW(box, CB_SETCURSEL, (WPARAM)sel, 0);
    EnableWindow(box, !g.pickRatesMilli.empty() && !g.busy);
}

void RestartIfRunning();
void UpdateStatus(bool rebuildMap);

void OnRefreshRate()
{
    const MapItem* m = PickedItem();
    int sel = (int)SendMessageW(Ctl(IDC_REFRESH), CB_GETCURSEL, 0, 0);
    if (!m || sel < 0 || sel >= (int)g.pickRatesMilli.size()) return;
    int milliHz = g.pickRatesMilli[sel];
    auto panels = LoadPanels();
    int idx = ConfigIndex(panels, m->target);
    if (idx < 0 || panels[idx].refreshMilliHz == milliHz) return;
    panels[idx].refreshMilliHz = milliHz;
    SavePanels(panels);
    g.panels = panels;
    Log(L"gui: refresh rate of '%s' set to %s Hz", m->target.friendlyName.c_str(), FormatHz(milliHz).c_str());
    RestartIfRunning(); // a non-running split picks the rate up at the next start anyway
    UpdateStatus(true);
}

// Fills the main-display box for the picked display: one of its split monitors can be the
// Windows primary display (where the taskbar's clock and notifications are). A panel setting
// like the refresh rate; the compositor updates it too when the primary is changed in Windows
// Settings, so the box is kept in step with config.ini.
void UpdatePrimaryControl()
{
    HWND box = Ctl(IDC_PRIMARY);
    if (SendMessageW(box, CB_GETDROPPEDSTATE, 0, 0)) return; // not while the list is open
    const MapItem* m = PickedItem();
    int idx = m ? ConfigIndex(g.panels, m->target) : -1;
    int regions = 0;
    if (idx >= 0)
    {
        LayoutNode n;
        regions = CountRegions(ParseLayout(g.panels[idx].layout, n) ? n : DefaultLayout(g.panelW, g.panelH));
    }
    int count = idx >= 0 ? regions + 1 : 0;
    if ((int)SendMessageW(box, CB_GETCOUNT, 0, 0) != count)
    {
        SendMessageW(box, CB_RESETCONTENT, 0, 0);
        if (count) SendMessageW(box, CB_ADDSTRING, 0, (LPARAM)L"Chosen by Windows");
        for (int i = 1; i <= regions; i++) SendMessageW(box, CB_ADDSTRING, 0, (LPARAM)(L"Split " + std::to_wstring(i)).c_str());
    }
    int want = idx < 0 ? -1 : g.panels[idx].primary >= 1 && g.panels[idx].primary <= regions ? g.panels[idx].primary : 0;
    if ((int)SendMessageW(box, CB_GETCURSEL, 0, 0) != want) SendMessageW(box, CB_SETCURSEL, (WPARAM)want, 0);
    EnableWindow(box, idx >= 0 && !g.busy);
}

void OnPrimaryPiece()
{
    const MapItem* m = PickedItem();
    int sel = (int)SendMessageW(Ctl(IDC_PRIMARY), CB_GETCURSEL, 0, 0);
    if (!m || sel < 0) return;
    auto panels = LoadPanels();
    int idx = ConfigIndex(panels, m->target);
    if (idx < 0 || panels[idx].primary == sel) return;
    for (auto& c : panels) c.primary = 0; // a desktop has one primary display
    panels[idx].primary = sel;
    if (!SavePanels(panels))
    {
        MessageBoxW(g.wnd, L"Could not save config.ini. Check write access to the SplitDisplay folder under ProgramData.", L"SplitDisplay", MB_ICONERROR);
    }
    else
    {
        Log(L"gui: main display of '%s' set to %s", m->target.friendlyName.c_str(), sel ? (L"split monitor " + std::to_wstring(sel)).c_str() : L"Windows' choice");
        RestartIfRunning(); // the desktop is arranged when a session starts
    }
    UpdateStatus(true);
}

#pragma endregion

void UpdateTrayTip();

void UpdateStatus(bool rebuildMap)
{
    g.statusTick = GetTickCount64();
    wchar_t buf[256];
    SharedView shm;
    bool driver = shm.OpenReadOnly() || shm.Open();
    bool olderDriver = !driver && SharedView::IsOlderVersionLoaded();
    bool installedCurrent = driver && IsInstalledAndCurrent();
    SetWindowTextW(Ctl(IDC_DRIVER),
        driver      ? L"Installed and loaded"
      : olderDriver ? L"Outdated driver loaded"
                    : L"Not loaded");

    g.panels = LoadPanels();
    const auto& panels = g.panels;
    int splitPanels = GetPrivateProfileIntW(L"Runtime", L"panels", 0, RuntimePath().c_str());

    g.running = IsRunning();
    g.splitActive = splitPanels > 0 && IsTargetActive(L"Split 1");
    g.problem = !driver;
    if (panels.empty())
    {
        swprintf_s(buf, L"No display selected: click one below");
    }
    else if (g.splitActive)
    {
        SdConfig cfg{};
        if (driver) SdReadConfig(shm.get(), cfg);
        swprintf_s(buf, L"%d of %zu selected display%s split into %u monitors", splitPanels, panels.size(), panels.size() == 1 ? L"" : L"s",
            driver ? cfg.count : 0);
    }
    else if (panels.size() == 1)
    {
        auto t = FindTarget(panels[0]);
        if (t && t->active) swprintf_s(buf, L"%s: %ux%u @ %.0f Hz, one display", panels[0].name.c_str(), t->width, t->height, t->refreshHz);
        else swprintf_s(buf, L"'%s' is not connected", panels[0].name.c_str());
    }
    else
    {
        swprintf_s(buf, L"%zu displays selected, not split", panels.size());
    }
    SetWindowTextW(Ctl(IDC_DISPLAY), buf);

    const wchar_t* split = g.splitActive ? L"Active"
                         : g.running    ? L"Running, waiting for the display"
                                        : L"Off";
    SetWindowTextW(Ctl(IDC_SPLIT), split);

    SetWindowTextW(Ctl(IDC_INSTALL), (!driver || !installedCurrent) ? L"Install now" : L"Reinstall");
    SetWindowTextW(Ctl(IDC_UPDATE), g.updateInfo.hasUpdate ? (L"Upgrade " + g.updateInfo.tag).c_str() : L"Check update");
    EnableWindow(Ctl(IDC_START), !g.busy && driver && !g.running);
    EnableWindow(Ctl(IDC_STOP), !g.busy && g.running);
    EnableWindow(Ctl(IDC_INSTALL), !g.busy);
    EnableWindow(Ctl(IDC_INSTALL_NOW), !g.busy);
    ShowInstallNow();
    EnableWindow(Ctl(IDC_UPDATE), !g.busy && !g.checkingUpdate);
    EnableWindow(Ctl(IDC_TEST), !g.busy && driver && !g.running);
    EnableWindow(Ctl(IDC_REVERT), !g.busy);
    wchar_t pfUninst[MAX_PATH] = {};
    ExpandEnvironmentStringsW(L"%ProgramFiles%\\SplitDisplay\\Uninstall.cmd", pfUninst, MAX_PATH);
    bool hasUninst = GetFileAttributesW((ExeDir() + L"\\Uninstall.cmd").c_str()) != INVALID_FILE_ATTRIBUTES ||
                     GetFileAttributesW(pfUninst) != INVALID_FILE_ATTRIBUTES;
    EnableWindow(Ctl(IDC_UNINSTALL), !g.busy && hasUninst);
    // The map costs a full display enumeration (CCD + a DisplayManager creation); the 1 s
    // timer only needs state text, so the map follows display-change events and a slow
    // background tick instead of every status refresh.
    if (rebuildMap) RefreshMap();
    UpdatePrimaryControl();
    UpdateLayoutControls();
    UpdateTrayTip();
}

void UpdateStatus() { UpdateStatus(true); }

// Hidden in the tray the window does not poll (see WM_WINDOWPOSCHANGED): the status is brought
// up to date when someone is about to look at it.
void RefreshIfStale(bool rebuildMap)
{
    if (g.busy || g.dragging || GetTickCount64() - g.statusTick < 1000) return;
    UpdateStatus(rebuildMap);
}

void StartCompositor()
{
    // When installed, the "SplitDisplay" scheduled task is registered to run elevated:
    // starting it through Task Scheduler needs no UAC prompt.
    if (IsInstalledAndCurrent() && StartAutostartTask())
    {
        for (int i = 0; i < 40 && !IsRunning(); i++) Sleep(50);
        if (IsRunning()) return;
    }
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" run";
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &si, &pi) ||
        CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &si, &pi))
    {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    else
    {
        Log(L"gui: failed to start compositor %lu", GetLastError());
    }
}

// Signals a running compositor and waits until it has restored the display and exited.
void StopCompositor()
{
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, kStopEventName);
    if (!e) return;
    SetEvent(e);
    CloseHandle(e);
    Log(L"gui: stop requested"); // every stop path leaves a trace in the log
    for (int i = 0; i < 300 && IsRunning(); i++) Sleep(100);
}

// Starts this exe with arguments. Returns the process handle for the caller to close, or null.
HANDLE StartSelf(const std::wstring& args)
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" " + args;
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return nullptr;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

// Runs this exe with arguments and waits; returns its exit code (-1 if it could not start).
// Commands that need elevation relaunch themselves elevated inside the child, which waits
// for the elevated twin, so the code that comes back is the real result.
int RunSelfAndWait(const std::wstring& args)
{
    HANDLE process = StartSelf(args);
    if (!process) return -1;
    WaitForSingleObject(process, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process, &code);
    CloseHandle(process);
    return (int)code;
}

#pragma region Tray icon

void AddTray()
{
    NOTIFYICONDATAW nid{ sizeof(nid) };
    nid.hWnd = g.wnd;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    if (!nid.hIcon) nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nid.szTip, L"SplitDisplay");
    g.trayAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    if (g.trayAdded)
    {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
}

void RemoveTray()
{
    if (!g.trayAdded) return;
    NOTIFYICONDATAW nid{ sizeof(nid) };
    nid.hWnd = g.wnd;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g.trayAdded = false;
}

void UpdateTrayTip()
{
    if (!g.trayAdded) return;
    std::wstring tip = L"SplitDisplay - ";
    tip += g.splitActive ? L"split active" : g.running ? L"running, waiting for the display" : L"off";
    if (tip == g.trayTip) return;
    g.trayTip = tip;
    NOTIFYICONDATAW nid{ sizeof(nid) };
    nid.hWnd = g.wnd;
    nid.uID = 1;
    nid.uFlags = NIF_TIP;
    wcscpy_s(nid.szTip, tip.c_str());
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void ShowSettingsWindow()
{
    ShowWindow(g.wnd, SW_SHOW);
    ShowWindow(g.wnd, SW_RESTORE);
    SetForegroundWindow(g.wnd);
}

void TrayMenu()
{
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN, L"Open settings");
    AppendMenuW(menu, MF_STRING | (g.running || g.busy ? MF_GRAYED : 0), IDM_TRAY_START, L"Start split");
    AppendMenuW(menu, MF_STRING | (!g.running || g.busy ? MF_GRAYED : 0), IDM_TRAY_STOP, L"Stop split");
    if (g.updateInfo.hasUpdate)
        AppendMenuW(menu, MF_STRING | (g.busy ? MF_GRAYED : 0), IDM_TRAY_UPGRADE, (L"Upgrade to " + g.updateInfo.tag).c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_EXIT, L"Exit");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g.wnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, g.wnd, nullptr);
    DestroyMenu(menu);
}

#pragma endregion

// Runs slow work off the UI thread with the buttons disabled.
template <class F>
void Busy(F&& work)
{
    g.busy = true;
    UpdateStatus();
    UpdateAdvancedOptions();
    std::thread([work = std::forward<F>(work)] {
        work();
        PostMessageW(g.wnd, WM_APP_BUSY_DONE, 0, 0);
    }).detach();
}

void SetProgressText(const std::wstring& msg)
{
    {
        std::lock_guard lk(g.progressMutex);
        g.progressText = msg;
    }
    if (g.wnd) PostMessageW(g.wnd, WM_APP_PROGRESS_TEXT, 0, 0);
}

void StartUpdateCheck(bool manual, bool promptUpgrade)
{
    if (g.checkingUpdate) return;
    g.checkingUpdate = true;
    g.manualUpdateCheck = manual;
    g.promptOnUpdateFound = promptUpgrade;
    if (manual) SetWindowTextW(Ctl(IDC_UPDATE_INFO), L"Checking GitHub Releases for updates...");
    EnableWindow(Ctl(IDC_UPDATE), FALSE);
    std::thread([] {
        UpdateInfo info = CheckForGitHubUpdate();
        {
            std::lock_guard lk(g.progressMutex);
            g.updateInfo = std::move(info);
        }
        if (g.wnd) PostMessageW(g.wnd, WM_APP_UPDATE_DONE, 0, 0);
    }).detach();
}

void OnInstallLocal()
{
    if (g.busy) return;
    Busy([] {
        std::wstring err;
        bool ok = RunLocalInstall([](const std::wstring& s) { SetProgressText(s); }, err);
        std::lock_guard lk(g.progressMutex);
        g.installError = ok ? L"" : err;
        if (ok && g.wnd) PostMessageW(g.wnd, WM_APP_INSTALLER_LAUNCHED, 0, 0);
    });
}

void PerformGitHubUpgrade(const UpdateInfo& rel)
{
    if (g.busy) return;
    Busy([rel] {
        std::wstring err;
        bool ok = RunGitHubUpgrade(rel, [](const std::wstring& s) { SetProgressText(s); }, err);
        std::lock_guard lk(g.progressMutex);
        g.installError = ok ? L"" : err;
        if (ok && g.wnd) PostMessageW(g.wnd, WM_APP_INSTALLER_LAUNCHED, 0, 0);
    });
}

void OnCheckOrUpgrade()
{
    if (g.busy || g.checkingUpdate) return;
    if (g.updateInfo.hasUpdate)
    {
        PerformGitHubUpgrade(g.updateInfo);
        return;
    }
    StartUpdateCheck(true, true);
}

void RestartIfRunning()
{
    if (!IsRunning()) return;
    Busy([] {
        StopCompositor();
        StartCompositor();
        Sleep(1500);
    });
}

// Adds the picked display to the split list (with the layout in the editor) or removes it.
void OnPick()
{
    const MapItem* m = PickedItem();
    if (!m) return;
    auto panels = LoadPanels();
    int idx = ConfigIndex(panels, m->target);
    if (idx >= 0)
    {
        panels.erase(panels.begin() + idx);
        Log(L"gui: stop splitting '%s'", m->target.friendlyName.c_str());
    }
    else
    {
        NormalizeLayout(g.draft, g.panelW, g.panelH);
        PanelConfig c = ConfigFor(m->target);
        c.layout = SerializeLayout(g.draft);
        panels.push_back(c);
        Log(L"gui: split '%s' with %s", m->target.friendlyName.c_str(), c.layout.c_str());
    }
    if (!SavePanels(panels)) MessageBoxW(g.wnd, L"Could not save config.ini. Check write access to the SplitDisplay folder under ProgramData.", L"SplitDisplay", MB_ICONERROR);
    LoadDraftFromConfig();
    RestartIfRunning();
    UpdateStatus();
}

// Saves the editor's layout for the picked display (adding it to the split list if needed).
void OnApplyLayout()
{
    const MapItem* m = PickedItem();
    if (!m) return;
    NormalizeLayout(g.draft, g.panelW, g.panelH);
    g.applied = SerializeLayout(g.draft);
    auto panels = LoadPanels();
    int idx = ConfigIndex(panels, m->target);
    if (idx < 0)
    {
        panels.push_back(ConfigFor(m->target));
        idx = (int)panels.size() - 1;
    }
    panels[idx].layout = g.applied;
    if (panels[idx].primary > CountRegions(g.draft)) panels[idx].primary = 0; // that split monitor is gone
    if (!SavePanels(panels))
    {
        MessageBoxW(g.wnd, L"Could not save config.ini. Check write access to the SplitDisplay folder under ProgramData.", L"SplitDisplay", MB_ICONERROR);
        return;
    }
    Log(L"gui: layout of '%s' set to %s", m->target.friendlyName.c_str(), g.applied.c_str());
    RestartIfRunning();
    UpdateStatus();
}

void OnUninstall()
{
    if (MessageBoxW(g.wnd, L"Remove SplitDisplay, its driver and its certificate, and restore the display?", L"Uninstall SplitDisplay",
            MB_OKCANCEL | MB_ICONQUESTION) != IDOK)
        return;
    std::wstring cmd = ExeDir() + L"\\Uninstall.cmd";
    std::wstring dir = ExeDir();
    if (GetFileAttributesW(cmd.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        wchar_t pf[MAX_PATH] = {};
        ExpandEnvironmentStringsW(L"%ProgramFiles%\\SplitDisplay", pf, MAX_PATH);
        dir = pf;
        cmd = dir + L"\\Uninstall.cmd";
    }
    g.exiting = true;
    ShellExecuteW(nullptr, L"open", cmd.c_str(), nullptr, dir.c_str(), SW_SHOWNORMAL);
    DestroyWindow(g.wnd);
}

void InitLayoutControls()
{
    HWND preset = Ctl(IDC_PRESET);
    SendMessageW(preset, CB_ADDSTRING, 0, (LPARAM)L"Presets...");
    for (auto& p : LayoutPresets()) SendMessageW(preset, CB_ADDSTRING, 0, (LPARAM)p.name);
    SendMessageW(preset, CB_SETCURSEL, 0, 0);

    HWND dir = Ctl(IDC_EQUAL_DIR);
    SendMessageW(dir, CB_ADDSTRING, 0, (LPARAM)L"Rows (top / bottom)");
    SendMessageW(dir, CB_ADDSTRING, 0, (LPARAM)L"Columns (left / right)");
    SendMessageW(dir, CB_SETCURSEL, 0, 0);

    HWND n = Ctl(IDC_EQUAL_N);
    for (int i = 2; i <= kMaxRegions; i++) SendMessageW(n, CB_ADDSTRING, 0, (LPARAM)std::to_wstring(i).c_str());
    SendMessageW(n, CB_SETCURSEL, 0, 0);
}

LRESULT CALLBACK WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_CREATE:
    {
        g.wnd = wnd;
        g.dpi = GetDpiForWindow(wnd);
        for (auto& it : kItems)
            CreateWindowExW(0, it.cls, it.text, WS_CHILD | WS_VISIBLE | it.style, 0, 0, 10, 10, wnd, (HMENU)(INT_PTR)it.id, nullptr, nullptr);
        SetWindowTextW(Ctl(IDC_VERSION), L"v" _CRT_WIDE(SPLITDISPLAY_VERSION));
        SetWindowTextW(Ctl(IDC_FILES_PATH), DataDir().c_str());
        CreateTips();
        Layout();
        ShowTab(kTabDisplays);
        ApplyTheme();
        InitLayoutControls();
        LoadDraftFromConfig();
        UpdateAutostart();
        UpdateAdvancedOptions();
        AddTray();
        UpdateStatus();
        StartUpdateCheck(false, false);
        SetTimer(wnd, kUpdateTimer, 6 * 60 * 60 * 1000, nullptr);
        return 0;
    }
    case WM_WINDOWPOSCHANGED:
    {
        // The status timer runs only while the window is on screen. Closed to the tray, the process
        // sleeps: display and device changes still arrive as messages, and the tray icon refreshes
        // the status when it is touched.
        UINT flags = ((WINDOWPOS*)lp)->flags;
        if (flags & SWP_SHOWWINDOW)
        {
            SetTimer(wnd, kTimer, 1000, nullptr);
            RefreshIfStale(true);
        }
        else if (flags & SWP_HIDEWINDOW)
        {
            KillTimer(wnd, kTimer);
        }
        break;
    }
    case WM_DPICHANGED:
    {
        g.dpi = HIWORD(wp);
        auto* r = (RECT*)lp;
        SetWindowPos(wnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
        InvalidateCanvas();
        return 0;
    }
    case WM_TIMER:
        if (g.busy || g.dragging) return 0;
        if (wp == kUpdateTimer) StartUpdateCheck(false, false);
        else UpdateStatus(++g.tick % 5 == 0);
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_DEVICECHANGE:
        if (!g.busy && !g.dragging) UpdateStatus(true);
        return 0;
    case WM_SETTINGCHANGE:
        if (lp && wcscmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0) ApplyTheme();
        return 0;
    case WM_SETCURSOR:
        if ((HWND)wp == Ctl(IDC_LINK) || (HWND)wp == Ctl(IDC_AUTOSTART_L))
        {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;
    case WM_APP_TRAY:
        // Any contact with the icon (hovering for the tooltip included) while the window is hidden.
        if (!IsWindowVisible(wnd)) RefreshIfStale(false);
        switch (LOWORD(lp))
        {
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case NIN_BALLOONUSERCLICK: ShowSettingsWindow(); break;
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU: TrayMenu(); break;
        }
        return 0;
    case WM_CLOSE:
        if (!g.exiting && g.trayAdded)
        {
            ShowWindow(wnd, SW_HIDE);
            if (!g.trayTipShown)
            {
                g.trayTipShown = true;
                NOTIFYICONDATAW nid{ sizeof(nid) };
                nid.hWnd = g.wnd;
                nid.uID = 1;
                nid.uFlags = NIF_INFO;
                nid.dwInfoFlags = NIIF_INFO;
                wcscpy_s(nid.szInfoTitle, L"SplitDisplay");
                wcscpy_s(nid.szInfo, L"Still available from the tray icon. The split itself keeps running independently.");
                Shell_NotifyIconW(NIM_MODIFY, &nid);
            }
            return 0;
        }
        return DefWindowProcW(wnd, msg, wp, lp);
    case WM_APP_PROGRESS_TEXT:
    {
        std::wstring text;
        {
            std::lock_guard lk(g.progressMutex);
            text = g.progressText;
        }
        SetWindowTextW(Ctl(IDC_UPDATE_INFO), text.c_str());
        return 0;
    }
    case WM_APP_INSTALLER_LAUNCHED:
        // Exit so the elevated installer can replace splitdisplay.exe cleanly and reopen it.
        g.exiting = true;
        DestroyWindow(wnd);
        return 0;
    case WM_APP_UPDATE_DONE:
    {
        g.checkingUpdate = false;
        UpdateInfo info;
        {
            std::lock_guard lk(g.progressMutex);
            info = g.updateInfo;
        }
        UpdateStatus(false);
        if (info.ok && info.hasUpdate)
        {
            std::wstring banner = (info.isMajorOrMinor ? L"Major update " : L"New release ") + info.tag +
                                  L" is available on GitHub: 'Upgrade " + info.tag + L"' on the General tab installs it.";
            SetWindowTextW(Ctl(IDC_UPDATE_INFO), banner.c_str());
            if (g.promptOnUpdateFound)
            {
                g.promptOnUpdateFound = false;
                std::wstring q = L"SplitDisplay " + info.tag + L" is available on GitHub.\n\nDownload and upgrade now?";
                if (MessageBoxW(wnd, q.c_str(), L"SplitDisplay Update", MB_YESNO | MB_ICONINFORMATION) == IDYES)
                    PerformGitHubUpgrade(info);
            }
            else if (info.isMajorOrMinor && g.notifiedUpdateTag != info.tag && g.trayAdded && !IsWindowVisible(wnd))
            {
                g.notifiedUpdateTag = info.tag;
                NOTIFYICONDATAW nid{ sizeof(nid) };
                nid.hWnd = g.wnd;
                nid.uID = 1;
                nid.uFlags = NIF_INFO;
                nid.dwInfoFlags = NIIF_INFO;
                wcscpy_s(nid.szInfoTitle, L"SplitDisplay update available");
                swprintf_s(nid.szInfo, L"Version %s is available. Open Settings to upgrade in one click.", info.tag.c_str());
                Shell_NotifyIconW(NIM_MODIFY, &nid);
            }
        }
        else if (g.manualUpdateCheck)
        {
            g.manualUpdateCheck = false;
            g.promptOnUpdateFound = false;
            if (!info.ok)
                SetWindowTextW(Ctl(IDC_UPDATE_INFO), (L"Update check failed: " + info.error).c_str());
            else
                SetWindowTextW(Ctl(IDC_UPDATE_INFO), L"You are on the latest release (v" _CRT_WIDE(SPLITDISPLAY_VERSION) L").");
        }
        else if (g.problem)
        {
            SetWindowTextW(Ctl(IDC_UPDATE_INFO), L"Click 'Install now' on the Displays tab to sign and install the virtual display driver.");
        }
        return 0;
    }
    case WM_APP_BUSY_DONE:
    {
        g.busy = false;
        std::wstring err;
        {
            std::lock_guard lk(g.progressMutex);
            err = std::move(g.installError);
            g.installError.clear();
        }
        if (!err.empty())
        {
            SetWindowTextW(Ctl(IDC_UPDATE_INFO), err.c_str());
            MessageBoxW(wnd, err.c_str(), L"SplitDisplay", MB_ICONWARNING);
        }
        if (g.autostartFailed)
        {
            g.autostartFailed = false;
            MessageBoxW(wnd, L"Could not change the logon task. See the log for details.", L"SplitDisplay", MB_ICONWARNING);
        }
        UpdateAutostart();
        UpdateAdvancedOptions();
        UpdateStatus();
        return 0;
    }
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    {
        HDC dc = (HDC)wp;
        SetBkColor(dc, InputBgColor());
        SetTextColor(dc, TextColor());
        return (LRESULT)(g.inputBrush ? g.inputBrush : GetSysColorBrush(COLOR_WINDOW));
    }
    case WM_CTLCOLORBTN:
    {
        HDC dc = (HDC)wp;
        SetBkColor(dc, BgColor());
        SetTextColor(dc, TextColor());
        return (LRESULT)(g.bgBrush ? g.bgBrush : GetSysColorBrush(COLOR_WINDOW));
    }
    case WM_CTLCOLORSTATIC:
    {
        HDC dc = (HDC)wp;
        int id = GetDlgCtrlID((HWND)lp);
        if (id == IDC_MANUAL_POS)
        {
            SetBkColor(dc, InputBgColor());
            SetTextColor(dc, MutedTextColor());
            return (LRESULT)(g.inputBrush ? g.inputBrush : GetSysColorBrush(COLOR_WINDOW));
        }
        SetBkColor(dc, BgColor());
        SetTextColor(dc, TextColor());
        if (id == IDC_SPLIT)
            SetTextColor(dc, g.splitActive ? (g.dark ? RGB(0x6C, 0xC8, 0x6C) : RGB(0x10, 0x7C, 0x10)) : TextColor());
        else if (id == IDC_DRIVER)
            SetTextColor(dc, g.problem ? (g.dark ? RGB(0xFF, 0x6B, 0x6B) : RGB(0xC4, 0x2B, 0x1C)) : TextColor());
        else if (id == IDC_LINK)
            SetTextColor(dc, AccentColor());
        else if (id == IDC_UPDATE_INFO && g.updateInfo.hasUpdate)
            SetTextColor(dc, AccentColor());
        else if (IsMutedText(id))
            SetTextColor(dc, MutedTextColor());
        else if (id == IDC_AUTOSTART_L && !IsWindowEnabled(Ctl(IDC_AUTOSTART)))
            SetTextColor(dc, MutedTextColor());
        return (LRESULT)(g.bgBrush ? g.bgBrush : GetSysColorBrush(COLOR_WINDOW));
    }
    case WM_DRAWITEM:
    {
        auto* di = (DRAWITEMSTRUCT*)lp;
        if (di->CtlID == IDC_TAB_LINE || di->CtlID == IDC_FOOT_LINE)
        {
            HBRUSH line = CreateSolidBrush(g.dark ? RGB(0x40, 0x40, 0x40) : RGB(0xD9, 0xD9, 0xD9));
            FillRect(di->hDC, &di->rcItem, line);
            DeleteObject(line);
        }
        else
        {
            DrawTab(*di);
        }
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp))
        {
        case IDC_TAB_DISPLAYS:
        case IDC_TAB_GENERAL:
        case IDC_TAB_ADVANCED:
        case IDC_TAB_DEBUG: ShowTab(LOWORD(wp) - IDC_TAB_DISPLAYS); break;
        case IDC_PICK: OnPick(); break;
        case IDC_START:
            Busy([] {
                StartCompositor();
                for (int i = 0; i < 600 && !IsRunning(); i++) Sleep(50);
            });
            break;
        case IDC_STOP: Busy([] { StopCompositor(); }); break;
        case IDC_AUTOSTART_L:
            if (IsWindowEnabled(Ctl(IDC_AUTOSTART))) SendMessageW(Ctl(IDC_AUTOSTART), BM_CLICK, 0, 0);
            break;
        case IDC_AUTOSTART:
        {
            // Creating the task needs elevation; the child process relaunches itself
            // elevated, so the settings window (and this click) stays unprivileged.
            bool on = Button_GetCheck(Ctl(IDC_AUTOSTART)) == BST_CHECKED;
            Busy([on] { g.autostartFailed = RunSelfAndWait(on ? L"autostart on" : L"autostart off") != 0; });
            break;
        }
        case IDC_NO_TEARING:
        case IDC_COMPAT:
        case IDC_STATS: OnCheckOption(LOWORD(wp)); break;
        case IDC_MODE:
            if (HIWORD(wp) == CBN_SELCHANGE) OnMode();
            break;
        case IDC_CURSOR_RATE:
            if (HIWORD(wp) == CBN_SELCHANGE) OnCursorRate();
            break;
        case IDC_INSTALL:
        case IDC_INSTALL_NOW: OnInstallLocal(); break;
        case IDC_UPDATE: OnCheckOrUpgrade(); break;
        case IDC_LINK:
            ShellExecuteW(nullptr, L"open", L"https://github.com/Haku0002/SplitDisplay", nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case IDC_REFRESH:
            if (HIWORD(wp) == CBN_SELCHANGE) OnRefreshRate();
            break;
        case IDC_PRIMARY:
            if (HIWORD(wp) == CBN_SELCHANGE) OnPrimaryPiece();
            break;
        case IDM_TRAY_OPEN: ShowSettingsWindow(); break;
        case IDM_TRAY_START: SendMessageW(Ctl(IDC_START), BM_CLICK, 0, 0); break;
        case IDM_TRAY_STOP: SendMessageW(Ctl(IDC_STOP), BM_CLICK, 0, 0); break;
        case IDM_TRAY_UPGRADE:
            ShowSettingsWindow();
            OnCheckOrUpgrade();
            break;
        case IDM_TRAY_EXIT:
            g.exiting = true;
            DestroyWindow(wnd);
            break;
        case IDC_LOGS: ShellExecuteW(nullptr, L"open", DataDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        case IDC_CONFIG:
            // Before anything was saved there is no config.ini: show the folder it will be in.
            if ((INT_PTR)ShellExecuteW(nullptr, L"open", (DataDir() + L"\\config.ini").c_str(), nullptr, nullptr, SW_SHOWNORMAL) <= 32)
                ShellExecuteW(nullptr, L"open", DataDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case IDC_TEST:
            // Not waited for: "run" relaunches itself elevated, and that instance restores the
            // displays by itself when its time is up.
            Busy([] {
                if (HANDLE process = StartSelf(L"run --test 30")) CloseHandle(process);
                for (int i = 0; i < 600 && !IsRunning(); i++) Sleep(50);
            });
            break;
        case IDC_REVERT:
            Busy([] {
                StopCompositor();
                RunSelfAndWait(L"revert");
            });
            break;
        case IDC_UNINSTALL: OnUninstall(); break;
        case IDC_PRESET:
            if (HIWORD(wp) == CBN_SELCHANGE) OnPreset();
            break;
        case IDC_EQUAL_GO: OnEqualSplit(); break;
        case IDC_MERGE: OnMerge(); break;
        case IDC_MANUAL_SET: OnManualSet(); break;
        case IDC_LAYOUT_APPLY: OnApplyLayout(); break;
        case IDC_LAYOUT_DISCARD: LoadDraftFromConfig(); break;
        }
        return 0;
    case WM_DESTROY:
        RemoveTray();
        KillTimer(wnd, kTimer);
        KillTimer(wnd, kUpdateTimer);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}
} // namespace

int RunGui()
{
    HANDLE single = CreateMutexW(nullptr, TRUE, kGuiMutexName);
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        if (HWND w = FindWindowW(kGuiWindowClass, nullptr))
        {
            ShowWindow(w, SW_SHOW);
            ShowWindow(w, SW_RESTORE);
            SetForegroundWindow(w);
        }
        return 0;
    }

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES | ICC_LINK_CLASS | ICC_TAB_CLASSES }; // tab classes: the tooltip control
    InitCommonControlsEx(&icc);

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW cc{ sizeof(cc) };
    cc.style = CS_HREDRAW | CS_VREDRAW;
    cc.lpfnWndProc = CanvasProc;
    cc.hInstance = inst;
    cc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cc.lpszClassName = kCanvasClass;
    RegisterClassExW(&cc);
    cc.lpfnWndProc = MapProc;
    cc.lpszClassName = kMapClass;
    RegisterClassExW(&cc);

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.lpszClassName = kGuiWindowClass;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);

    // Size the window for the DPI of the monitor it will open on.
    POINT pt{};
    GetCursorPos(&pt);
    UINT dpiX = 96, dpiY = 96;
    GetDpiForMonitor(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
    g.dpi = dpiX;
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r{ 0, 0, S(kClientW), S(kClientH) };
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, g.dpi);
    HWND wnd = CreateWindowExW(0, kGuiWindowClass, L"SplitDisplay", style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
        nullptr, nullptr, inst, nullptr);
    ShowWindow(wnd, SW_SHOWNORMAL);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        // Ctrl+Tab and Ctrl+Shift+Tab go through the tabs, as in a property sheet.
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_TAB && (GetKeyState(VK_CONTROL) & 0x8000) && (msg.hwnd == wnd || IsChild(wnd, msg.hwnd)))
        {
            NextTab((GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1);
            continue;
        }
        if (IsDialogMessageW(wnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CloseHandle(single);
    return 0;
}

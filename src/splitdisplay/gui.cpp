// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

// Settings window, shown when splitdisplay.exe is started without arguments.
//
// Four tabs under the title:
//   Displays  status, the displays to split, start/stop, and the layout editor. What is changed
//             there (which displays are split, layout, refresh rate, main display) is a draft for
//             each display; "Apply" saves all of them and restarts a running split once.
//   General   start at sign-in, updates, install / uninstall.
//   Advanced  the display method and the window-mode options of config.ini.
//   Debug     logs, frame statistics, a timed test split, restoring the displays.
// The line at the bottom (install / update progress and notices) is on every tab. What an option
// does is a tooltip (kTips), not text in the window.
//
// The window can be resized. A tab is a set of cards (kLayout) in a scrolling pane: they stand side by
// side while the window is wide enough and go underneath each other when it is not (card_flow.h). On the
// Displays tab, start / stop and apply / discard stay in a bar under the pane, in reach however far it scrolls.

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
#include "card_flow.h"
#include "cursor_rate.h"
#include "layout.h"
#include "log.h"
#include "names.h"
#include "panel.h"
#include "panel_edit.h"
#include "session.h"
#include "shm.h"
#include "topology.h"
#include "updater.h"
#include "window_fit.h"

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
constexpr wchar_t kPaneClass[] = L"SplitDisplayPane";
constexpr UINT WM_APP_RELAYOUT = WM_APP + 6;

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

// What the Displays tab holds for one display: as config.ini has it, or as changed and not applied yet.
struct Draft
{
    bool split = false;         // in the split list
    std::wstring layout;        // SerializeLayout() text of the normalized layout
    int refreshMilliHz = 0;     // 0: Windows' setting
    int primary = 0;            // 1-based split monitor that is the main display; 0: Windows chooses
    bool primaryChosen = false; // the user picked `primary` here
};

struct Ui
{
    HWND wnd = nullptr;
    HWND pane = nullptr; // child of the window, parent of the controls of the tabs; scrolls
    HWND tips = nullptr; // the tooltip control
    HFONT font = nullptr, bold = nullptr, title = nullptr, smallFont = nullptr, linkFont = nullptr;
    UINT dpi = 96;        // of the layout: the monitor's, or less on a display too small for the window (FitWindow)
    bool fitting = false; // FitWindow is moving the window
    bool moving = false;  // the user is dragging or resizing the window
    bool sizing = false;  // resizing it
    bool minimized = false;
    int wantW = 0, wantH = 0;   // client size to return to when the display allows it,
    UINT wantDpi = 96;          // in pixels at this DPI
    bool userSized = false;     // the user chose that size; until then the height follows the content
    std::vector<RECT> cards;    // the cards of the current tab, in pane coordinates before scrolling
    std::vector<std::pair<int, RECT>> placed; // its controls, likewise
    int contentH = 0;           // height of all the cards
    int scrollY = 0;
    int previewPrimary = 0;     // the region marked as the main display in the layout preview, 1-based; 0: none
    bool relayout = false;      // WM_APP_RELAYOUT is on its way
    bool laidOutProblem = false; // g.problem when the cards were last laid out: it decides whether "Install now" has a place
    HBRUSH cardBrush = nullptr;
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

    // layout editor: the picked display's draft. `draft` is its layout as a tree, `edit` the rest.
    int panelW = 2560, panelH = 2880;
    LayoutNode draft;
    Draft edit;
    // The displays whose draft differs from config.ini, by device path. Apply saves them all.
    std::vector<std::pair<std::wstring, Draft>> drafts;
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
    int font; // 0 normal, 1 bold, 2 title, 3 small, 4 link
    int tab;  // enum Tab, or kEveryTab: the title, the tab strip and the line at the bottom
};

// The buttons of the bar under the pane on the Displays tab.
constexpr int kBarButtons[] = { IDC_START, IDC_STOP, IDC_LAYOUT_DISCARD, IDC_LAYOUT_APPLY };

// In tab order. Where each one goes: kLayout for the cards of the tabs, Layout() for the rest.
const Item kItems[] = {
    { IDC_TITLE, WC_STATIC, L"SplitDisplay", SS_LEFT, 2, kEveryTab },
    { IDC_VERSION, WC_STATIC, L"", SS_RIGHT, 3, kEveryTab },
    { IDC_TAB_DISPLAYS, WC_BUTTON, L"Displays", BS_OWNERDRAW | WS_TABSTOP, 0, kEveryTab },
    { IDC_TAB_GENERAL, WC_BUTTON, L"General", BS_OWNERDRAW | WS_TABSTOP, 0, kEveryTab },
    { IDC_TAB_ADVANCED, WC_BUTTON, L"Advanced", BS_OWNERDRAW | WS_TABSTOP, 0, kEveryTab },
    { IDC_TAB_DEBUG, WC_BUTTON, L"Debug", BS_OWNERDRAW | WS_TABSTOP, 0, kEveryTab },
    { IDC_TAB_LINE, WC_STATIC, L"", SS_OWNERDRAW, 0, kEveryTab },

    { IDC_DRIVER_L, WC_STATIC, L"Driver", SS_LEFT, 1, kTabDisplays },
    { IDC_DRIVER, WC_STATIC, L"", SS_LEFT, 0, kTabDisplays },
    { IDC_INSTALL_NOW, WC_BUTTON, L"Install now", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDisplays },
    { IDC_DISPLAY_L, WC_STATIC, L"Display", SS_LEFT, 1, kTabDisplays },
    { IDC_DISPLAY, WC_STATIC, L"", SS_LEFT, 0, kTabDisplays },
    { IDC_SPLIT_L, WC_STATIC, L"Split", SS_LEFT, 1, kTabDisplays },
    { IDC_SPLIT, WC_STATIC, L"", SS_LEFT, 0, kTabDisplays },
    { IDC_DISPLAYS_L, WC_STATIC, L"Displays: click one to choose and edit it", SS_LEFT, 1, kTabDisplays },
    { IDC_MAP, kMapClass, L"", WS_TABSTOP, 0, kTabDisplays },
    { IDC_PICK_INFO, WC_STATIC, L"", SS_LEFT, 0, kTabDisplays },
    { IDC_PICK, WC_BUTTON, L"Split this display", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDisplays },
    { IDC_REFRESH_L, WC_STATIC, L"Refresh rate", SS_LEFT, 1, kTabDisplays },
    { IDC_REFRESH, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, kTabDisplays },
    { IDC_PRIMARY_L, WC_STATIC, L"Main display", SS_LEFT, 1, kTabDisplays },
    { IDC_PRIMARY, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, kTabDisplays },
    { IDC_HINT, WC_STATIC, L"Emergency exit while split: Ctrl+Alt+Shift+F12", SS_LEFT, 3, kTabDisplays },

    { IDC_LAYOUT_L, WC_STATIC, L"Layout", SS_LEFT, 1, kTabDisplays },
    { IDC_PRESET, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, kTabDisplays },
    { IDC_CANVAS, kCanvasClass, L"", WS_TABSTOP, 0, kTabDisplays },

    { IDC_SEL, WC_STATIC, L"", SS_LEFT, 0, kTabDisplays },
    { IDC_EQUAL_L, WC_STATIC, L"Equal split", SS_LEFT, 1, kTabDisplays },
    { IDC_EQUAL_DIR, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 0, kTabDisplays },
    { IDC_EQUAL_N, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, kTabDisplays },
    { IDC_EQUAL_GO, WC_BUTTON, L"Cut", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDisplays },
    { IDC_MERGE, WC_BUTTON, L"Undo this cut", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDisplays },
    { IDC_MANUAL_L, WC_STATIC, L"Manual", SS_LEFT, 1, kTabDisplays },
    { IDC_MANUAL_INFO, WC_STATIC, L"", SS_LEFT, 0, kTabDisplays },
    { IDC_MANUAL_POS, WC_EDIT, L"", ES_NUMBER | ES_RIGHT | WS_BORDER | WS_TABSTOP, 0, kTabDisplays },
    { IDC_MANUAL_SET, WC_BUTTON, L"Move line", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDisplays },
    { IDC_LAYOUT_STATE, WC_STATIC, L"", SS_LEFT, 3, kTabDisplays },

    { IDC_STARTUP_L, WC_STATIC, L"Startup", SS_LEFT, 1, kTabGeneral },
    { IDC_AUTOSTART, WC_BUTTON, L"Start splitting automatically when I sign in", BS_AUTOCHECKBOX | BS_MULTILINE | BS_TOP | WS_TABSTOP, 0, kTabGeneral },
    { IDC_UPDATES_L, WC_STATIC, L"Updates", SS_LEFT, 1, kTabGeneral },
    { IDC_UPDATE, WC_BUTTON, L"Check update", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabGeneral },
    { IDC_SETUP_L, WC_STATIC, L"Installation", SS_LEFT, 1, kTabGeneral },
    { IDC_INSTALL, WC_BUTTON, L"Install now", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabGeneral },
    { IDC_UNINSTALL, WC_BUTTON, L"Uninstall...", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabGeneral },
    { IDC_ABOUT_L, WC_STATIC, L"About", SS_LEFT, 1, kTabGeneral },
    { IDC_LINK, WC_STATIC, L"github.com/Haku0002/SplitDisplay", SS_LEFT | SS_NOTIFY, 4, kTabGeneral },

    // SS_NOTIFY on a label: it takes the mouse, so its tooltip shows.
    { IDC_MODE_L, WC_STATIC, L"Display method", SS_LEFT | SS_NOTIFY, 1, kTabAdvanced },
    { IDC_MODE, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 0, kTabAdvanced },
    { IDC_WINDOW_L, WC_STATIC, L"Window mode", SS_LEFT, 1, kTabAdvanced },
    { IDC_NO_TEARING, WC_BUTTON, L"Prevent tearing (adds about one frame of latency)", BS_AUTOCHECKBOX | BS_MULTILINE | BS_TOP | WS_TABSTOP, 0, kTabAdvanced },
    { IDC_COMPAT, WC_BUTTON, L"Compatibility mode (like 0.4.3: slower, most conservative)", BS_AUTOCHECKBOX | BS_MULTILINE | BS_TOP | WS_TABSTOP, 0, kTabAdvanced },
    { IDC_CURSOR_L, WC_STATIC, L"Cursor updates", SS_LEFT | SS_NOTIFY, 0, kTabAdvanced },
    { IDC_CURSOR_RATE, WC_COMBOBOX, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 0, kTabAdvanced },

    { IDC_FILES_L, WC_STATIC, L"Logs and settings", SS_LEFT, 1, kTabDebug },
    { IDC_FILES_PATH, WC_STATIC, L"", SS_LEFT | SS_PATHELLIPSIS, 3, kTabDebug },
    { IDC_LOGS, WC_BUTTON, L"Open folder", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDebug },
    { IDC_CONFIG, WC_BUTTON, L"Open config.ini", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDebug },
    { IDC_STATS, WC_BUTTON, L"Log frame statistics every 10 seconds", BS_AUTOCHECKBOX | BS_MULTILINE | BS_TOP | WS_TABSTOP, 0, kTabDebug },
    { IDC_TEST_L, WC_STATIC, L"Test split", SS_LEFT, 1, kTabDebug },
    { IDC_TEST, WC_BUTTON, L"Split for 30 seconds", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDebug },
    { IDC_REVERT_L, WC_STATIC, L"Recovery", SS_LEFT, 1, kTabDebug },
    { IDC_REVERT, WC_BUTTON, L"Restore displays", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDebug },

    // The bar under the pane (kBarButtons): after the cards in the tab order.
    { IDC_START, WC_BUTTON, L"Start split", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDisplays },
    { IDC_STOP, WC_BUTTON, L"Stop split", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDisplays },
    { IDC_LAYOUT_DISCARD, WC_BUTTON, L"Discard changes", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDisplays },
    { IDC_LAYOUT_APPLY, WC_BUTTON, L"Apply", BS_PUSHBUTTON | WS_TABSTOP, 0, kTabDisplays },
    { IDC_FOOT_LINE, WC_STATIC, L"", SS_OWNERDRAW, 0, kEveryTab },
    { IDC_UPDATE_INFO, WC_STATIC, L"", SS_LEFT, 3, kEveryTab },
};

// Where the controls of the tabs go. A tab is cards, a card is rows, a row is controls. Sizes are in 96-DPI
// units, and a card's widths include its padding.
//   Card(tab, preferred width, least, most, share of the spare width in a row of cards)
//   Row(space added above it, least width for its controls of width 0, pairs). In a card too narrow for that,
//       or for its fixed widths, the controls of the row go underneath each other. With `pairs` the row is
//       columns of a label over its control, listed label, control, label, control.
//   { control, width, height }  width 0: shares what the fixed widths leave. height 0: what its text needs at
//                               that width; kFill: the layout preview, as tall as its picture needs, and
//                               taller when the card has height left.
//   Col(least inner width, space above): the rows after it are a second column beside the rows before it in
//       a card at least that wide inside its padding, and go under them, with that space added, in a narrower one.
constexpr int kLayCard = -1, kLayRow = -2, kLayCol = -3, kFill = -1;
struct Lay
{
    int id, a, b, c, d, e;
};
constexpr Lay Card(int tab, int pref, int least, int most, int grow)
{
    return { kLayCard, tab, pref, least, most, grow };
}
constexpr Lay Row(int above = 0, int leastShare = 0, bool pairs = false)
{
    return { kLayRow, above, leastShare, pairs, 0, 0 };
}
constexpr Lay Col(int leastInner, int above)
{
    return { kLayCol, leastInner, above, 0, 0, 0 };
}

const Lay kLayout[] = {
    // Displays: state and the display map. The three cards are side by side in a window 900 pixels wide.
    Card(kTabDisplays, 380, 200, 640, 2),
    Row(0, 100), { IDC_DRIVER_L, 84, 20 }, { IDC_DRIVER }, { IDC_INSTALL_NOW, 116, 28 },
    Row(0, 100), { IDC_DISPLAY_L, 84, 20 }, { IDC_DISPLAY },
    Row(0, 100), { IDC_SPLIT_L, 84, 20 }, { IDC_SPLIT },
    Row(10), { IDC_DISPLAYS_L },
    Row(-2), { IDC_MAP, 0, 158 },
    Row(0, 150), { IDC_PICK_INFO }, { IDC_PICK, 136, 28 },
    Row(8, 150, true), { IDC_REFRESH_L, 0, 20 }, { IDC_REFRESH, 0, 24 }, { IDC_PRIMARY_L, 0, 20 }, { IDC_PRIMARY, 0, 24 },
    Row(8), { IDC_HINT },
    // Displays: the layout preview
    Card(kTabDisplays, 256, 200, 560, 2),
    Row(), { IDC_LAYOUT_L, 0, 20 },
    Row(-2), { IDC_PRESET, 0, 24 },
    Row(4), { IDC_CANVAS, 0, kFill },
    // Displays: cutting the layout. Alone in a row of cards it takes the whole row, in two columns.
    Card(kTabDisplays, 188, 188, 1600, 1),
    Row(), { IDC_SEL, 0, 52 },
    Row(4), { IDC_EQUAL_L, 0, 20 },
    Row(-4), { IDC_EQUAL_DIR, 0, 24 },
    Row(), { IDC_EQUAL_N, 70, 24 }, { IDC_EQUAL_GO, 0, 26 },
    Row(), { IDC_MERGE, 0, 26 },
    Col(400, 10),
    Row(), { IDC_MANUAL_L, 0, 20 },
    Row(-4), { IDC_MANUAL_INFO, 0, 36 },
    Row(), { IDC_MANUAL_POS, 80, 24 }, { IDC_MANUAL_SET, 0, 26 },
    Row(8), { IDC_LAYOUT_STATE, 0, 38 },

    Card(kTabGeneral, 420, 200, 640, 1),
    Row(), { IDC_STARTUP_L, 0, 20 },
    Row(-2), { IDC_AUTOSTART },
    Card(kTabGeneral, 420, 200, 640, 1),
    Row(), { IDC_UPDATES_L, 0, 20 },
    Row(), { IDC_UPDATE, 160, 28 },
    Card(kTabGeneral, 420, 200, 640, 1),
    Row(), { IDC_SETUP_L, 0, 20 },
    Row(), { IDC_INSTALL, 160, 28 }, { IDC_UNINSTALL, 120, 28 },
    Card(kTabGeneral, 420, 200, 640, 1),
    Row(), { IDC_ABOUT_L, 0, 20 },
    Row(-2), { IDC_LINK, 260, 20 },

    Card(kTabAdvanced, 420, 200, 640, 1),
    Row(), { IDC_MODE_L, 0, 20 },
    Row(-2), { IDC_MODE, 0, 24 },
    Card(kTabAdvanced, 420, 200, 640, 1),
    Row(), { IDC_WINDOW_L },
    Row(-2), { IDC_NO_TEARING },
    Row(-2), { IDC_COMPAT },
    Row(6), { IDC_CURSOR_L, 0, 20 },
    Row(-4), { IDC_CURSOR_RATE, 0, 24 },

    Card(kTabDebug, 420, 200, 640, 1),
    Row(), { IDC_FILES_L, 0, 20 },
    Row(-4), { IDC_FILES_PATH, 0, 18 },
    Row(), { IDC_LOGS, 150, 28 }, { IDC_CONFIG, 150, 28 },
    Row(2), { IDC_STATS },
    Card(kTabDebug, 420, 200, 640, 1),
    Row(), { IDC_TEST_L, 0, 20 },
    Row(), { IDC_TEST, 200, 28 },
    Card(kTabDebug, 420, 200, 640, 1),
    Row(), { IDC_REVERT_L, 0, 20 },
    Row(), { IDC_REVERT, 200, 28 },
};

// The client area at 100 % scaling: what the window opens with, and the smallest the layout is made for.
// A display can be split into regions as narrow as 320 pixels; 240 is what a window that wide has at 125 %
// scaling. A card is at least 200 wide: what is left of 240 beside the margins and a scroll bar.
constexpr int kDefaultClientW = 900, kDefaultClientH = 600;
constexpr int kMinClientW = 240, kMinClientH = 300;
constexpr int kTabTop = 46, kTabH = 30;       // the tab strip, under the title
constexpr int kBarButtonW = 132, kBarButtonH = 30, kBarPad = 8; // the bar under the pane
constexpr int kNotePad = 7;                   // around the note at the bottom
constexpr int kCardGap = 12, kCardPad = 12;   // between cards and around them; inside a card
constexpr int kColGap = 20;                   // between the two columns of a card
constexpr int kRowGap = 6, kCellGap = 8;      // between the rows of a card; between the controls of a row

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
    { IDC_LAYOUT_APPLY, 0,
        L"Saves what was changed for every display: which ones are split, their layouts, refresh rates and the main display. A running "
        L"split restarts once." },
    { IDC_LAYOUT_DISCARD, 0, L"Drops the unsaved changes of every display." },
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
    HWND h = GetDlgItem(g.wnd, id);
    return h ? h : GetDlgItem(g.pane, id);
}

const Item* FindItem(int id)
{
    for (auto& it : kItems)
        if (it.id == id) return &it;
    return nullptr;
}

// A child of the window itself. The other controls of the tabs are children of the pane.
bool OutsidePane(const Item& it)
{
    return it.tab == kEveryTab || std::find(std::begin(kBarButtons), std::end(kBarButtons), it.id) != std::end(kBarButtons);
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

#pragma region Layout

// The fonts follow the layout DPI.
void ApplyFonts()
{
    MakeFonts();
    if (g.tips) SendMessageW(g.tips, WM_SETFONT, (WPARAM)g.font, FALSE);
    for (auto& it : kItems)
    {
        HFONT f = it.font == 4 ? g.linkFont : it.font == 2 ? g.title : it.font == 1 ? g.bold : it.font == 3 ? g.smallFont : g.font;
        SendMessageW(Ctl(it.id), WM_SETFONT, (WPARAM)f, TRUE);
    }
}

// The height a label or a check box needs to show all of its text at a width.
int TextHeight(int id, int width)
{
    HWND h = Ctl(id);
    const Item* it = FindItem(id);
    bool check = it && wcscmp(it->cls, WC_BUTTON) == 0; // the box takes room on the left
    if (check) width -= S(18);
    wchar_t text[512];
    int len = GetWindowTextW(h, text, 512);
    HDC dc = GetDC(h);
    HGDIOBJ old = SelectObject(dc, (HFONT)SendMessageW(h, WM_GETFONT, 0, 0));
    RECT r{ 0, 0, std::max(width, 1), 0 };
    DrawTextW(dc, len ? text : L" ", -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_EXPANDTABS);
    SelectObject(dc, old);
    ReleaseDC(h, dc);
    return r.bottom + S(check ? 6 : 4);
}

// "Install now" on the Displays tab has a place only while the driver is missing.
bool HasPlace(int id)
{
    return id != IDC_INSTALL_NOW || g.problem;
}

using Placed = std::vector<std::pair<int, RECT>>;

// Lays out rows, [row, end) in kLayout, in a strip `width` wide whose top left is (x, y). `extra` is height
// the strip has beyond what the rows need; a kFill control takes it. Returns the height, and with `out`
// where each control goes.
int LayoutRows(const Lay* row, const Lay* end, int width, int extra, int x, int y, Placed* out)
{
    int top = y;
    bool first = true;
    while (row < end)
    {
        const Lay* r = row++;
        std::vector<const Lay*> cells;
        for (; row < end && row->id >= 0; ++row)
            if (HasPlace(row->id)) cells.push_back(row);
        if (cells.empty()) continue;
        if (!first) y += S(kRowGap + r->a);
        first = false;

        auto height = [&](const Lay* c, int w) {
            // The preview shows the display at its proportions, with the margin MapFor() leaves around it.
            if (c->b == kFill) return std::clamp(MulDiv(w - 2 * S(8), g.panelH, std::max(1, g.panelW)) + 2 * S(8), S(120), S(380)) + extra;
            return c->b ? S(c->b) : TextHeight(c->id, w);
        };
        if (r->c)
        {
            int columns = (int)cells.size() / 2, gap = S(kCellGap), tallest = 0;
            bool stacked = width - gap * (columns - 1) < columns * S(r->b);
            int cw = stacked ? width : (width - gap * (columns - 1)) / columns;
            for (int i = 0; i < columns; ++i)
            {
                const Lay *label = cells[2 * i], *ctl = cells[2 * i + 1];
                int cx = stacked ? x : x + i * (cw + gap), labelH = height(label, cw), ctlTop = y + labelH + S(2), ctlH = height(ctl, cw);
                if (out)
                {
                    out->push_back({ label->id, { cx, y, cx + cw, y + labelH } });
                    out->push_back({ ctl->id, { cx, ctlTop, cx + cw, ctlTop + ctlH } });
                }
                if (stacked) y = ctlTop + ctlH + (i + 1 < columns ? S(kRowGap) : 0);
                else tallest = std::max(tallest, labelH + S(2) + ctlH);
            }
            y += tallest;
            continue;
        }
        int fixed = S(kCellGap) * ((int)cells.size() - 1), shares = 0;
        for (auto* c : cells)
        {
            if (c->a) fixed += std::min(S(c->a), width);
            else ++shares;
        }
        if (cells.size() > 1 && width - fixed < shares * S(r->b))
        {
            // Underneath each other, each at its own width.
            for (size_t i = 0; i < cells.size(); ++i)
            {
                int w = cells[i]->a ? std::min(S(cells[i]->a), width) : width;
                int h = height(cells[i], w);
                if (out) out->push_back({ cells[i]->id, { x, y, x + w, y + h } });
                y += h + (i + 1 < cells.size() ? S(2) : 0);
            }
            continue;
        }
        int share = shares ? std::max(0, width - fixed) / shares : 0;
        std::vector<int> w(cells.size()), h(cells.size());
        int rowH = 0;
        for (size_t i = 0; i < cells.size(); ++i)
        {
            w[i] = cells[i]->a ? std::min(S(cells[i]->a), width) : share;
            h[i] = height(cells[i], w[i]);
            rowH = std::max(rowH, h[i]);
        }
        int cx = x;
        for (size_t i = 0; i < cells.size(); ++i)
        {
            // Text next to a taller button sits at the button's text, not at its top edge.
            int cy = y + std::min((rowH - h[i]) / 2, S(4));
            if (out) out->push_back({ cells[i]->id, { cx, cy, cx + w[i], cy + h[i] } });
            cx += w[i] + S(kCellGap);
        }
        y += rowH;
    }
    return y - top;
}

// Lays out one card, whose entries in kLayout are [row, end): its rows, in two columns where it has a Col
// and is wide enough for it.
int LayoutCard(const Lay* row, const Lay* end, int width, int extra, int x, int y, Placed* out)
{
    const Lay* col = std::find_if(row, end, [](const Lay& l) { return l.id == kLayCol; });
    if (col == end) return LayoutRows(row, end, width, extra, x, y, out);
    if (width >= S(col->a))
    {
        int half = (width - S(kColGap)) / 2;
        return std::max(LayoutRows(row, col, half, 0, x, y, out), LayoutRows(col + 1, end, half, 0, x + half + S(kColGap), y, out));
    }
    int upper = LayoutRows(row, col, width, 0, x, y, out) + S(kRowGap + col->b);
    return upper + LayoutRows(col + 1, end, width, 0, x, y + upper, out);
}

// Arranges the cards of a tab in a strip `width` wide and returns the height. With `cards` and `controls`
// it also reports where they go, relative to the top left of the strip. Cards in one row are equally tall.
int FlowTab(int tab, int width, std::vector<RECT>* cards, Placed* controls)
{
    std::vector<std::pair<const Lay*, const Lay*>> list; // each card's rows in kLayout
    const Lay* layEnd = kLayout + std::size(kLayout);
    for (const Lay* p = kLayout; p < layEnd;)
    {
        const Lay* next = p + 1;
        while (next < layEnd && next->id != kLayCard) ++next;
        if (p->a == tab) list.push_back({ p + 1, next });
        p = next;
    }
    std::vector<FlowCard> flow;
    for (auto& rows : list)
    {
        const Lay& card = rows.first[-1];
        flow.push_back({ S(card.b), S(card.c), S(card.d), card.e });
    }
    auto slots = FlowCards(flow, width, S(kCardGap));
    int pad = S(kCardPad);
    std::vector<int> need(list.size());
    for (size_t i = 0; i < list.size(); ++i) need[i] = LayoutCard(list[i].first, list[i].second, slots[i].w - 2 * pad, 0, 0, 0, nullptr);

    int y = 0;
    for (size_t first = 0; first < list.size();)
    {
        size_t end = first;
        int rowH = 0;
        for (; end < list.size() && slots[end].row == slots[first].row; ++end) rowH = std::max(rowH, need[end]);
        for (size_t i = first; i < end; ++i)
        {
            RECT rc{ slots[i].x, y, slots[i].x + slots[i].w, y + rowH + 2 * pad };
            if (cards) cards->push_back(rc);
            if (controls) LayoutCard(list[i].first, list[i].second, slots[i].w - 2 * pad, rowH - need[i], rc.left + pad, rc.top + pad, controls);
        }
        y += rowH + 2 * pad + S(kCardGap);
        first = end;
    }
    return std::max(0, y - S(kCardGap));
}

// Space left and right of the cards and of the title: less in a narrow window.
int Margin(int clientW)
{
    return S(clientW < S(480) ? 8 : 16);
}

// The bar of the Displays tab is one row of four buttons, or two rows of two in a narrow window.
int BarRows(int clientW)
{
    return 4 * S(kBarButtonW) + 3 * S(kCellGap) <= clientW - 2 * Margin(clientW) ? 1 : 2;
}

// What is above the pane: the title, the tab strip and a line.
int HeaderHeight()
{
    return S(kTabTop) + S(kTabH) + S(1);
}

// What is under the pane: a line, the bar on the Displays tab, and the note, which is `noteH` high.
int FooterHeight(int tab, int clientW, int noteH)
{
    int rows = BarRows(clientW);
    int bar = tab == kTabDisplays ? 2 * S(kBarPad) + rows * S(kBarButtonH) + (rows - 1) * S(kRowGap) : S(kNotePad);
    return S(1) + bar + noteH + S(kNotePad);
}

// Puts the controls of the current tab where g.placed says, less the scroll position.
void MoveControls()
{
    // All at once: one by one they would be drawn at their old and new places in turn while scrolling.
    HDWP batch = BeginDeferWindowPos((int)g.placed.size());
    for (auto& [id, rc] : g.placed)
    {
        const Item* it = FindItem(id);
        // A combo box's height is that of its list when it drops down.
        int h = it && wcscmp(it->cls, WC_COMBOBOX) == 0 ? S(300) : rc.bottom - rc.top;
        if (batch) batch = DeferWindowPos(batch, Ctl(id), nullptr, rc.left, rc.top - g.scrollY, rc.right - rc.left, h, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (batch) EndDeferWindowPos(batch);
    InvalidateRect(g.pane, nullptr, TRUE);
}

// Arranges the cards of the current tab in the pane, with a scroll bar when they are taller than it.
void PlaceContent()
{
    RECT wr;
    GetWindowRect(g.pane, &wr);
    int paneW = wr.right - wr.left, paneH = wr.bottom - wr.top, m = Margin(paneW), top = S(kCardGap);
    auto flow = [&](int width) {
        g.cards.clear();
        g.placed.clear();
        g.contentH = FlowTab(g.tab, width - 2 * m, &g.cards, &g.placed) + 2 * top;
    };
    flow(paneW);
    if (g.contentH > paneH) flow(paneW - GetSystemMetricsForDpi(SM_CXVSCROLL, GetDpiForWindow(g.pane)));
    for (auto& rc : g.cards) OffsetRect(&rc, m, top);
    for (auto& [id, rc] : g.placed) OffsetRect(&rc, m, top);
    g.laidOutProblem = g.problem;

    g.scrollY = std::clamp(g.scrollY, 0, std::max(0, g.contentH - paneH));
    SCROLLINFO si{ sizeof(si), SIF_RANGE | SIF_PAGE | SIF_POS };
    si.nMax = g.contentH - 1;
    si.nPage = paneH;
    si.nPos = g.scrollY;
    SetScrollInfo(g.pane, SB_VERT, &si, TRUE);
    MoveControls();
}

// Places everything for the size the window has.
void Layout()
{
    RECT rc;
    GetClientRect(g.wnd, &rc);
    int w = rc.right, h = rc.bottom, m = Margin(w);
    auto move = [](int id, int x, int y, int cx, int cy) { SetWindowPos(Ctl(id), nullptr, x, y, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE); };
    // A width makes a tooltip's text wrap and honours its line breaks.
    if (g.tips) SendMessageW(g.tips, TTM_SETMAXTIPWIDTH, 0, std::min(S(380), std::max(S(120), w - S(24))));

    int versionW = S(64);
    move(IDC_TITLE, m, S(12), std::max(0, w - 2 * m - versionW), S(28));
    move(IDC_VERSION, w - m - versionW, S(20), versionW, S(18));
    // The tab buttons give up padding when the window is narrower than the four of them.
    const int tabW[kTabCount] = { 88, 84, 96, 76 };
    int all = 0, x = m;
    for (int t : tabW) all += S(t);
    for (int i = 0; i < kTabCount; ++i)
    {
        int tw = std::min(S(tabW[i]), S(tabW[i]) * (w - 2 * m) / all);
        move(IDC_TAB_DISPLAYS + i, x, S(kTabTop), tw, S(kTabH));
        x += tw;
    }
    move(IDC_TAB_LINE, 0, S(kTabTop) + S(kTabH), w, S(1));

    // Under the pane: a line, the bar of the Displays tab, the note (up to four lines).
    int noteH = std::min(TextHeight(IDC_UPDATE_INFO, w - 2 * m), S(60));
    int foot = h - FooterHeight(g.tab, w, noteH);
    move(IDC_FOOT_LINE, 0, foot, w, S(1));
    move(IDC_UPDATE_INFO, m, h - S(kNotePad) - noteH, w - 2 * m, noteH);
    if (g.tab == kTabDisplays)
    {
        int bw = S(kBarButtonW), bh = S(kBarButtonH), gap = S(kCellGap), top = foot + S(1) + S(kBarPad);
        if (BarRows(w) == 1)
        {
            // Start / stop on the left, discard / apply on the right.
            move(IDC_START, m, top, bw, bh);
            move(IDC_STOP, m + bw + gap, top, bw, bh);
            move(IDC_LAYOUT_DISCARD, w - m - 2 * bw - gap, top, bw, bh);
            move(IDC_LAYOUT_APPLY, w - m - bw, top, bw, bh);
        }
        else
        {
            int half = (w - 2 * m - gap) / 2;
            move(IDC_START, m, top, half, bh);
            move(IDC_STOP, m + half + gap, top, half, bh);
            move(IDC_LAYOUT_DISCARD, m, top + bh + S(kRowGap), half, bh);
            move(IDC_LAYOUT_APPLY, m + half + gap, top + bh + S(kRowGap), half, bh);
        }
    }
    SetWindowPos(g.pane, nullptr, 0, HeaderHeight(), w, std::max(0, foot - HeaderHeight()), SWP_NOZORDER | SWP_NOACTIVATE);
    PlaceContent();
}

// The client height at which the Displays tab, the tallest, needs no scrolling at a client width.
int ContentClientHeight(int clientW)
{
    return HeaderHeight() + 2 * S(kCardGap) + FlowTab(kTabDisplays, clientW - 2 * Margin(clientW), nullptr, nullptr) +
           FooterHeight(kTabDisplays, clientW, S(18));
}

// Redoes the layout once the messages already queued have been handled.
void RequestLayout()
{
    if (g.relayout || !g.wnd) return;
    g.relayout = true;
    PostMessageW(g.wnd, WM_APP_RELAYOUT, 0, 0);
}

// For a control that is as tall as its text needs: the layout follows a new text.
void SetText(int id, const wchar_t* text)
{
    HWND h = Ctl(id);
    wchar_t now[512];
    GetWindowTextW(h, now, 512);
    if (wcscmp(now, text) == 0) return;
    SetWindowTextW(h, text);
    RequestLayout();
}

void ScrollTo(int y)
{
    RECT rc;
    GetClientRect(g.pane, &rc);
    y = std::clamp(y, 0, std::max(0, g.contentH - (int)rc.bottom));
    if (y == g.scrollY) return;
    g.scrollY = y;
    SetScrollPos(g.pane, SB_VERT, y, TRUE);
    MoveControls();
}

// Scrolls so that a control of the pane, one that has just got the focus, is in view. Of one taller than
// the pane, its top is.
void Reveal(HWND ctl)
{
    RECT rc, pane;
    GetWindowRect(ctl, &rc);
    MapWindowPoints(nullptr, g.pane, (POINT*)&rc, 2);
    GetClientRect(g.pane, &pane);
    if (rc.top < S(8) || rc.bottom - rc.top > pane.bottom - 2 * S(8)) ScrollTo(g.scrollY + rc.top - S(8));
    else if (rc.bottom > pane.bottom - S(8)) ScrollTo(g.scrollY + rc.bottom - pane.bottom + S(8));
}

#pragma endregion

bool IsDarkMode()
{
    DWORD light = 1, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD,
        nullptr, &light, &size);
    return light == 0;
}

// The window, and on it the cards that hold the controls of a tab.
COLORREF BgColor() { return g.dark ? RGB(0x20, 0x20, 0x20) : GetSysColor(COLOR_3DFACE); }
COLORREF CardColor() { return g.dark ? RGB(0x2B, 0x2B, 0x2B) : GetSysColor(COLOR_WINDOW); }
COLORREF CardEdgeColor() { return g.dark ? RGB(0x3A, 0x3A, 0x3A) : GetSysColor(COLOR_3DLIGHT); }
COLORREF InputBgColor() { return g.dark ? RGB(0x20, 0x20, 0x20) : GetSysColor(COLOR_WINDOW); }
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
    if (g.cardBrush) DeleteObject(g.cardBrush);
    g.bgBrush = brush;
    g.inputBrush = inBrush;
    g.cardBrush = CreateSolidBrush(CardColor());
    if (g.tips) SetWindowTheme(g.tips, g.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    if (allowWindow) allowWindow(g.pane, g.dark);
    SetWindowTheme(g.pane, g.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr); // its scroll bar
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
    RedrawWindow(g.wnd, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN);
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
    if (g.problem != g.laidOutProblem) RequestLayout();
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
    g.scrollY = 0;
    Layout();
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

const MapItem* ItemFor(const std::wstring& path)
{
    for (auto& m : g.map)
        if (_wcsicmp(m.target.monitorDevicePath.c_str(), path.c_str()) == 0) return &m;
    return nullptr;
}

const MapItem* PickedItem()
{
    return ItemFor(g.pick);
}

#pragma region Drafts

Draft* FindDraft(const std::wstring& path)
{
    for (auto& [p, d] : g.drafts)
        if (_wcsicmp(p.c_str(), path.c_str()) == 0) return &d;
    return nullptr;
}

// A layout as the editor and config.ini write it: normalized for the display it is for.
std::wstring LayoutText(LayoutNode n, int w, int h)
{
    NormalizeLayout(n, w, h);
    return SerializeLayout(n);
}

// What config.ini (g.panels) has for a display. One that is not split gets the default halves as its
// layout, which is what "Split this display" starts from.
Draft ConfigDraft(const MapItem& m)
{
    int w = (int)m.target.width, h = (int)m.target.height;
    int idx = ConfigIndex(g.panels, m.target);
    Draft d;
    d.split = idx >= 0;
    LayoutNode n;
    if (idx < 0 || g.panels[idx].layout.empty() || !ParseLayout(g.panels[idx].layout, n)) n = DefaultLayout(w, h);
    d.layout = LayoutText(n, w, h);
    if (idx >= 0)
    {
        d.refreshMilliHz = g.panels[idx].refreshMilliHz;
        d.primary = g.panels[idx].primary >= 1 && g.panels[idx].primary <= CountRegions(n) ? g.panels[idx].primary : 0;
    }
    return d;
}

// Whether two drafts ask for the same. The settings of a display that is not split do not count.
bool SameDraft(const Draft& a, const Draft& b)
{
    return a.split == b.split && (!a.split || (a.layout == b.layout && a.refreshMilliHz == b.refreshMilliHz && a.primary == b.primary));
}

// Keeps `d` as the draft of a display, or forgets its draft when `d` is what config.ini has.
void SetDraft(const MapItem& m, const Draft& d)
{
    const std::wstring& path = m.target.monitorDevicePath;
    auto it = std::find_if(g.drafts.begin(), g.drafts.end(), [&](auto& e) { return _wcsicmp(e.first.c_str(), path.c_str()) == 0; });
    if (SameDraft(d, ConfigDraft(m)))
    {
        if (it != g.drafts.end()) g.drafts.erase(it);
    }
    else if (it != g.drafts.end())
    {
        it->second = d;
    }
    else
    {
        g.drafts.push_back({ path, d });
    }
}

// Whether a display is split once the drafts are applied.
bool WillSplit(const MapItem& m)
{
    const Draft* d = FindDraft(m.target.monitorDevicePath);
    return d ? d->split : ConfigIndex(g.panels, m.target) >= 0;
}

#pragma endregion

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
    HBRUSH bg = CreateSolidBrush(BgColor()); // set into its card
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
    for (auto& m : g.map)
    {
        RECT r = tf.ToCanvas(m.desk);
        InflateRect(&r, -S(2), -S(2));
        bool picked = _wcsicmp(m.target.monitorDevicePath.c_str(), g.pick.c_str()) == 0;
        bool selected = WillSplit(m); // from the drafts and g.panels, cached by UpdateStatus: painting must not hit the INI file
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

void LoadEditor();
void UpdateRefreshControl();
void UpdatePrimaryControl();

void UpdatePick()
{
    const MapItem* m = PickedItem();
    if (g.pick != g.editing) LoadEditor(); // the editor follows the picked display
    SetText(IDC_PICK_INFO, m ? Describe(m->target).c_str() : L"Click a display above.");
    SetWindowTextW(Ctl(IDC_PICK), m && g.edit.split ? L"Don't split this display" : L"Split this display");
    EnableWindow(Ctl(IDC_PICK), m && !g.busy);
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
    SetText(IDC_WINDOW_L, window ? L"Window mode" : L"Window mode (not in use: the display method is exclusive)");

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
    size_t pending = g.drafts.size(); // displays with unsaved changes
    wchar_t buf[160], note[64] = L"";
    if (pending == 1) wcscpy_s(note, L"\nUnsaved changes");
    else if (pending) swprintf_s(note, L"\nUnsaved changes (%zu displays)", pending);
    swprintf_s(buf, L"%d region%s, %dx%d panel%s", regions, regions == 1 ? L"" : L"s", g.panelW, g.panelH, note);
    SetWindowTextW(Ctl(IDC_LAYOUT_STATE), buf);
    EnableWindow(Ctl(IDC_LAYOUT_APPLY), pending && !g.busy);
    EnableWindow(Ctl(IDC_LAYOUT_DISCARD), pending && !g.busy);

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
        SetWindowTextW(Ctl(IDC_MANUAL_INFO), L"Drag a line, or click it and type a position.");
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

// The controls that show the picked display's draft, after it changed.
void UpdateDraftControls()
{
    const MapItem* m = PickedItem();
    SetWindowTextW(Ctl(IDC_PICK), m && g.edit.split ? L"Don't split this display" : L"Split this display");
    UpdateRefreshControl();
    UpdatePrimaryControl();
    UpdateLayoutControls();
    InvalidateCanvas();
    InvalidateRect(Ctl(IDC_MAP), nullptr, FALSE);
}

// After the layout in the editor may have changed. A change makes the display one that is split when
// the layout has a cut, and one that is not when its last cut was undone.
void LayoutChanged()
{
    RefreshSelectedSplitter();
    const MapItem* m = PickedItem();
    std::wstring text = LayoutText(g.draft, g.panelW, g.panelH);
    if (m && text != g.edit.layout)
    {
        int regions = CountRegions(g.draft);
        g.edit.layout = text;
        g.edit.split = regions >= 2;
        if (g.edit.primary > regions) g.edit.primary = 0; // that split monitor is gone
        SetDraft(*m, g.edit);
        UpdateDraftControls();
        return;
    }
    UpdateLayoutControls();
    InvalidateCanvas();
}

// Shows the picked display in the editor: its draft, or what config.ini has for it.
void LoadEditor()
{
    g.editing = g.pick;
    const MapItem* m = PickedItem();
    if (m && m->target.width && m->target.height && (g.panelW != (int)m->target.width || g.panelH != (int)m->target.height))
    {
        g.panelW = (int)m->target.width;
        g.panelH = (int)m->target.height;
        RequestLayout(); // the preview is as tall as the proportions of the display need
    }
    g.panels = LoadPanels();
    const Draft* kept = m ? FindDraft(m->target.monitorDevicePath) : nullptr;
    g.edit = kept ? *kept : m ? ConfigDraft(*m) : Draft{};
    LayoutNode n;
    if (g.edit.layout.empty() || !ParseLayout(g.edit.layout, n)) n = DefaultLayout(g.panelW, g.panelH);
    NormalizeLayout(n, g.panelW, g.panelH);
    g.draft = n;
    g.edit.layout = SerializeLayout(g.draft);
    g.selRegion.reset();
    g.selSplitter.reset();
    SendMessageW(Ctl(IDC_PRESET), CB_SETCURSEL, 0, 0);
    RefreshSelectedSplitter();
    UpdateDraftControls();
}

// config.ini can change while the window is open: the compositor records a main display chosen in Windows
// Settings. A display without unsaved changes follows.
void FollowConfig()
{
    const MapItem* m = PickedItem();
    if (m && g.pick == g.editing && !FindDraft(g.pick) && !SameDraft(g.edit, ConfigDraft(*m))) LoadEditor();
}

void DiscardDrafts()
{
    g.drafts.clear();
    LoadEditor();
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
    FillRect(mem, &rc, g.cardBrush ? g.cardBrush : GetSysColorBrush(COLOR_WINDOW));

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

        // Number and size, and under them "Main" on the main display, in the colour of the selection.
        bool primary = (int)i + 1 == g.previewPrimary;
        wchar_t label[64];
        swprintf_s(label, L"%zu\n%d x %d", i + 1, r.right - r.left, r.bottom - r.top);
        RECT measure = c, tag = c;
        DrawTextW(mem, label, -1, &measure, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
        if (primary) DrawTextW(mem, L"Main", -1, &tag, DT_CENTER | DT_SINGLELINE | DT_CALCRECT);
        int labelH = measure.bottom - measure.top, tagH = primary ? tag.bottom - tag.top : 0;
        RECT t = c;
        t.top = (c.top + c.bottom - labelH - tagH) / 2;
        SetTextColor(mem, g.dark ? RGB(0xF0, 0xF0, 0xF0) : RGB(0x20, 0x20, 0x20));
        DrawTextW(mem, label, -1, &t, DT_CENTER | DT_WORDBREAK | DT_NOCLIP);
        if (primary)
        {
            t.top += labelH;
            SetTextColor(mem, AccentColor());
            DrawTextW(mem, L"Main", -1, &t, DT_CENTER | DT_SINGLELINE | DT_NOCLIP);
        }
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

// Fills the refresh-rate box for the picked display from its draft. Only meaningful for a display that
// is (to be) split: the rate is a panel setting, applied to all of its split monitors.
void UpdateRefreshControl()
{
    HWND box = Ctl(IDC_REFRESH);
    if (SendMessageW(box, CB_GETDROPPEDSTATE, 0, 0)) return; // not while the list is open
    SendMessageW(box, CB_RESETCONTENT, 0, 0);
    g.pickRatesMilli.clear();
    const MapItem* m = PickedItem();
    bool split = m && g.edit.split;
    EnableWindow(box, split && !g.busy);
    if (!split) return;
    g.pickRatesMilli = SupportedRefreshRatesMilli(m->target);
    int current = g.edit.refreshMilliHz ? g.edit.refreshMilliHz : (int)lround(m->target.refreshHz * 1000);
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

// A refresh rate chosen for the picked display goes to its draft; Apply makes it take effect.
void OnRefreshRate()
{
    const MapItem* m = PickedItem();
    int sel = (int)SendMessageW(Ctl(IDC_REFRESH), CB_GETCURSEL, 0, 0);
    if (!m || sel < 0 || sel >= (int)g.pickRatesMilli.size()) return;
    int milliHz = g.pickRatesMilli[sel];
    // Back on the rate the display runs at, with none set in config.ini: nothing to save.
    if (!ConfigDraft(*m).refreshMilliHz && std::abs(milliHz - (int)lround(m->target.refreshHz * 1000)) <= 100) milliHz = 0;
    if (g.edit.refreshMilliHz == milliHz) return;
    g.edit.refreshMilliHz = milliHz;
    SetDraft(*m, g.edit);
    UpdateLayoutControls();
}

// Fills the main-display box for the picked display from its draft: one of its split monitors can be
// the Windows primary display (where the taskbar's clock and notifications are). A panel setting like
// the refresh rate; the compositor updates it too when the primary is changed in Windows Settings, and
// a display without unsaved changes follows config.ini (FollowConfig).
void UpdatePrimaryControl()
{
    HWND box = Ctl(IDC_PRIMARY);
    if (SendMessageW(box, CB_GETDROPPEDSTATE, 0, 0)) return; // not while the list is open
    const MapItem* m = PickedItem();
    int idx = m && g.edit.split ? 0 : -1; // >= 0: the display is (to be) split
    int regions = idx >= 0 ? CountRegions(g.draft) : 0;
    int count = idx >= 0 ? regions + 1 : 0;
    if ((int)SendMessageW(box, CB_GETCOUNT, 0, 0) != count)
    {
        SendMessageW(box, CB_RESETCONTENT, 0, 0);
        if (count) SendMessageW(box, CB_ADDSTRING, 0, (LPARAM)L"Chosen by Windows");
        for (int i = 1; i <= regions; i++) SendMessageW(box, CB_ADDSTRING, 0, (LPARAM)(L"Split " + std::to_wstring(i)).c_str());
    }
    int want = idx < 0 ? -1 : g.edit.primary >= 1 && g.edit.primary <= regions ? g.edit.primary : 0;
    if ((int)SendMessageW(box, CB_GETCURSEL, 0, 0) != want) SendMessageW(box, CB_SETCURSEL, (WPARAM)want, 0);
    EnableWindow(box, idx >= 0 && !g.busy);
    if (std::max(want, 0) != g.previewPrimary)
    {
        g.previewPrimary = std::max(want, 0);
        InvalidateCanvas(); // the preview marks the main display
    }
}

// A main display chosen for the picked display goes to its draft; Apply makes it take effect.
void OnPrimaryPiece()
{
    const MapItem* m = PickedItem();
    int sel = (int)SendMessageW(Ctl(IDC_PRIMARY), CB_GETCURSEL, 0, 0);
    if (!m || sel < 0 || sel == g.edit.primary) return;
    g.edit.primary = sel;
    g.edit.primaryChosen = true;
    SetDraft(*m, g.edit);
    if (sel)
    {
        // A desktop has one primary display: the other displays give that role up.
        for (auto& other : g.map)
        {
            if (&other == m) continue;
            const Draft* kept = FindDraft(other.target.monitorDevicePath);
            Draft d = kept ? *kept : ConfigDraft(other);
            if (!d.split || !d.primary) continue;
            d.primary = 0;
            d.primaryChosen = false;
            SetDraft(other, d);
        }
    }
    UpdateDraftControls();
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
    SetText(IDC_DRIVER,
        driver      ? L"Installed and loaded"
      : olderDriver ? L"Outdated driver loaded"
                    : L"Not loaded");

    g.panels = LoadPanels();
    const auto& panels = g.panels;
    if (!g.dragging) FollowConfig();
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
    SetText(IDC_DISPLAY, buf);

    const wchar_t* split = g.splitActive ? L"Active"
                         : g.running    ? L"Running, waiting for the display"
                                        : L"Off";
    SetText(IDC_SPLIT, split);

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

// Whether a start would split anything: a display in the list, or, before the first selection, one
// the compositor picks by itself (ScanPanels).
bool AnythingToSplit()
{
    return !LoadPanels().empty() || (!PanelsChosen() && AutodetectPanel());
}

void StartCompositor()
{
    // When installed, the "SplitDisplay" scheduled task is registered to run elevated:
    // starting it through Task Scheduler needs no UAC prompt.
    if (IsInstalledAndCurrent())
    {
        // Asked for up to three times: Windows ignores the request while it still counts the task's
        // last run as running, which it can for a moment after a stop.
        for (int attempt = 0; attempt < 3 && StartAutostartTask(); attempt++)
        {
            for (int i = 0; i < 20 && !IsRunning(); i++) Sleep(50);
            if (IsRunning()) return;
        }
        Log(L"gui: the task did not start the compositor, starting it directly");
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
    if (manual) SetText(IDC_UPDATE_INFO, L"Checking GitHub Releases for updates...");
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
        if (!AnythingToSplit()) return; // every display was set to not split
        StartCompositor();
        Sleep(1500);
    });
}

// "Split this display" / "Don't split this display": in the picked display's draft. A display that is to
// be split and has no cut gets the default halves.
void OnPick()
{
    const MapItem* m = PickedItem();
    if (!m) return;
    g.edit.split = !g.edit.split;
    if (g.edit.split && CountRegions(g.draft) < 2)
    {
        g.draft = DefaultLayout(g.panelW, g.panelH);
        NormalizeLayout(g.draft, g.panelW, g.panelH);
        g.edit.layout = SerializeLayout(g.draft);
        g.selRegion.reset();
        g.selSplitter.reset();
    }
    SetDraft(*m, g.edit);
    UpdateDraftControls();
}

// Saves the drafts of all displays to config.ini and restarts a running split once.
void OnApply()
{
    auto panels = LoadPanels();
    std::vector<PanelEdit> edits;
    for (auto& [path, d] : g.drafts)
    {
        const MapItem* m = ItemFor(path);
        if (!m) continue; // the display is gone
        PanelEdit e;
        e.index = ConfigIndex(panels, m->target);
        e.fresh = ConfigFor(m->target);
        LayoutNode n;
        e.regions = ParseLayout(d.layout, n) ? CountRegions(n) : 0;
        e.split = d.split && e.regions >= 2;
        e.layout = d.layout;
        e.refreshMilliHz = d.refreshMilliHz;
        e.primary = d.primary;
        e.primaryChosen = d.primaryChosen;
        edits.push_back(e);
        if (e.split)
            Log(L"gui: '%s': split with %s, refresh %s, main display %d", m->target.friendlyName.c_str(), e.layout.c_str(),
                e.refreshMilliHz ? (FormatHz(e.refreshMilliHz) + L" Hz").c_str() : L"as in Windows", e.primary);
        else
            Log(L"gui: '%s': not split", m->target.friendlyName.c_str());
    }
    if (!SavePanels(ApplyPanelEdits(panels, edits)))
    {
        MessageBoxW(g.wnd, L"Could not save config.ini. Check write access to the SplitDisplay folder under ProgramData.", L"SplitDisplay", MB_ICONERROR);
        return;
    }
    g.drafts.clear();
    LoadEditor();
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

// Sizes the window for the monitor it is on. It is as large as the user made it, or else as wide as it
// opens and as tall as its content, but never larger than the work area: on a small display it gets
// narrower and its cards rearrange, and on a larger one it gets its size back. It is laid out at the
// monitor's DPI; only where not even the smallest layout fits is everything drawn smaller (window_fit.h).
// Runs when the displays or the work area change and when the window is shown or restored: Windows
// minimizes it when its display goes away, which a split restart does to a split region.
// `byUser`: the user has just put the window there, so it keeps the size it has if the display holds it.
// With a DPI change, `windowDpi` is the new DPI and `suggested` the rectangle Windows proposes for it.
void FitWindow(bool byUser = false, UINT windowDpi = 0, const RECT* suggested = nullptr)
{
    if (IsIconic(g.wnd)) return;
    if (!windowDpi) windowDpi = GetDpiForWindow(g.wnd);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(suggested ? MonitorFromRect(suggested, MONITOR_DEFAULTTONEAREST) : MonitorFromWindow(g.wnd, MONITOR_DEFAULTTONEAREST), &mi);
    RECT frame{};
    AdjustWindowRectExForDpi(&frame, GetWindowLongW(g.wnd, GWL_STYLE), FALSE, 0, windowDpi);
    int frameW = frame.right - frame.left, frameH = frame.bottom - frame.top;
    int availW = mi.rcWork.right - mi.rcWork.left - frameW, availH = mi.rcWork.bottom - mi.rcWork.top - frameH;
    UINT dpi = FitLayoutDpi(windowDpi, kMinClientW, kMinClientH, availW, availH);
    if (dpi != g.dpi)
    {
        g.dpi = dpi;
        ApplyFonts();
    }
    if (IsZoomed(g.wnd))
    {
        Layout();
        return;
    }

    RECT now;
    GetWindowRect(g.wnd, &now);
    const RECT& from = suggested ? *suggested : now;
    int cw, ch;
    if (byUser)
    {
        cw = std::min((int)(from.right - from.left) - frameW, availW);
        ch = std::min((int)(from.bottom - from.top) - frameH, availH);
    }
    else
    {
        int wantH = MulDiv(g.wantH, g.dpi, g.wantDpi);
        cw = std::min(MulDiv(g.wantW, g.dpi, g.wantDpi), availW);
        ch = std::min(g.userSized ? wantH : std::max(wantH, ContentClientHeight(cw)), availH);
    }
    int w = std::max(cw, S(kMinClientW)) + frameW, h = std::max(ch, S(kMinClientH)) + frameH;
    int x = from.left, y = from.top;
    bool resized = w != now.right - now.left || h != now.bottom - now.top;
    if (!g.moving && (resized || !byUser))
    {
        // Whole on the display, unless the user is dragging it (it stays under the cursor) or has
        // dropped it partly off the display at a size that needs no change.
        x = KeepInside(x, w, mi.rcWork.left, mi.rcWork.right);
        y = KeepInside(y, h, mi.rcWork.top, mi.rcWork.bottom);
    }
    if (resized || x != now.left || y != now.top)
    {
        bool outer = g.fitting; // the move can cross to a monitor with another DPI, which fits again from inside it
        g.fitting = true;
        SetWindowPos(g.wnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        g.fitting = outer;
    }
    if (!resized) Layout(); // a new size lays out by itself; the DPI may have changed without one
}

// Paints the cards. The pane's children are the controls on them.
void PaintCards(HWND pane, HDC dc)
{
    RECT rc;
    GetClientRect(pane, &rc);
    FillRect(dc, &rc, g.bgBrush ? g.bgBrush : GetSysColorBrush(COLOR_3DFACE));
    HPEN pen = CreatePen(PS_SOLID, 1, CardEdgeColor());
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBrush = SelectObject(dc, g.cardBrush ? g.cardBrush : GetSysColorBrush(COLOR_WINDOW));
    for (auto& c : g.cards) RoundRect(dc, c.left, c.top - g.scrollY, c.right, c.bottom - g.scrollY, S(12), S(12));
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

// The pane holds the controls of the tabs and scrolls them. What they send goes on to the window.
LRESULT CALLBACK PaneProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_COMMAND:
    case WM_NOTIFY:
    case WM_DRAWITEM:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: return SendMessageW(g.wnd, msg, wp, lp);
    case WM_ERASEBKGND:
        PaintCards(wnd, (HDC)wp);
        return 1;
    case WM_VSCROLL:
    {
        SCROLLINFO si{ sizeof(si), SIF_ALL };
        GetScrollInfo(wnd, SB_VERT, &si);
        int y = g.scrollY;
        switch (LOWORD(wp))
        {
        case SB_LINEUP: y -= S(40); break;
        case SB_LINEDOWN: y += S(40); break;
        case SB_PAGEUP: y -= (int)si.nPage; break;
        case SB_PAGEDOWN: y += (int)si.nPage; break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: y = si.nTrackPos; break;
        case SB_TOP: y = 0; break;
        case SB_BOTTOM: y = si.nMax; break;
        }
        ScrollTo(y);
        return 0;
    }
    case WM_MOUSEWHEEL:
        ScrollTo(g.scrollY - GET_WHEEL_DELTA_WPARAM(wp) * S(60) / WHEEL_DELTA);
        return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

// Makes a combo box's list as wide as its longest entry needs: in a narrow card the box cuts its entries short.
void WidenDropList(HWND combo)
{
    HDC dc = GetDC(combo);
    HGDIOBJ old = SelectObject(dc, (HFONT)SendMessageW(combo, WM_GETFONT, 0, 0));
    int count = (int)SendMessageW(combo, CB_GETCOUNT, 0, 0), widest = 0;
    wchar_t text[256];
    for (int i = 0; i < count; ++i)
    {
        if (SendMessageW(combo, CB_GETLBTEXTLEN, i, 0) >= (LRESULT)std::size(text)) continue;
        SendMessageW(combo, CB_GETLBTEXT, i, (LPARAM)text);
        SIZE size{};
        GetTextExtentPoint32W(dc, text, (int)wcslen(text), &size);
        widest = std::max(widest, (int)size.cx);
    }
    SelectObject(dc, old);
    ReleaseDC(combo, dc);
    SendMessageW(combo, CB_SETDROPPEDWIDTH, widest + S(12) + GetSystemMetricsForDpi(SM_CXVSCROLL, GetDpiForWindow(combo)), 0);
}

// The background of a control, set into `dc`: the card under the controls of a tab, else the window.
HBRUSH BackBrush(HWND ctl, HDC dc)
{
    bool card = GetParent(ctl) == g.pane;
    SetBkColor(dc, card ? CardColor() : BgColor());
    HBRUSH brush = card ? g.cardBrush : g.bgBrush;
    return brush ? brush : GetSysColorBrush(card ? COLOR_WINDOW : COLOR_3DFACE);
}

LRESULT CALLBACK WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_CREATE:
    {
        g.wnd = wnd;
        g.dpi = GetDpiForWindow(wnd);
        g.wantW = kDefaultClientW;
        g.wantH = kDefaultClientH;
        for (auto& it : kItems)
        {
            // The cards' controls are children of the pane, which stands where they are in the tab order.
            if (!OutsidePane(it) && !g.pane)
                g.pane = CreateWindowExW(WS_EX_CONTROLPARENT, kPaneClass, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_VSCROLL, 0, 0, 10, 10, wnd,
                    nullptr, nullptr, nullptr);
            CreateWindowExW(0, it.cls, it.text, WS_CHILD | WS_VISIBLE | it.style, 0, 0, 10, 10, OutsidePane(it) ? wnd : g.pane,
                (HMENU)(INT_PTR)it.id, nullptr, nullptr);
        }
        SetWindowTextW(Ctl(IDC_VERSION), L"v" _CRT_WIDE(SPLITDISPLAY_VERSION));
        SetWindowTextW(Ctl(IDC_FILES_PATH), DataDir().c_str());
        CreateTips();
        ApplyFonts();
        ShowTab(kTabDisplays);
        ApplyTheme();
        InitLayoutControls();
        LoadEditor();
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
        if ((flags & SWP_SHOWWINDOW) && !g.fitting) FitWindow(); // the displays may have changed while it was in the tray
        break;
    }
    case WM_GETMINMAXINFO:
    {
        if (!g.wnd) break; // arrives before WM_CREATE
        RECT frame{};
        AdjustWindowRectExForDpi(&frame, GetWindowLongW(wnd, GWL_STYLE), FALSE, 0, GetDpiForWindow(wnd));
        ((MINMAXINFO*)lp)->ptMinTrackSize = { S(kMinClientW) + frame.right - frame.left, S(kMinClientH) + frame.bottom - frame.top };
        return 0;
    }
    case WM_SIZE:
        if (wp == SIZE_MINIMIZED)
        {
            g.minimized = true;
        }
        else if (g.minimized)
        {
            g.minimized = false;
            FitWindow(); // the displays may have changed while it was minimized
        }
        else
        {
            Layout();
        }
        return 0;
    case WM_ENTERSIZEMOVE:
        g.moving = true;
        g.sizing = false;
        break;
    case WM_SIZING:
        g.sizing = true;
        break;
    case WM_EXITSIZEMOVE:
        g.moving = false;
        if (g.sizing && !IsZoomed(wnd))
        {
            // Resized by hand: the size to come back to.
            RECT rc;
            GetClientRect(wnd, &rc);
            g.userSized = true;
            g.wantW = rc.right;
            g.wantH = rc.bottom;
            g.wantDpi = g.dpi;
        }
        FitWindow(true);
        break;
    case WM_DPICHANGED:
        FitWindow(g.moving, HIWORD(wp), (RECT*)lp);
        return 0;
    case WM_MOUSEWHEEL:
        ScrollTo(g.scrollY - GET_WHEEL_DELTA_WPARAM(wp) * S(60) / WHEEL_DELTA);
        return 0;
    case WM_APP_RELAYOUT:
        g.relayout = false;
        Layout();
        return 0;
    case WM_TIMER:
        if (g.busy || g.dragging) return 0;
        if (wp == kUpdateTimer) StartUpdateCheck(false, false);
        else UpdateStatus(++g.tick % 5 == 0);
        return 0;
    case WM_DISPLAYCHANGE:
        FitWindow();
        [[fallthrough]];
    case WM_DEVICECHANGE:
        if (!g.busy && !g.dragging) UpdateStatus(true);
        return 0;
    case WM_SETTINGCHANGE:
        if (wp == SPI_SETWORKAREA) FitWindow();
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
        SetText(IDC_UPDATE_INFO, text.c_str());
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
            SetText(IDC_UPDATE_INFO, banner.c_str());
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
                SetText(IDC_UPDATE_INFO, (L"Update check failed: " + info.error).c_str());
            else
                SetText(IDC_UPDATE_INFO, L"You are on the latest release (v" _CRT_WIDE(SPLITDISPLAY_VERSION) L").");
        }
        else if (g.problem)
        {
            SetText(IDC_UPDATE_INFO, L"Click 'Install now' on the Displays tab to sign and install the virtual display driver.");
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
            SetText(IDC_UPDATE_INFO, err.c_str());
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
        SetTextColor(dc, TextColor());
        return (LRESULT)BackBrush((HWND)lp, dc);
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
        HBRUSH back = BackBrush((HWND)lp, dc);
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
        return (LRESULT)back;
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
        if (HIWORD(wp) == CBN_DROPDOWN)
        {
            const Item* it = FindItem(LOWORD(wp));
            if (it && wcscmp(it->cls, WC_COMBOBOX) == 0) WidenDropList((HWND)lp);
        }
        switch (LOWORD(wp))
        {
        case IDC_TAB_DISPLAYS:
        case IDC_TAB_GENERAL:
        case IDC_TAB_ADVANCED:
        case IDC_TAB_DEBUG: ShowTab(LOWORD(wp) - IDC_TAB_DISPLAYS); break;
        case IDC_PICK: OnPick(); break;
        case IDC_START:
            if (!AnythingToSplit())
            {
                ShowSettingsWindow(); // asked from the tray menu, the window may be hidden
                MessageBoxW(g.wnd, L"No display is set to be split.\n\nOn the Displays tab, click a display, press \"Split this display\" and then \"Apply\".",
                    L"SplitDisplay", MB_ICONINFORMATION);
                break;
            }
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
        case IDC_LAYOUT_APPLY: OnApply(); break;
        case IDC_LAYOUT_DISCARD: DiscardDrafts(); break;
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
    cc.style = 0;
    cc.lpfnWndProc = PaneProc;
    cc.lpszClassName = kPaneClass;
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
    DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    RECT r{ 0, 0, S(kDefaultClientW), S(kDefaultClientH) };
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, g.dpi);
    HWND wnd = CreateWindowExW(0, kGuiWindowClass, L"SplitDisplay", style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
        nullptr, nullptr, inst, nullptr);
    FitWindow();
    ShowWindow(wnd, SW_SHOWNORMAL);

    MSG msg;
    HWND focus = nullptr;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        // Ctrl+Tab and Ctrl+Shift+Tab go through the tabs, as in a property sheet.
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_TAB && (GetKeyState(VK_CONTROL) & 0x8000) && (msg.hwnd == wnd || IsChild(wnd, msg.hwnd)))
        {
            NextTab((GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1);
            continue;
        }
        // While the pane scrolls, the wheel scrolls it over its controls too: a combo box would change its choice.
        if (msg.message == WM_MOUSEWHEEL && IsChild(g.pane, msg.hwnd) && (GetWindowLongW(g.pane, GWL_STYLE) & WS_VSCROLL)) msg.hwnd = g.pane;
        if (!IsDialogMessageW(wnd, &msg))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        // A control that got the focus by the keyboard may be scrolled out of view.
        if (HWND now = GetFocus(); now != focus)
        {
            focus = now;
            if (now && IsChild(g.pane, now)) Reveal(now);
        }
    }
    CloseHandle(single);
    return 0;
}

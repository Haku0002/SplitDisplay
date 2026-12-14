# SplitDisplay

Turn one physical display into several **real** Windows monitors.

**SplitDisplay is free.** This repository is the only place it is published, and the current version is always on
the [releases page](https://github.com/Haku0002/SplitDisplay/releases).

> Vibe-coded with [Claude](https://claude.com/claude-code): the driver, compositor, reverse engineering and docs were
> written by Claude (Anthropic) under the direction of the maintainer, and tested on real hardware.

> **Supported Windows editions: currently only Windows 11 Pro for Workstations (and Enterprise).** These editions
> let SplitDisplay own the display directly. On Home and Pro it falls back to an experimental
> [window mode](#window-mode-windows-home-and-pro-experimental).

SplitDisplay was built for foldable dual-panel portable monitors (such as the *Sculptor* 2 x 2560x1440 foldable).
Over DisplayPort these panels use MST and Windows sees two monitors. Over HDMI they show up as a single tall
2560x2880 monitor. Windows then maximizes and fullscreens across both panels, and the taskbar and snapping treat
them as one screen.

Window-manager tools such as FancyZones and DisplayFusion's monitor splitting only *emulate* separate monitors.
SplitDisplay does not emulate anything. Windows sees genuine monitors: each has its own resolution, scaling and
taskbar, and maximize, fullscreen, `Win+Arrow` and DXGI fullscreen all behave natively.

You choose how to cut each display: the default is two halves, and the layout editor splits a display into up to 8
monitors of any size, with equal cuts and freely placed lines that can be nested inside one another. Several displays
can be split at the same time, each with its own layout (up to 16 split monitors in total).

All split monitors of a display share its refresh rate: a single cable carries one signal. Changing the refresh rate
of any split monitor (in Windows Settings, or in the settings window) switches the whole display to that rate in
place, without re-plugging anything; only rates the display supports are offered, at their exact fractional value
(59.94 Hz stays 59.94 Hz), so a split monitor is paced exactly with the panel.

Nothing is copied while a split monitor shows nothing new, and a region whose monitor did not change is left as it
is. In window mode the compositor also draws the mouse cursor itself (hardware cursor): moving the mouse costs no
frame from the split monitors, and only the parts of a frame that actually changed are copied.

## How it works

```
Windows desktop --> virtual monitor "Split 1"     (2560x1440@100) --+
                \-> virtual monitor "Split 2"     (2560x1440@100) --+  SplitDisplayIdd (IddCx UMDF driver)
                                                                     |  shared D3D11 textures + fences,
                                                                     v  same GPU, no CPU copies
                                  splitdisplay.exe (compositor)
                                  copies each frame into its region of the panel
                                                                     |  Windows.Devices.Display.Core
                                                                     v  exclusive ownership
                                  physical panel, removed from the desktop (2560x2880@100 over HDMI)
```

1. **`SplitDisplayIdd`** is an Indirect Display driver based on Microsoft's IddSampleDriver. It plugs virtual
   monitors on request (up to 8), each with a generated EDID and modes matching its region. It asks Windows to render them on
   the panel's GPU and republishes every desktop frame into a ring of shared textures.
2. **`splitdisplay.exe`** removes the physical panel from the Windows desktop. This is the same mechanism as
   *Settings > Display > Advanced display > Remove display from desktop*. The program then takes exclusive ownership
   of the panel with the DisplayCore API and, on every vblank, copies the newest frame of each virtual monitor into
   its region.

The DWM composites the virtual monitors like any other display. The lock screen, UAC prompts and windows excluded
from screen capture therefore all show up normally, which a screen-capture approach cannot do.

### Removing a display from the desktop

The documented `DISPLAYCONFIG_DEVICE_INFO_SET_MONITOR_SPECIALIZATION` packet returns `ERROR_INVALID_PARAMETER` here.
The Settings toggle sends an undocumented `DisplayConfigSetDeviceInfo` packet instead. It was reverse engineered from
`SettingsHandlers_PCDisplay.dll` and `SystemSettingsAdminFlows.exe` using Microsoft's public symbols:

| offset | field |
|---|---|
| 0  | `DISPLAYCONFIG_DEVICE_INFO_HEADER`, `type = -23`, `size = 48`, target adapter LUID and id |
| 20 | `GUID_MONITOR_OVERRIDE_PSEUDO_SPECIALIZED` `{F196C02F-F86F-4F9A-AA15-E9CEBDFE3B96}` (ntddvdeo.h) |
| 36 | `INT32 enable` |
| 40 | `UINT64 hash` |

To compute `hash`, take the target's `StableMonitorId` followed by the GUID string (`{...}`) and split it at half its
byte length, rounded down to whole characters. Each half is hashed with
`RtlHashUnicodeString(case-insensitive, HASH_STRING_ALGORITHM_DEFAULT)`. The first half's hash is the low 32 bits
and the second half's hash is the high 32 bits. The call requires elevation. Windows refuses to remove the last
remaining desktop display. Disabling an override that is not set returns `ERROR_GEN_FAILURE`. See
`src/common/panel.cpp`.

### Window mode (Windows Home and Pro, experimental)

Owning a display removed from the desktop is licensed only on some Windows editions (e.g. Enterprise and Pro for
Workstations): the license value `Display-Specialized-Displays-Enabled` must be 1. On Home and Pro the panel can still
be removed, but acquiring it fails with `TargetAccessDenied` (`0xD0000022`), and the Settings toggle is hidden. The
EDID extension for head-mounted and specialized displays does not help either on these editions.

There SplitDisplay switches to **window mode** automatically:

- The panel stays an ordinary desktop monitor. It is parked diagonally off the bottom-right corner of all other
  displays, so it touches the rest of the desktop at a single corner only. The split monitors take its place.
- A topmost, non-activating window exactly covering the panel (not in the taskbar or `Alt+Tab`) shows the split
  monitors through a flip-model swap chain on the panel's GPU. Windows scans it out directly (independent flip), so
  the DWM does not composite it once more. Each split monitor frame is presented as soon as the driver signals it,
  and by default without waiting for the panel's vblank (tearing allowed): measured at 100 Hz, content reaches the
  panel in about 1 ms instead of one refresh, and the cursor in about 2 ms instead of 10. Fast motion can show tear
  lines; *Prevent tearing* on the Advanced tab of the settings window trades that for one frame of latency.
- The mouse cursor is drawn by the compositor (the driver takes it over from Windows), including inverting cursors
  such as the text beam. *Cursor updates* on the Advanced tab limits redraws that only move the cursor; by default
  the limit follows the panel and what such a redraw costs. *Compatibility mode* on the same tab turns all of this
  off and behaves like 0.4.3 (Windows draws the cursor into the frames, whole frames are copied, presents wait for
  vblank).
- A guard keeps the cursor off the parked panel (a low-level mouse hook plus a position check) and moves application
  windows that end up there back to the panel's first split monitor.
- While Windows shows another desktop, the split is undone and every display is handed back whole; it returns a
  couple of seconds later, and the windows are put back where they were. The lock screen, the sign-in screen,
  `Ctrl+Alt+Del` and prompts that programs raise on a desktop of their own all run on a desktop the compositor window
  is not on — a secure one cannot even be opened from a user process — so the window shows nothing there and a parked
  panel would simply stay black. Holding it briefly first means a prompt that is dismissed right away costs
  nothing. This also covers the sign-in screen at boot on machines that sign in automatically and lock right away
  (ARSO): the panel would otherwise be black from power-on until the password is typed.

Window mode is experimental. Because Windows scans the window out like a fullscreen game, GPU vendor game filters
apply to it: with NVIDIA App's RTX Dynamic Vibrance (or RTX HDR) on, the split monitors look washed out and
oversaturated. Turn the filter off for `splitdisplay.exe` in NVIDIA App (Graphics > Program settings).

To choose the mode yourself, use *Display method* on the Advanced tab of the settings window (`mode=exclusive` or
`mode=window` in the `[SplitDisplay]` section of `%ProgramData%\SplitDisplay\config.ini`, default `auto`). The log
says which mode each session uses.

## Download

Prebuilt zips are on the [Releases](https://github.com/Haku0002/SplitDisplay/releases) page. Unzip and double-click
`Install.cmd`; the display to split is detected automatically (with several displays, click it on the map). The installer signs the bundled driver with a certificate created on
your machine and deletes its private key right after. Nothing needs to be built, and test-signing mode is not used.

## Requirements

- Windows 11. Exclusive mode needs an edition licensed for specialized displays and a GPU driver that supports
  them: the Settings toggle "Remove display from desktop" must be available for the panel. Other editions use
  [window mode](#window-mode-windows-home-and-pro-experimental). Nothing is vendor specific. Developed and tested on
  an NVIDIA RTX 4060; AMD and Intel are untested. The virtual monitors must render on the GPU the panel is attached
  to. The driver requests this, and the log warns if Windows picks another GPU.
- Visual Studio 2022/2026 with the C++ workload and the Windows 11 SDK (10.0.26100), plus CMake.
- Administrator rights.

## Build

```powershell
scripts\fetch-deps.ps1                     # WDK NuGet package -> third_party\wdk (no system WDK install)
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release
```

## Install

The driver is signed with a local self-signed certificate. It is a user-mode (UMDF) driver, so a certificate
trusted by the machine is enough: **test-signing mode is not needed**.

```powershell
scripts\make-cert.ps1                      # create the signing cert (private key non-exportable)
scripts\trust-cert.ps1                     # elevated: trust it in LocalMachine\Root + TrustedPublisher
scripts\package-driver.ps1                 # sign dll, generate + sign the catalog -> out\driver
build\Release\sdctl.exe driver-install out\driver\SplitDisplayIdd.inf
scripts\install.ps1                        # elevated: Program Files + "SplitDisplay" logon task
```

Trusting a self-signed root lets anything signed with that key install drivers on the machine. Keep the private
key safe, or delete it from `CurrentUser\My` once the driver is installed.

## Usage

Start `splitdisplay.exe` without arguments (the installer opens it for you) to get the settings window. It has four
tabs (`Ctrl+Tab` goes through them); splitting a display needs only the first. Resting the mouse on an option shows
what it does. The window can be resized: the groups of a tab stand side by side while there is room, go underneath
each other in a narrow window and scroll in a short one, so it also fits a display as narrow as a 320-pixel split
region.

**Displays** tab. What you change here is a draft for each display until you press *Apply*: it saves the changes
of all displays and restarts a running split once. *Discard changes* drops them.

- **Status**: driver, display and split state. While the driver is missing, *Install now* is offered next to it.
- **Displays**: a map of all connected displays at their desktop positions (name, resolution, connector). Click a
  display to edit its layout; *Split this display* / *Don't split this display* adds it to or removes it from the
  split, and so does cutting it or undoing its last cut. Displays that are not split are left where they are.
- **Start / Stop split**.
- **Refresh rate** switches the whole display like Windows Settings does. Per-region display scaling set in Windows
  Settings is remembered.
- **Main display**: which split monitor of the picked display is the Windows primary display (taskbar clock,
  notifications, sign-in prompts). *Chosen by Windows* leaves it alone. Making a split monitor the primary one in
  Windows Settings works too and is remembered. The layout preview marks it with "Main".
- **Layout editor**: a live preview of the display picked on the map.
  - *Presets*: top/bottom, left/right, 2 x 2, top + bottom halved, three rows, three columns.
  - *Equal split*: click a region, pick rows or columns and a count (2 to 8), press *Cut*. Every piece can be cut
    again.
  - *Manual*: drag a split line (it snaps to 8 px; hold Shift for single pixels), click it and type an exact
    position, or select it and use the arrow keys (Shift for single pixels).
  - *Undo this cut* merges a region back with its siblings. Limits: 8 regions, 320 px minimum per side.

**General** tab: *Start splitting automatically when I sign in*, *Check update* (it becomes *Upgrade* when a newer
release is out), *Install now* / *Reinstall* and *Uninstall*.

**Advanced** tab (changing a setting here restarts a running split):

- **Display method**: automatic, exclusive mode or [window mode](#window-mode-windows-home-and-pro-experimental).
- **Prevent tearing** and **Compatibility mode**, for window mode.
- **Cursor updates** limits redraws caused solely by the cursor in window mode. *Automatic* starts at 250 per
  second on panels with at least twice the pixels of 1080p running at up to 120 Hz, otherwise 500. Sustained
  submission and fence wait costs can lower the cap to 120 (250 above 120 Hz). Recovery takes longer to avoid
  frequent changes. Application frames bypass the cap. To fix the limit yourself, choose 120, 250, 500, 1000
  or every mouse report. Lower limits save work at the cost of cursor responsiveness.

**Debug** tab: the folder with the logs and `config.ini`, *Log frame statistics every 10 seconds*, *Split for 30
seconds* (a test run that restores the displays by itself) and *Restore displays*.

Window-mode statistics include each split monitor's frame rate, content and cursor-only presents, grouped updates
and ring-to-canvas copy counts. Pixel totals count copied areas, including overlaps. Timing lines show p50/p95/p99
for CPU submission including Present, sampled GPU work before Present and fence waits. Times can overlap. Missing
samples appear as n/a. These measurements do not include the time it takes the display to show a pixel.

Closing the window leaves a tray icon with the split state, start/stop and *Exit*; the window follows the Windows
light/dark theme.

The Windows desktop arrangement mirrors the layout, so the cursor moves between the monitors exactly as they sit on
the panel.

| command | effect |
|---|---|
| `splitdisplay --panel "<name>" ...` | any command: the monitor name prefix to split (default `Sculptor`) |
| `splitdisplay run` | split the panel and keep it split, recovering from GPU resets, hot-plug and display power-off |
| `splitdisplay run --test 30` | split for 30 seconds, then restore |
| `splitdisplay stop` | stop a running instance (it restores the panel) |
| `splitdisplay --panel "<name>" configure` | split only the named display |
| `splitdisplay autodetect` | select a display automatically if none is selected |
| `splitdisplay autostart on\|off\|keep` | create the logon task with starting at sign-in on or off; `keep` leaves that as it is (on for a first install) |
| `splitdisplay revert` | restore the panel and unplug the virtual monitors |
| `Ctrl+Alt+Shift+F12` | emergency exit while running |
| `sdctl status` | driver, virtual monitor and frame state |
| `sdctl plug` / `sdctl unplug` | plug/unplug the virtual monitors without touching the panel |

Logs are written to `%ProgramData%\SplitDisplay\`.

Settings live in `%ProgramData%\SplitDisplay\config.ini`, one `[PanelN]` section per split display: `id` (the
monitor's device path), `name` (used as a case-insensitive fallback), `layout` and `primary` (the number of the
split monitor that is the Windows primary display, `0` to leave that to Windows). With nothing selected, the only
taller-than-wide display (or the only display) is picked automatically. A layout is a cut tree in panel pixels, `L` for one monitor, `R(size:node,...)` for rows and
`C(size:node,...)` for columns. For example, `R(1440:L,1440:C(1280:L,1280:L))` is a full-width top half and a bottom
half split into two. When the panel resolution differs, sizes are applied proportionally.

The `[SplitDisplay]` section holds what the Advanced and Debug tabs set: `mode` (`auto`, `exclusive` or `window`),
`tearing` (`0` prevents tearing), `compat` (`1` is compatibility mode), `cursor_rate` (`auto` or omitted for automatic,
`0` for no limit, a positive integer for a fixed limit) and `stats` (`1` writes frame statistics to the log).

A display selected by name only is split if exactly one connected monitor matches; it is then remembered by device
path. A foldable panel connected over DP appears as two different monitors and is left alone.

## Safety

Taking over your only display is risky, so there are several layers of protection:

- The compositor plugs the virtual monitors *before* removing the panel, so Windows always has a desktop.
- A separate watchdog process restores the panel if the compositor exits, crashes or stops sending heartbeats for
  6 seconds. The compositor watches the *driver's* heartbeat in turn: if the driver host dies, the session ends and
  restarts instead of freezing on the last frame. A crash leaves a minidump (`crash-*.dmp`) next to the logs.
- The settings window itself runs unprivileged; only splitting, reverting and the logon task ask for elevation
  (those commands relaunch themselves).
- On start, a panel left off the desktop by an earlier crash or power loss is restored first.
- After 3 failures within 2 minutes, the program gives up and leaves the panel as a single display.

## Limitations and ideas

- Exclusive mode, and window mode with *Prevent tearing* or *Compatibility mode*, add about one frame of latency.
  No VRR/G-Sync or HDR yet.
- The sign-in and lock screens are never split: the compositor starts at logon, and in window mode it steps aside
  while any other desktop is up, so the displays are whole there. Running it as a service in the console session,
  with an agent on the secure desktop, would split those screens too — the split monitors already receive them.
- Hardware-DRM video may be black on the virtual monitors.
- Changing the layout re-plugs the virtual monitors whose regions changed size, so the screen flickers briefly and
  Windows re-places windows. A refresh-rate change alone no longer does this.
- A split monitor can also run at 3/4 or 1/2 of its region size (for fullscreen games); the compositor stretches
  those frames to the region. Latency-critical use should stay at the native size.
- GPU cost follows how often the split monitors change: an idle desktop costs nothing, a cursor move costs one copy
  of the panel image, and a changed frame costs its changed parts twice (driver, then compositor).
- All split displays must be connected to the same GPU (Windows renders an indirect display's monitors on one
  adapter). Displays on another GPU are skipped, with a note in the log.

## License

SplitDisplay is free software under the GNU General Public License, version 3 (GPL-3.0-only): see
[LICENSE](LICENSE). Anyone may use, change and redistribute it, as long as the copyright notices stay and whoever
receives it also gets the source code under the same license.

Two parts have other terms:

- `driver/` is derived from Microsoft's IddSampleDriver sample and is under the Microsoft Public License, as the
  sample is: see [driver/LICENSE](driver/LICENSE). The driver is a separate program, loaded by Windows; it and
  SplitDisplay exchange data through shared memory and shared textures.
- `src/common/protocol.h` and `src/common/ring.h` describe that exchange and are under the MIT License (the text is
  at the top of each file), so that both sides may include them.

Other code this project builds on is listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

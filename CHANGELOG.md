# SplitDisplay changelog

Releases 0.4.1 - 0.5.0 were short-lived fix-up builds and have been withdrawn; their entries are kept below.
Release 0.6.0 was replaced by 0.6.1 on the day it came out and its downloads were removed; its entry is kept too.

## 0.6.2

A settings window that adapts to its size, one *Apply* for the Displays tab, a faster stop in window mode, and
serial numbers for the split monitors.

Checked with the unit tests, with the window at 320, 480, 640, 900 and 1280 pixels wide (on no tab a control out
of the window sideways or over another; every control of the Displays tab reached with the Tab key) and with
three runs of the released package on hardware in window mode:

- The primary region switched between 1280 and 640 pixels wide: on the 640-pixel region the window was 640 pixels
  wide with its cards in two rows, whether it was open while the region shrank, started on it or closed to the
  tray meanwhile, and on the 1280-pixel region and after the split stopped it had its usual size again.
  Known problem: minimized while the region shrinks, the window may come back by itself, and for a few seconds
  it can still have its old size or controls out of place. In four of five runs it was seen settled, whole on
  the display with every control in place, within six seconds; the fifth was not looked at again.
- Two displays split: choosing a refresh rate for each wrote and restarted nothing, one *Apply* saved both and
  restarted the split once, undoing the last cut of one display and applying left that display whole and the
  other split, and setting the other to not split stopped the split for good.
- An update from 0.6.1 with two displays split into five monitors: Windows took the split monitors for new ones
  and reset the scaling of three; SplitDisplay set it back in that first start, and every split monitor was
  where it had been, at the same scaling and refresh rate. From the second start on nothing had to be set.
  What Windows keeps per monitor apart from that (a wallpaper per monitor, for instance) was not looked at.

- The settings window adapts to its size (issue #3). It was 900 pixels wide at 100 % scaling and could not be
  resized, so it did not fit a smaller display: when the primary display became a split region 640 pixels wide,
  Windows cut it down (to 496 pixels in one run here, with 38 of its 94 controls partly or wholly out of reach)
  or left it at full width, hanging over the edge of the display. The window can now be resized and maximized.
  Each tab is a set of cards that stand side by side while there is room and go underneath each other when there
  is not, and the cards scroll when the window is too short for them. Text keeps its size. On the Displays tab,
  *Start split*, *Stop split*, *Discard changes* and *Apply* are in a bar at the bottom that does not
  scroll away. The window opens as wide as before, or as wide as its display allows, and follows when the
  displays change, when it is dropped on another display and when it is opened from the tray or restored.
- One *Apply* for the Displays tab (it was *Apply layout*). *Refresh rate*, *Main display* and *Split this
  display* / *Don't split this display* took effect at once and restarted a running split each time; with
  several displays that was a restart per change. They now belong to a draft kept for each display, like the
  layout, also while another display is picked. *Apply* saves the drafts of all displays and restarts a running
  split once; *Discard changes* drops them all.
- Fixed: a display whose last cut was undone could not be saved; *Apply layout* stayed greyed out. A display
  without a cut is now one that is not split, and that can be applied. The other displays keep their settings.
- A display that is not split no longer counts as an unsaved change by itself: there is something to apply
  once it is cut or *Split this display* is pressed.
- The layout preview marks the split monitor chosen as *Main display* with "Main", in the colour of the
  selection. Nothing is marked while the choice is *Chosen by Windows*.
- The narrowest layout is 240 wide at 100 % scaling, which is what a display region 320 pixels wide holds at
  125 %. Only on a display too small for that is everything drawn smaller, down to half size.
- A drop-down list opens as wide as its longest entry, also where its box is narrower.
- The hint under *Manual* on the Displays tab is shorter.
- Window mode: stopping a split of two displays took up to 8 seconds, and the watchdog could take the compositor
  for hung and write a hang dump. The split monitors were unplugged while they were part of the desktop, and
  Windows kept window calls of every program waiting for seconds while it rebuilt the desktop. Now the split
  monitors leave the desktop and the displays return to their places in one change, and are unplugged after it;
  the compositor ends as soon as the displays are whole. Measured with two displays and five split monitors:
  1.4 to 2.2 seconds from the stop to the end of the process (8 stops), before 1.5 to 8.4 (12 stops).
- Fixed: after a stop, *Apply* could start the next split by the slower direct way, because the compositor gave
  up its place before it had ended and Task Scheduler ignored the start. It keeps it until it ends, and the
  settings window asks the task again if needed.
- A list of displays that was emptied stays empty. With every display set to not split, *Apply* stops the split
  and does not start it again, *Start split* asks to choose a display, and starting at sign-in does nothing. A
  display is picked automatically only before the first selection, as on a new install.
- Driver: every split monitor reports a 32-bit serial number and a serial number text in its EDID, as physical
  monitors do. It was a one-byte number and no text. Windows takes the split monitors for new ones once, at the
  first start after the update.
- A new icon. The README is a short introduction; what it said before is in `docs/MANUAL.md`.

## 0.6.1

A fix for a black picture after weeks of uptime, less copying in the driver and for the cursor, and the first
release under the GPL. Checked with the unit tests, a replay of the driver's dirty-rectangle bookkeeping,
offscreen runs of the compositor code on two GPUs (RTX 5090, AMD integrated graphics) and a split on hardware in
window mode (2560x1440 at 120 Hz in two columns): captures of the panel and of the split monitors showed the same
picture, also after an area had changed frame after frame. With the mouse reporting 1000 positions a second
there, the automatic cursor limit stayed at 500 and 393 cursor-only redraws a second went out; the cursor was drawn
at its position and left no trail.

- Fixed: the split monitors could stay black when the driver started on a PC that had been up for between about
  25 and 50 days (the pattern repeats every 50 days). The driver's start-up number (its epoch, derived from the
  uptime) then has its top bit set, and the compositor read the ring key built from it as negative, which meant
  "not attached". An open frame ring is now recognized by its fence, and the key is unsigned.
- Driver: an area that changes on consecutive frames (a video, an animation) is no longer listed once per frame
  for each ring buffer. The repeats counted its area several times, which crossed the "copy the whole frame
  instead" threshold: with a 1280x720 area changing on a 1920x1080 split monitor, every frame was copied whole.
  Replaying that case through the old and the new bookkeeping, the driver copies 55 % fewer pixels (5 % fewer for
  small scattered changes, the same when the whole frame changes), with identical pictures.
- Window mode: *Cursor updates* is *Automatic* by default; it was a fixed 500 a second. The limit for redraws
  that only move the cursor starts at 500 a second, or at 250 on panels with at least twice the pixels of
  1920x1080 that run at up to 120 Hz. While such redraws stay expensive (submitting one and waiting for the GPU
  takes more than a quarter of the interval) the limit goes down, to 120 at the lowest (250 above 120 Hz), and it
  comes back up once they are cheap again. A limit chosen earlier, in the settings window or as `cursor_rate=` in
  config.ini, still applies: *Low latency (500 per second)* is the 0.6.0 behaviour, *Power saving (120 per
  second)* is new. Frames from the split monitors are never held back.
- Frame statistics in the log (`stats=1`): cursor-only and content presents are counted apart, with the frame
  rate of each split monitor, the copies from the frame rings, and p50 / p95 / p99 of CPU submission, sampled GPU
  time and fence waits. The present-to-scanout estimate is gone; it could report negative latency.
- License: SplitDisplay is now under the GNU General Public License, version 3 (GPL-3.0-only); it was MIT. The
  driver stays outside the GPL: it is derived from Microsoft's IddSampleDriver sample and so is under the
  Microsoft Public License, like that sample. The notices used to call the sample MIT, which was wrong; they are
  corrected, the Microsoft copyright notice is back in the driver source, and `driver/LICENSE` has the license
  text. The two headers that the driver and the application share (`protocol.h`, `ring.h`) remain MIT. Releases
  up to 0.6.0 keep the license they were published under.

## 0.6.0

The settings window is organised in tabs, and the findings of a code review are fixed. Checked on hardware in
window mode (one half of the foldable panel over DisplayPort, 2560x1440 at 75 Hz, split into two columns, the PC
in normal use). Latency is unchanged from 0.5.2 there: content reaches the panel in 2.7 - 3.1 ms (median; 0.5.2:
2.6 - 2.9 ms), a single cursor move in 3.4 ms (0.5.2: 4.1 ms).

- Settings window: four tabs, so that splitting a display needs only the first one. *Displays* has the status,
  the display map, start / stop, refresh rate, main display and the layout editor. *General* has starting at
  sign-in, updates, install and uninstall. *Advanced* has the display method (automatic, exclusive or window
  mode; this used to be `mode=` in config.ini only), *Prevent tearing*, *Compatibility mode* and the new *Cursor
  updates*. *Debug* has the log folder, `config.ini`, frame statistics in the log (`stats=1`), a 30-second test
  split and *Restore displays*. `Ctrl+Tab` goes through the tabs. What an option does is a tooltip on it.
- Window mode: the low-level mouse hook that keeps the cursor off the parked panel has a thread of its own. It
  shared one with the twice-a-second pass over every window and the display queries, and Windows holds each mouse
  event back until the hook's thread answers. On the test machine the time from a mouse report to the cursor
  moving came out the same before and after (median 0.36 ms, occasional reports 2 - 6 ms in both).
- Window mode: presents that only move the cursor are limited, to 500 a second by default (*Cursor updates* on
  the Advanced tab, `cursor_rate=` in config.ini; `0` is no limit, as before). Each one copies the whole panel
  image, and Windows reports cursor moves at the mouse's polling rate (1000 a second and more). Frames from the
  split monitors are never held back; a cursor move on its own is shown at most one interval (2 ms at the
  default) later. Measured while the mouse moves, without the limit and with the default:

  | mouse reports a second | presents a second | compositor GPU | compositor CPU (of one core) |
  |---|---|---|---|
  | 1000 | 1082 -> 459 | 5.6 % -> 3.7 % | 34 % -> 21 % |
  | about 1800 | 1789 -> 457 | 6.6 % -> 3.8 % | 85 % -> 31 % |
- Settings window: closed to the tray, it no longer polls. It used to read the configuration and query the
  displays every second and enumerate all displays every five seconds; now it wakes for display changes, when
  the tray icon is touched, and for the update check every six hours. Measured with the window hidden: 5.8
  million CPU cycles per second before, 0.02 after.
- In-app install and update: the files are put together under `%ProgramFiles%\SplitDisplay\staging`, which only
  administrators can write to, by an elevated `splitdisplay stage-install`. They used to be unpacked in the
  user's TEMP folder and run elevated from there, where another program of the user could swap them before the
  administrator prompt was answered. A downloaded package must match the SHA-256 GitHub lists for it, and is
  checked again on the copy in the staging folder. `install.ps1` and `SplitDisplaySetup.exe` use the same
  folder for their work files and remove it when they are done.
- Installing over an existing installation keeps the choice made for *Start splitting automatically when I sign
  in* (`splitdisplay autostart keep`); it used to turn it back on.

## 0.5.2

Choosing which split monitor is the Windows primary display (issue #2).

- New *Main display* box in the settings window (`primary=` in a `[PanelN]` section of config.ini): the desktop
  is arranged so that the chosen split monitor sits at the desktop origin, which makes it the primary display.
  The default, *Chosen by Windows*, behaves as before.
- Making another display the primary one in Windows Settings no longer tears the split down in window mode.
  Windows moves the whole desktop for that; the compositor used to take the parked panel's new position for a
  layout change and rebuilt the session, which also put the old primary back. It now follows the panel, and the
  choice is remembered for later sessions.
- The correction that glues a panel's split monitors back together anchored them at the first one. With another
  split monitor as the primary display that left no display at the desktop origin, which Windows rejects
  (`SetDisplayConfig` returned 87). The monitor at the origin is the anchor now, and the parked panel is put
  back in its corner by the same call.
- Not yet tried on a second machine: this build was checked with unit tests of the placement arithmetic and a
  validate-only `SetDisplayConfig` probe, not on a split display.

## 0.5.1

- Same features as 0.5.0. The updater now ignores the symbols archive when it picks the release package to
  install (it took the first .zip of a release).

## 0.5.0

Lower latency and lower GPU cost in window mode, measured on hardware (100 Hz panel, both split monitors busy,
Desktop Duplication timestamps on the real outputs):

| | 0.4.3 | 0.5.0 |
|---|---|---|
| content latency, median / p90 | 9.6 / 10.2 ms | 0.9 / 1.1 ms |
| cursor latency, median | 8.6 ms | 1.9 ms |
| driver frames while moving the mouse (5 s) | 501 | 15 |

- Presents no longer wait for the panel's vblank (`DXGI_PRESENT_ALLOW_TEARING`). Fast motion can show tear lines;
  *Prevent tearing* in the settings window goes back to synced presents.
- Hardware cursor: the driver takes the cursor over from Windows (`IddCxMonitorSetupHardwareCursor`) and the
  compositor draws it on the panel, so mouse moves no longer cost frames from the split monitors. Inverting
  cursors (text beam, magnifier) are drawn as on a real display.
- With the cursor out of the frames, the driver copies only the dirty rectangles again (safe now: they never
  covered the cursor, which is what broke 0.4.0).
- *Compatibility mode* in the settings window restores the 0.4.3 behaviour (OS-drawn cursor, whole frames,
  synced presents) in case something misbehaves on another machine.
- Tried and dropped after measuring: incremental back-buffer updates with `FLIP_SEQUENTIAL` (added a frame of
  latency) and waiting on the frame latency object (made latency worse).

## 0.4.3

Fixes the mouse cursor leaving trails that never cleared, and heavy stutter, in window mode (0.4.0 - 0.4.2).
- Window mode tracked what each swap-chain back buffer already showed, by
  `IDXGISwapChain3::GetCurrentBackBufferIndex`. In D3D11 that call always returns 0 while the
  buffers keep rotating, so every buffer missed some updates and three different, partly stale
  images alternated on screen. The compositor now composes into one persistent canvas and copies
  it to the back buffer at each present (`FLIP_DISCARD` again).
- The driver copied only the dirty rectangles Windows reported, but those do not include the
  software cursor drawn into the frames: cursor moves were lost and old cursor images stayed.
  Every changed frame is copied whole again, as in 0.3.0. Unchanged regions are still skipped.
- The compositor takes the sequence number of the ring slot it actually read, not the one it
  saw a moment earlier.
- Verified on hardware with Desktop Duplication captures of the panel: no cursor trails, and the
  panel keeps up with the split monitors.

## 0.4.2

Fixes "Start split flashes once and does nothing" in 0.4.0 and 0.4.1.
- The session thread inherited the panel's colour profile through the legacy `Wcs*` calls with a
  GDI device name; mscms resolved that through the print spooler and could block until the
  watchdog gave up after 6 s. Colour profiles now go through the display colour APIs
  (adapter LUID + source id) on a background thread that can never hold up a session.
- The driver deleted monitor objects it had already handed back to IddCx, crashing its host on
  every unplug until Windows disabled the device (Code 43).
- Each new frame ring restarted the frame counter, so "wait for a fresh frame" could time out
  ("virtual monitors did not come up"); the counter is now continuous, and the compositor
  also tolerates drivers that restart it.
- A fresh plug no longer triggers a redundant mode update right after arrival.
- Scheduled task XML now validates (0x80041316), so starting from the settings window works
  without a UAC prompt; installed executables are re-signed when upgrading over a local signature.
- The watchdog writes a hang dump before ending a stuck compositor; release builds ship PDBs in a
  separate symbols archive; install scripts are compiled into the app from `release/` instead of
  a hand-maintained copy; installs log to `install.log`.

## 0.4.1

Installer, in-app updater, signing, and dark mode
- Fixed dark mode in the settings window: static labels, edit boxes, dropdowns (`DarkMode_CFD`),
  links, and the layout preview canvas now use dark backgrounds and appropriate text contrast
  instead of painting white `COLOR_WINDOW` boxes under light text.
- Built-in installer and GitHub Releases updater (`updater.cpp`, `Install now` / `Check update` /
  `Upgrade vX.Y.Z` buttons in the settings window and tray menu, plus `splitdisplay install` and
  `splitdisplay update` CLI commands): automatically checks GitHub Releases on startup and every
  6 hours, downloads new releases via WinHTTP with progress feedback, and upgrades in place without
  leaving the app.
- Standalone single-file graphical installer (`SplitDisplay-Setup-v<ver>-x64.exe`) built alongside
  the portable zip archive.
- Authenticode signing: `install.ps1` now strips Mark-of-the-Web (`Zone.Identifier`) and signs
  `splitdisplay.exe` and `sdctl.exe` alongside `SplitDisplayIdd.dll` and `SplitDisplayIdd.cat`
  with the machine-trusted certificate before deleting its private key, eliminating UAC "Unknown
  publisher" warnings on installed binaries. Added `scripts/sign-binaries.ps1` and CI secret hooks
  (`SD_SIGN_PFX_BASE64`) for pre-signing release packages.
- Unprivileged GUI permissions: granted Interactive Users read-only access to the driver's shared
  memory section, signal access to the compositor stop event, and read/execute access on the
  scheduled task so starting/stopping/inspecting the split from the unprivileged settings window
  works without UAC prompts.

## 0.4.0

Frame path
- Dirty-rectangle pipeline (protocol v5): the driver reads IddCx dirty/move information, skips
  no-update frames entirely, and both copy hops move only changed rects. The compositor tracks
  what each back buffer already shows and skips unchanged regions (window mode now uses
  FLIP_SEQUENTIAL so buffer contents survive presents). The full-screen clear per present is gone.
- Exclusive mode copies frames when they arrive and queues the scanout immediately instead of
  waiting for a vblank first, saving up to a frame of latency. GPU/MMCSS priorities now apply
  to the driver and exclusive threads too, not only window mode.
- Refresh rates are carried in milli-Hz end to end (config key `refresh_mhz`, rational in the
  driver modes): fractional panel rates like 59.94 Hz no longer drift against the display.
- Split monitors offer 3/4 and 1/2 scaled modes; the compositor stretches sub-native or rotated
  frames to their region with a small shader blit.

Behaviour
- Refresh-rate changes switch in place (IddCxMonitorUpdateModes + compositor mode re-apply);
  only monitors whose region size changed are re-plugged. Per-region scaling set in Windows
  Settings is remembered (`scales` in config.ini) instead of being overwritten every session.
- Virtual monitor EDIDs report the region's real physical size on the panel, and the panel's
  ICC profile is inherited by its split monitors.
- The settings window runs unprivileged (composing/reverting/logon task relaunch themselves
  elevated), has a tray icon, dark-mode support, a refresh-rate selector, keyboard control of
  split lines, and event-driven status updates.

Robustness
- The compositor watches the driver's heartbeat (a dead UMDF host froze the last frame forever),
  and keys shared handles on a driver epoch so a restarted driver cannot be mistaken for the
  old one. Exclusive mode no longer releases frame reservations while its copies are running.
- Driver: duplicate device nodes can no longer unmap the shared state, failed init no longer
  leaks the one-owner claim, monitor objects are destroyed on departure (leaked before), the
  plug config is seqlock-guarded, and ring slot selection validates shared state.
- Layout engine: distributing a cut now honours every child's minimum size (an outer drag could
  previously squeeze an inner region below 320 px). Found by the new randomized layout tests.
- config.ini / runtime.ini are replaced atomically; logs rotate at 5 MB; crashes write a
  minidump next to the logs; fast user switching no longer starts a competing compositor.

Project
- CI (build + tests), CTest wiring, ring-protocol unit tests, warnings-as-errors and /guard:cf
  + CET hardening flags. The version lives in CMakeLists.txt only (manifest and VERSIONINFO are
  generated from it); the app has an icon. Installer scripts parse pnputil's XML output (its
  text output is localized), verify the one-time signing key is really deleted, and the WDK
  download is hash-pinned.

## 0.3.0

- See the git history.

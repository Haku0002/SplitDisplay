# ![SplitDisplay](assets/splitdisplay.png)

Turn one screen into up to eight Windows monitors. Maximize a window on one part and keep the rest of your screen free.

**[Download for Windows 11](https://github.com/Haku0002/SplitDisplay/releases/latest)** &nbsp; &middot; &nbsp; [Report an issue](https://github.com/Haku0002/SplitDisplay/issues)

**SplitDisplay is free.** This repository is the only place it is published, and the current version is always on
the [releases page](https://github.com/Haku0002/SplitDisplay/releases).

## Get started

1. Run **Setup** from the latest release. Installing the display driver requires administrator access.
2. In **Displays**, select a screen. Choose a preset or drag a divider to adjust the layout.
3. Click **Apply** to save all changes, then **Start split** if needed. **Stop split** restores your screens.

Windows 11 Home and Pro use experimental window mode. If the screen goes black, press **Ctrl+Alt+Shift+F12**.

[Manual](docs/MANUAL.md) &nbsp; &middot; &nbsp; [Credits](CREDITS.md) &nbsp; &middot; &nbsp; [License](LICENSE) &nbsp; &middot; &nbsp; [Driver license](driver/LICENSE)

## Build from source

With Visual Studio 2022 or 2026 (C++), the Windows 11 SDK (26100) and CMake, run in PowerShell from the repository root.

```powershell
.\scripts\fetch-deps.ps1
cmake -S . -B build -A x64
cmake --build build --config Release
```

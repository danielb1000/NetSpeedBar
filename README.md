# NetSpeedBar

A lightweight standalone Windows 10/11 taskbar widget that displays live download/upload speeds and RAM usage, designed to sit cleanly next to **BatteryHub** without modifying BatteryHub.

## Features
- Live download (`↓`) and upload (`↑`) speeds sampled via `GetIfTable2` (`iphlpapi.lib`), with arrows tucked right next to the unit on the right edge.
- Live RAM usage sampled via `GlobalMemoryStatusEx`, displayed as percentage (`48%`) or used GB (`15.4 GB`).
- Direct2D / DirectWrite layered child window (`UpdateLayeredWindow`) with tabular numerals so the width never jitters.
- Automatic placement next to **BatteryHub** (`Left of BatteryHub` by default, or `Next to System Tray`).
- Automatic Windows light/dark taskbar theme tracking, per-monitor DPI scaling, and Explorer restart (`TaskbarCreated`) recovery.
- Hover tooltip with active adapter name, session download/upload totals, and RAM usage (`used / total GB`).
- Right-click context menu (on the taskbar widget or system tray icon):
  - **Units:** `Bytes/s (KB/s, MB/s)` or `Bits/s (Kbps, Mbps)`
  - **RAM:** Toggle `Show RAM`, `Percentage (48%)`, or `Used GB (15.4 GB)`
  - **Position:** `Left of BatteryHub` or `Next to System Tray`
  - **Colored Accents:** toggle colored arrows/RAM label vs monochrome
  - **Show Tray Icon:** toggle notification area icon
  - **Start with Windows:** toggle `HKCU\...\Run` entry
  - **Reset Session Totals** / **Exit**

## Build
Run `build.bat` (requires Visual Studio 2019/2022/2026 C++ x64 tools):
```bat
build.bat
```
This produces `NetSpeedBar.exe` with static CRT (`/MT`) and no external runtime dependencies.

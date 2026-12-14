# NetSpeedBar

A lightweight standalone Windows 10/11 taskbar widget that displays live download/upload speeds and RAM usage, designed to sit cleanly next to **BatteryHub** without modifying BatteryHub.

## Features
- Live download (`↓`) and upload (`↑`) speeds sampled via `GetIfTable2` (`iphlpapi.lib`), with arrows tucked right next to the unit on the right edge.
- Live RAM usage sampled via `GlobalMemoryStatusEx`, displayed as percentage (`48%`) or used GB (`15.4 GB`).
- Direct2D / DirectWrite layered child window (`UpdateLayeredWindow`) with tabular numerals so the width never jitters.
- Automatic placement next to **BatteryHub** (`Left of BatteryHub` by default, or `Next to System Tray`), including **multi-monitor taskbars** (`Shell_SecondaryTrayWnd`).
- Automatic Windows light/dark taskbar theme tracking, per-monitor DPI scaling, and Explorer restart (`TaskbarCreated`) recovery.
- Hover tooltip with active adapter name, session download/upload totals, and RAM usage (`used / total GB`).
- **Left-click popup history card:** Clicking the taskbar widget (or tray icon) opens a live-updating 120-second popup card with numbered Y-axis scales, 30s time grid/ticks, and Download/Upload + RAM % line+area charts. Click outside or press `Esc` to dismiss.
- Right-click context menu (on the taskbar widget or system tray icon):
  - **Units:** `Bytes/s (KB/s, MB/s)` or `Bits/s (Kbps, Mbps)`
  - **RAM:** Toggle `Show RAM`, `Percentage (48%)`, or `Used GB (15.4 GB)`
  - **Position:** `Left of BatteryHub` or `Next to System Tray`
  - **Show on All Monitors:** toggle primary-only vs all taskbars
  - **Colored Accents:** toggle colored arrows/RAM label vs monochrome
  - **Show Tray Icon:** toggle notification area icon
  - **Start with Windows:** toggle `HKCU\...\Run` entry
  - **Reset Session Totals** / **Exit**

## Installing / Running on Another PC
`NetSpeedBar.exe` is a **portable single-file executable**—there is no installer and it needs no extra DLLs or runtimes.

1. Download `NetSpeedBar.exe` from **Releases** (or Actions artifacts), or build from source with `build.bat`.
2. Put `NetSpeedBar.exe` in a permanent folder (e.g. `C:\Tools\NetSpeedBar\NetSpeedBar.exe`) and double-click it to run.
3. *(Optional)* Right-click the taskbar widget and enable **Start with Windows** so it launches automatically at sign-in (`HKCU\Software\Microsoft\Windows\CurrentVersion\Run\NetSpeedBar`).

Settings are stored per-user in `HKCU\Software\NetSpeedBar`. To remove it, uncheck **Start with Windows**, click **Exit**, and delete `NetSpeedBar.exe`.

## Build
Run `build.bat` (requires Visual Studio 2019/2022/2026 C++ x64 tools):
```bat
build.bat
```
This produces `NetSpeedBar.exe` with static CRT (`/MT`) and no external runtime dependencies.

# Gems — Native C++17 Desktop Widget for Google Antigravity

**Gems** (`Gems.exe`) is an ultra-lightweight native Windows desktop widget written in **C++17 (Win32 + GDI+)** that monitors your **Google Antigravity** usage in real time:

- **30 fps animated robot avatar** (`Idle`, `Thinking`, `Working`, `WaitingPermission`) streamed directly from lossless `.rba` binary animations (`~3.3 MB` private RAM, `0%` CPU when Antigravity is closed).
- **Compact dark-glass bar** (`90×28 px` native at 100% scale, resizable from 60% to 250%) displaying:
  - **5-hour session credits** + progress bar
  - **7-day weekly quota `%`** donut chart
- **One-click automatic resynchronization** of your 5-hour balance, weekly `%`, and reset timers from the percentages shown in Antigravity.
- **Anti-interference state stabilizer** (confirmation window + minimum dwell time) eliminating noisy 1-second mode flickers.
- **Auto-open & auto-close** synchronized with `Antigravity.exe` (via Windows startup registry `HKCU\...\Run` and silent 0% CPU standby).
- **Remote-ready screen-off-only power management**: turns off only your monitor after a configurable idle period (30 min by default) when both Antigravity and mouse/keyboard are idle, while keeping the PC and network awake (`ES_SYSTEM_REQUIRED`) so remote prompts from your phone execute immediately and automatically wake the screen.

---

## Table of Contents

1. [Requirements & Installing the C++17 Toolchain](#1-requirements--installing-the-c17-toolchain)
2. [Libraries Used (Zero External Runtime DLLs)](#2-libraries-used-zero-external-runtime-dlls)
3. [Project Architecture](#3-project-architecture)
4. [Building & Running Automated Tests](#4-building--running-automated-tests)
5. [User Guide & Shortcuts](#5-user-guide--shortcuts)
6. [Configuration Reference (`config.json`)](#6-configuration-reference-configjson)
7. [Troubleshooting](#7-troubleshooting)

---

## 1. Requirements & Installing the C++17 Toolchain

### Runtime Requirements (end users)
- **Windows 10 or Windows 11 (64-bit)**
- **No runtime installation required**: `Gems.exe` is statically linked (`-static -static-libgcc -static-libstdc++ -lwinpthread`) and only needs the `assets/` folder next to `Gems.exe`.

### Build Requirements (compiling from source)
To compile `Gems.exe` from the C++17 source code, install **MSYS2 (UCRT64)** and the **MinGW-w64 GCC C++17 compiler** (`g++.exe` + `windres.exe`).

#### Step 1 — Install MSYS2
Open **PowerShell** and run:
```powershell
winget install --id MSYS2.MSYS2 -e --source winget
```
*(Alternatively, download and run the official installer from [msys2.org](https://www.msys2.org/) into the default `C:\msys64` directory.)*

#### Step 2 — Install the UCRT64 C++17 Toolchain (`gcc` / `g++` / `windres`)
Open **PowerShell** (or the **MSYS2 UCRT64** terminal) and run:
```powershell
C:\msys64\usr\bin\bash.exe -lc "pacman -Sy --noconfirm && pacman -S --needed --noconfirm mingw-w64-ucrt-x86_64-gcc"
```

This single package installs:
- `C:\msys64\ucrt64\bin\g++.exe` — GCC C++17 compiler
- `C:\msys64\ucrt64\bin\windres.exe` — Windows resource compiler (embeds `gems.ico` and version metadata)
- `libwinpthread` / `libstdc++` / `libgcc` static archives
- All MinGW-w64 Windows SDK headers and import libraries (`windows.h`, `gdiplus.h`, `commctrl.h`, `shellapi.h`, etc.)

#### Step 3 — Verify Installation
```powershell
C:\msys64\ucrt64\bin\g++.exe --version
C:\msys64\ucrt64\bin\windres.exe --version
```
*(Optional)* Add `C:\msys64\ucrt64\bin` to your Windows `PATH` if you want to invoke `g++` directly from any terminal. `build.ps1` automatically checks `C:\msys64\ucrt64\bin` first, then falls back to `PATH`.

---

## 2. Libraries Used (Zero External Runtime DLLs)

Gems uses **zero third-party frameworks** (no Electron, no Qt, no .NET/WPF, no Python runtime). Every library linked in `build.ps1` is either a standard Windows OS library or statically linked into `Gems.exe`:

| Library Flag | Type | Purpose in Gems |
| :--- | :--- | :--- |
| `-lgdiplus` | Windows OS (`gdiplus.dll`) | Anti-aliased rendering of the dark-glass bar, weekly donut chart, context menu, and 30 fps frame compositing |
| `-luser32` | Windows OS (`user32.dll`) | Layered transparent window (`UpdateLayeredWindow`), timers, mouse/wheel input, `GetLastInputInfo`, `SC_MONITORPOWER` |
| `-lgdi32` | Windows OS (`gdi32.dll`) | 32-bit PBGRA DIB section memory surfaces (`CreateDIBSection`) and device contexts |
| `-lcomctl32` | Windows OS (`comctl32.dll`) | Native tooltips (`TOOLTIPS_CLASSW`) and trackbar sliders in the Settings window |
| `-lshell32` | Windows OS (`shell32.dll`) | Windows system tray icon (`Shell_NotifyIconW`) and command-line parsing (`CommandLineToArgvW`) |
| `-lole32` | Windows OS (`ole32.dll`) | COM/OLE support required by GDI+ |
| `-ladvapi32` | Windows OS (`advapi32.dll`) | Windows Registry read/write (`HKCU\Software\Microsoft\Windows\CurrentVersion\Run`) for auto-start |
| `-static -static-libgcc -static-libstdc++ -lwinpthread` | Statically linked | C++17 standard library & `std::thread` baked directly into `Gems.exe` (~366 KB standalone binary) |

---

## 3. Project Architecture

```text
extension gemini/
├── Gems.exe                  # Compiled standalone C++17 executable (~366 KB)
├── build.ps1                 # Native C++17 + windres build script
├── README.md                 # This documentation
├── assets/
│   ├── gems.ico              # Multi-resolution Gems robot head icon (embedded in Gems.exe)
│   ├── avatar_idle.rba       # 30 fps lossless RLE animation — Idle state
│   ├── avatar_thinking.rba   # 30 fps lossless RLE animation — Thinking state
│   ├── avatar_working.rba    # 30 fps lossless RLE animation — Working state
│   └── avatar_permission.rba # 30 fps lossless RLE animation — WaitingPermission state
└── src_cpp/
    ├── resource.h / gems.rc  # Windows icon & version metadata resource definitions
    ├── models.h              # Core data structures (AppConfig, UsageSnapshot, AgentActivityState)
    ├── storage.h / .cpp      # JSON config persistence (%LOCALAPPDATA%\Gems\config.json) & UTF-8/ISO helpers
    ├── rba_player.h / .cpp   # Zero-allocation streaming RLE decoder for 30 fps .rba animations
    ├── process_tracker.h/.cpp# Antigravity.exe window detection & Windows startup registry helper
    ├── log_monitor.h / .cpp  # Incremental parser for Antigravity transcript.jsonl, cycle resets & AutoResync
    ├── context_menu.h / .cpp # Custom GDI+ "Dark Glass" right-click popup menu
    ├── overlay_window.h/.cpp # Transparent 30 fps layered widget, choreographed transitions & stabilizer
    ├── settings_dialog.h/.cpp# Dark Win32 Settings & Automatic Resynchronization window
    └── main.cpp              # Entry point, single-instance guard, tray icon, screen-off policy & --smoke-test
```

### How `.rba` Streaming Keeps RAM at ~3.3 MB
Instead of loading hundreds of decoded PNGs or video frames into RAM (which would consume 150–300 MB), each `assets/avatar_*.rba` file stores 300 pre-keyed `144×128` PBGRA frames compressed with a custom lossless RLE format and an offset table. `RbaStream` keeps only the current frame in memory (~73 KB) and seeks directly to the next frame at 30.0 fps.

---

## 4. Building & Running Automated Tests

### Compile `Gems.exe`
From the project root in PowerShell:
```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
```
*(If `Gems.exe` is currently running, close it first or pass `-OutPath .\Gems.new.exe` to compile to a separate file.)*

### Run the Automated Smoke Test Suite
`Gems.exe` includes a built-in headless unit and integration test suite (`--smoke-test`) that validates:
1. `PLANNER_RESPONSE` token JSON parsing
2. 5-hour cycle window calculation, auto-reset, and flexible FR/EN duration parsing
3. Automatic 5-hour & weekly balance resynchronization + post-reset offset clearing
4. Lossless RLE decoding of all four 30 fps `.rba` animations
5. Anti-interference state machine and parallel tool `WaitingPermission` detection
6. Off-screen GDI+ / `UpdateLayeredWindow` rendering across all 4 states
7. Embedded `IDI_APPICON` resource loading
8. Screen-off-only idle policy logic (without touching your actual monitor)

Run it from PowerShell:
```powershell
$p = Start-Process -FilePath .\Gems.exe -ArgumentList '--smoke-test' -Wait -PassThru -RedirectStandardOutput .\smoke_out.txt -RedirectStandardError .\smoke_err.txt
Get-Content .\smoke_out.txt
"ExitCode=$($p.ExitCode)"
Remove-Item .\smoke_out.txt, .\smoke_err.txt -ErrorAction SilentlyContinue
```
Expected output:
```text
SMOKE_TEST_OK
ExitCode=0
```

---

## 5. User Guide & Shortcuts

| Action | Result |
| :--- | :--- |
| **Left-click & drag** | Move Gems anywhere on screen (when position is unlocked) |
| **Right-click** (on Gems, bar, or tray icon) | Open the **Dark Glass** quick menu (status badge, scale presets, resync, toggles, settings, quit) |
| **Double-click on Gems** | Cycle through all 4 animations (`Idle` → `Thinking` → `Working` → `WaitingPermission`) for a 5-second preview |
| **Ctrl + Mouse Wheel** | Resize the widget smoothly from **60%** to **250%** |
| **Hover** | View detailed tooltips (robot state, 5h credits & reset countdown, weekly `%` & reset countdown) |

### Automatic Resynchronization
1. Right-click Gems → **Resynchroniser % & resets...**
2. Enter your remaining **5h %** (e.g. `89`), **Weekly %** (e.g. `52`), and reset durations (e.g. `4h 47m`, `1j 20h`) as shown in Antigravity.
3. Click **Synchroniser automatiquement**. Gems aligns your displayed balances immediately and automatically clears the calibration offset as soon as the next 5h or weekly cycle resets.

### Screen-Off-Only Mode (Remote-Ready)
Enabled via **Right-click → Éteindre l'écran seul (30 min)** or in **Paramètres**:
- While Antigravity is open, Gems prevents full Windows sleep (`ES_SYSTEM_REQUIRED`) so your PC and network stay online.
- After the configured idle period (default `30 min`) with both Antigravity `Idle` and no mouse/keyboard activity, Gems turns off **only the monitor** (`SC_MONITORPOWER`).
- As soon as a remote prompt arrives from your phone and Antigravity becomes active, Gems automatically wakes the monitor.

---

## 6. Configuration Reference (`config.json`)

Settings are automatically saved to:
```text
%LOCALAPPDATA%\Gems\config.json
```

| Key | Default | Description |
| :--- | :--- | :--- |
| `BrainDirectory` | `%USERPROFILE%\.gemini\antigravity\brain` | Path to Antigravity conversation logs (`transcript.jsonl`) |
| `CreditBudget` | `100.0` | Estimated 5-hour credit budget |
| `WeeklyCreditBudget` | `295.0` | Estimated 7-day weekly credit budget |
| `LogSyncIntervalSec` | `10` | Seconds between incremental log scans (`1..120`) |
| `ProcessSyncIntervalSec` | `10` | Seconds between `Antigravity.exe` open/close checks (`2..120`) |
| `WidgetScale` | `1.0` | Widget scale factor (`0.60..2.50`, `1.0` = `90×28 px` bar + `75 px` robot) |
| `Opacity` | `0.95` | Window opacity (`0.40..1.00`) |
| `AlwaysOnTop` | `true` | Keep Gems above other windows |
| `LockPosition` | `false` | Prevent accidental dragging |
| `SyncWithAntigravity` | `true` | Auto-start with Windows and auto-open/close with Antigravity |
| `TurnOffScreenOnIdle` | `true` | Turn off monitor only after idle period while keeping PC awake for remote |
| `ScreenOffIdleMinutes` | `30` | Idle minutes before turning off the monitor (`1..480`) |

---

## 7. Troubleshooting

- **Build fails with `g++ introuvable`:** Ensure MSYS2 UCRT64 is installed at `C:\msys64\ucrt64\bin\g++.exe` (see Section 1).
- **Gems does not appear after launching with `--autostart`:** When `SyncWithAntigravity` is enabled, Gems stays in silent 0% CPU standby until `Antigravity.exe` is opened. Double-clicking `Gems.exe` directly overrides standby and shows the widget immediately.
- **Avatar animations do not load:** Verify that the `assets/` folder containing `avatar_idle.rba`, `avatar_thinking.rba`, `avatar_working.rba`, and `avatar_permission.rba` is in the same directory as `Gems.exe`.
- **Credits or percentages drift from Antigravity:** Open **Right-click → Resynchroniser % & resets...**, enter the current remaining percentages shown in Antigravity, and click **Synchroniser automatiquement**.

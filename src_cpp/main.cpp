#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <objidl.h>
#include <gdiplus.h>

#include "models.h"
#include "resource.h"
#include "storage.h"
#include "rba_player.h"
#include "process_tracker.h"
#include "log_monitor.h"
#include "context_menu.h"
#include "overlay_window.h"
#include "settings_dialog.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

// =============================================================================
// main.cpp — Application entry point and lifecycle orchestrator for Gems
// =============================================================================
// Coordinates all components of the application:
//   - Single-instance guard (named Windows Mutex) to prevent duplicate launches.
//   - Per-monitor DPI awareness (1 logical pixel = 1 crisp physical pixel).
//   - Windows system tray icon using the embedded Gems robot head icon and the
//     same modern dark-glass context menu.
//   - Auto-open/auto-close synchronization with Antigravity.exe at the configured
//     interval (ProcessSyncIntervalSec, 10 s default) with 0% CPU standby mode.
//   - Full automated unit/integration test suite (--smoke-test) to verify builds.
// =============================================================================

using namespace gcm;
using namespace Gdiplus;

static const wchar_t* kHostClassName = L"GemsHostWnd";

// Internal messages posted to the main Win32 message loop (UI thread)
enum AppMessages {
    WM_APP_USAGE_UPDATED = WM_APP + 1,  // New data parsed from transcript.jsonl
    WM_APP_SHOW_REQUESTED = WM_APP + 2, // Second instance requesting to show Gems
    WM_APP_TRAY_ICON = WM_APP + 3       // Click on the Gems system tray icon
};

enum HostTimers {
    kTimerLifecycle = 100               // Periodic Antigravity.exe presence check
};

// Loads the official Gems robot head icon embedded in Gems.exe resources.
static HICON LoadGemsTrayIcon(HINSTANCE hInst) {
    int smW = GetSystemMetrics(SM_CXSMICON);
    int smH = GetSystemMetrics(SM_CYSMICON);
    if (smW <= 0) smW = 16;
    if (smH <= 0) smH = 16;
    HICON h = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, smW, smH, LR_DEFAULTCOLOR);
    if (h) return h;
    return LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APPICON));
}

// =============================================================================
// Screen-off-only power management (keeps PC and network awake for remote prompts)
// =============================================================================

// Returns milliseconds elapsed since the last user keyboard or mouse input.
static uint64_t GetUserInputIdleMs() {
    LASTINPUTINFO lii = {};
    lii.cbSize = sizeof(lii);
    if (!GetLastInputInfo(&lii)) return 0;
    // Unsigned 32-bit subtraction safely handles GetTickCount() wraparound after 49 days
    DWORD delta = GetTickCount() - lii.dwTime;
    return (uint64_t)delta;
}

// Turns off only the display monitor without suspending the PC or network stack.
static void TurnOffMonitorOnly() {
    SendNotifyMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, (LPARAM)2);
}

// Wakes the display when a remote prompt reactivates Antigravity.
static void WakeMonitorOnRemoteActivity() {
    SendNotifyMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, (LPARAM)-1);
    // Neutral 0-px mouse move event to reliably wake the monitor on Windows 10/11
    INPUT inp = {};
    inp.type = INPUT_MOUSE;
    inp.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &inp, sizeof(inp));
}

// Pure (unit-testable) policy determining whether to turn off the screen right now:
//   - Option enabled and Antigravity is open
//   - Antigravity strictly Idle for at least thresholdMs
//   - No keyboard/mouse input for at least thresholdMs
//   - Minimum grace period elapsed since Gems startup or last system wake
static bool ShouldTurnOffScreenNow(
    bool optionEnabled,
    bool antigravityOpen,
    bool alreadyTurnedOff,
    AgentActivityState state,
    uint64_t agyIdleMs,
    uint64_t userInputIdleMs,
    uint64_t sinceStartOrWakeMs,
    uint64_t thresholdMs) {
    if (!optionEnabled || !antigravityOpen || alreadyTurnedOff) return false;
    if (state != AgentActivityState::Idle) return false;
    if (thresholdMs == 0) return false;
    return agyIdleMs >= thresholdMs && userInputIdleMs >= thresholdMs && sinceStartOrWakeMs >= thresholdMs;
}

// Main controller wiring together the log monitor, overlay window, settings dialog, and tray icon.
class MonitorApp {
public:
    MonitorApp(HINSTANCE hInst, HANDLE showEvent, bool startedViaAutoStart)
        : _hInst(hInst), _showEvent(showEvent), _startedViaAutoStart(startedViaAutoStart) {}

    ~MonitorApp() { Shutdown(); }

    bool Start() {
        _config = StorageService::LoadConfig();
        StartupRegistryHelper::ApplyAutoStart(_config.SyncWithAntigravity);

        // Invisible message-only host window (HWND_MESSAGE) receiving timers and tray callbacks
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = StaticHostProc;
        wc.hInstance = _hInst;
        wc.lpszClassName = kHostClassName;
        RegisterClassExW(&wc);

        _hostHwnd = CreateWindowExW(0, kHostClassName, L"GemsHost", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, _hInst, this);
        if (!_hostHwnd) return false;

        // Start Antigravity log monitor
        _monitor.reset(new AntigravityLogMonitor(_config));
        _monitor->SetUsageChangedCallback([this](bool pulse) {
            if (pulse) _pulseCounter++;
            if (_hostHwnd) PostMessageW(_hostHwnd, WM_APP_USAGE_UPDATED, (WPARAM)pulse, 0);
        });

        // Wire floating Gems overlay callbacks
        OverlayWindow::Callbacks ocb;
        ocb.onQuickResync = [this]() { OpenSettings(true); };
        ocb.onSyncNow = [this]() { SyncNow(); };
        ocb.onResetNow = [this]() { ResetFromNow(); };
        ocb.onRestoreHistory = [this]() { RestoreFullHistory(); };
        ocb.onOpenSettings = [this]() { OpenSettings(false); };
        ocb.onHideToTray = [this]() { HideForCurrentSession(); };
        ocb.onExit = [this]() { PostQuitMessage(0); };
        ocb.onConfigChanged = [this]() {
            StorageService::SaveConfig(_config);
            StartupRegistryHelper::ApplyAutoStart(_config.SyncWithAntigravity);
            _monitor->UpdateConfig(_config);
            ArmLifecycleTimer();
            CheckAntigravityLifecycle();
            UpdateSystemWakeLock();
            RefreshUi();
        };

        _overlay.reset(new OverlayWindow(&_config, ocb));
        if (!_overlay->Create(_hInst)) return false;

        // Wire settings and resynchronization dialog callbacks
        SettingsDialog::Callbacks scb;
        scb.onSaved = [this]() {
            StartupRegistryHelper::ApplyAutoStart(_config.SyncWithAntigravity);
            _monitor->UpdateConfig(_config);
            _overlay->ApplyConfig();
            ArmLifecycleTimer();
            CheckAntigravityLifecycle();
            UpdateSystemWakeLock();
            RefreshUi();
        };
        scb.onResetNow = [this]() { ResetFromNow(); };
        scb.onRestoreHistory = [this]() { RestoreFullHistory(); };
        _settings.reset(new SettingsDialog(&_config, _monitor.get(), scb));

        _trayIconHandle = LoadGemsTrayIcon(_hInst);

        _startOrWakeTickMs = GetTickCount64();
        _lastAgyActiveTickMs = _startOrWakeTickMs;

        // When launched at Windows startup (--autostart) while Antigravity is closed,
        // start directly in silent standby (0 windows, 0 tray icon, 0% CPU).
        bool agyOpen = AntigravityProcessTracker::IsAntigravityWindowOpen();
        if (!_config.SyncWithAntigravity || agyOpen || !_startedViaAutoStart) {
            if (!agyOpen && !_startedViaAutoStart) _manualStandbyOverride = true;
            EnterActiveState();
        } else {
            _isSessionActive = false;
            _monitor->Pause();
            _overlay->ReleaseVisualResources();
        }

        UpdateSystemWakeLock();
        ArmLifecycleTimer();

        // Lightweight thread waiting for a signal if the user launches Gems.exe while already running
        _waitStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        _showWaitThread = std::thread([this]() {
            HANDLE handles[2] = { _waitStopEvent, _showEvent };
            while (true) {
                DWORD r = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                if (r == WAIT_OBJECT_0 + 1) {
                    if (_hostHwnd) PostMessageW(_hostHwnd, WM_APP_SHOW_REQUESTED, 0, 0);
                } else {
                    break;
                }
            }
        });

        return true;
    }

    void Shutdown() {
        // Restore default Windows sleep policy before exiting Gems
        SetThreadExecutionState(ES_CONTINUOUS);

        if (_waitStopEvent) SetEvent(_waitStopEvent);
        if (_showWaitThread.joinable()) _showWaitThread.join();
        if (_waitStopEvent) { CloseHandle(_waitStopEvent); _waitStopEvent = nullptr; }

        if (_hostHwnd) KillTimer(_hostHwnd, kTimerLifecycle);
        RemoveTrayIcon();
        if (_settings) _settings->Close();
        if (_overlay) _overlay->Destroy();
        _monitor.reset();
        if (_trayIconHandle) { DestroyIcon(_trayIconHandle); _trayIconHandle = nullptr; }
        if (_hostHwnd) { DestroyWindow(_hostHwnd); _hostHwnd = nullptr; }
    }

private:
    // Schedules the Antigravity open/close check timer at the configured interval.
    void ArmLifecycleTimer() {
        if (!_hostHwnd) return;
        UINT intervalMs = (UINT)std::max(2, std::min(120, _config.ProcessSyncIntervalSec)) * 1000U;
        SetTimer(_hostHwnd, kTimerLifecycle, intervalMs, nullptr);
    }

    static LRESULT CALLBACK StaticHostProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        MonitorApp* self = nullptr;
        if (msg == WM_NCCREATE) {
            CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
            self = (MonitorApp*)cs->lpCreateParams;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)self);
            self->_hostHwnd = hwnd;
        } else {
            self = (MonitorApp*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        }
        if (self) return self->HostProc(msg, wp, lp);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT HostProc(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_TIMER:
                if (wp == kTimerLifecycle) {
                    CheckAntigravityLifecycle();
                    CheckScreenPowerPolicy();
                }
                return 0;
            case WM_POWERBROADCAST:
                // On system wake from sleep, reset the idle grace period before turning off the screen
                if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND) {
                    _startOrWakeTickMs = GetTickCount64();
                    _screenTurnedOffByGems = false;
                }
                return TRUE;
            case WM_APP_USAGE_UPDATED:
                RefreshUi();
                CheckScreenPowerPolicy();
                return 0;
            case WM_APP_SHOW_REQUESTED:
                _hiddenForSession = false;
                if (!AntigravityProcessTracker::IsAntigravityWindowOpen()) {
                    _manualStandbyOverride = true;
                }
                EnterActiveState();
                ShowOverlay();
                return 0;
            case WM_APP_TRAY_ICON:
                if (lp == WM_LBUTTONDBLCLK) {
                    ToggleOverlayVisibility();
                } else if (lp == WM_RBUTTONUP) {
                    ShowTrayMenu();
                }
                return 0;
        }
        return DefWindowProcW(_hostHwnd, msg, wp, lp);
    }

    void AddTrayIcon() {
        if (_trayVisible || !_hostHwnd) return;
        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = _hostHwnd;
        nid.uID = 1;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = WM_APP_TRAY_ICON;
        nid.hIcon = _trayIconHandle;
        wcsncpy(nid.szTip, L"Gems", 127);
        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            _trayVisible = true;
            _lastTrayTip = L"Gems";
        }
    }

    void RemoveTrayIcon() {
        if (!_trayVisible || !_hostHwnd) return;
        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = _hostHwnd;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        _trayVisible = false;
    }

    // Updates the tray icon tooltip only when the text changed (avoids redundant IPC calls).
    void UpdateTrayTooltip(const std::wstring& tip) {
        if (!_trayVisible || tip == _lastTrayTip) return;
        _lastTrayTip = tip;
        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = _hostHwnd;
        nid.uID = 1;
        nid.uFlags = NIF_TIP;
        wcsncpy(nid.szTip, tip.c_str(), 127);
        nid.szTip[127] = L'\0';
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    // Reuses the same modern "Dark Glass" menu when right-clicking the Gems tray icon.
    void ShowTrayMenu() {
        POINT pt = {};
        GetCursorPos(&pt);
        UsageSnapshot snap = SnapshotBuilder::BuildFromAntigravity(_config, _monitor->GetLatestUsage(), _pulseCounter.load());
        AgentActivityState st = _overlay ? _overlay->DisplayedState() : snap.ActivityState;

        PopupMenuCommand cmd = DarkContextMenu::ShowModal(_hInst, _hostHwnd, pt, _config, snap, st);
        switch (cmd) {
            case PopupMenuCommand::Scale75: _config.WidgetScale = 0.75; break;
            case PopupMenuCommand::Scale100: _config.WidgetScale = 1.00; break;
            case PopupMenuCommand::Scale125: _config.WidgetScale = 1.25; break;
            case PopupMenuCommand::Scale150: _config.WidgetScale = 1.50; break;
            case PopupMenuCommand::Scale200: _config.WidgetScale = 2.00; break;
            case PopupMenuCommand::QuickResync: ShowOverlay(); OpenSettings(true); return;
            case PopupMenuCommand::SyncNow: SyncNow(); return;
            case PopupMenuCommand::ResetNow: ResetFromNow(); return;
            case PopupMenuCommand::RestoreHistory: RestoreFullHistory(); return;
            case PopupMenuCommand::ToggleTopmost:
                _config.AlwaysOnTop = !_config.AlwaysOnTop;
                break;
            case PopupMenuCommand::ToggleLockPos:
                _config.LockPosition = !_config.LockPosition;
                break;
            case PopupMenuCommand::ToggleSyncAgy:
                _config.SyncWithAntigravity = !_config.SyncWithAntigravity;
                StartupRegistryHelper::ApplyAutoStart(_config.SyncWithAntigravity);
                break;
            case PopupMenuCommand::ToggleScreenOff:
                _config.TurnOffScreenOnIdle = !_config.TurnOffScreenOnIdle;
                _screenTurnedOffByGems = false;
                UpdateSystemWakeLock();
                break;
            case PopupMenuCommand::OpenSettings: OpenSettings(false); return;
            case PopupMenuCommand::HideSession: ToggleOverlayVisibility(); return;
            case PopupMenuCommand::QuitApp: PostQuitMessage(0); return;
            default: return;
        }
        StorageService::SaveConfig(_config);
        if (_overlay) _overlay->ApplyConfig();
        CheckAntigravityLifecycle();
        RefreshUi();
    }

    void CheckAntigravityLifecycle() {
        if (!_config.SyncWithAntigravity) {
            if (!_isSessionActive) EnterActiveState();
            return;
        }
        bool agyOpen = AntigravityProcessTracker::IsAntigravityWindowOpen();
        if (agyOpen) {
            _manualStandbyOverride = false;
            if (!_isSessionActive) EnterActiveState();
        } else {
            if (_manualStandbyOverride) return;
            if (_isSessionActive) EnterStandbyState();
        }
    }

    // Keeps the PC and network awake (ES_SYSTEM_REQUIRED WITHOUT ES_DISPLAY_REQUIRED) while
    // Antigravity is open and the option is enabled: the screen can turn off, while the PC
    // remains ready to immediately execute remote prompts sent from a phone.
    void UpdateSystemWakeLock() {
        bool keepPcAwakeForRemote = _config.TurnOffScreenOnIdle && _isSessionActive;
        if (keepPcAwakeForRemote) {
            SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
        } else {
            SetThreadExecutionState(ES_CONTINUOUS);
        }
    }

    // Monitors joint Antigravity and user inactivity to turn off the display only,
    // then wakes the monitor automatically when a remote prompt activates Antigravity.
    void CheckScreenPowerPolicy() {
        UpdateSystemWakeLock();
        if (!_monitor || !_isSessionActive) return;

        ULONGLONG nowTick = GetTickCount64();
        AggregatedUsage u = _monitor->GetLatestUsage();

        // Detect any new Antigravity log event or active state (Working / Thinking / WaitingPermission)
        bool agyActiveNow = (u.ActivityState != AgentActivityState::Idle);
        bool sawNewLogEvent = (u.LatestActivityUtcMs > 0 && u.LatestActivityUtcMs != _lastObservedAgyEventUtcMs);
        if (sawNewLogEvent) {
            bool hadPrevious = (_lastObservedAgyEventUtcMs > 0);
            _lastObservedAgyEventUtcMs = u.LatestActivityUtcMs;
            if (hadPrevious) {
                _lastAgyActiveTickMs = nowTick;
                if (_screenTurnedOffByGems) {
                    WakeMonitorOnRemoteActivity();
                    _screenTurnedOffByGems = false;
                }
            }
        }
        if (agyActiveNow) {
            _lastAgyActiveTickMs = nowTick;
            if (_screenTurnedOffByGems) {
                WakeMonitorOnRemoteActivity();
                _screenTurnedOffByGems = false;
            }
            return;
        }

        uint64_t userIdleMs = GetUserInputIdleMs();
        // If the user moved the mouse or typed, Windows woke the display: re-arm the cycle
        if (_screenTurnedOffByGems && userIdleMs < 5000ULL) {
            _screenTurnedOffByGems = false;
        }

        if (!_config.TurnOffScreenOnIdle) return;

        uint64_t thresholdMs = (uint64_t)std::max(1, std::min(480, _config.ScreenOffIdleMinutes)) * 60000ULL;
        uint64_t agyIdleFromTick = (nowTick >= _lastAgyActiveTickMs) ? (nowTick - _lastAgyActiveTickMs) : 0ULL;
        uint64_t agyIdleMs = agyIdleFromTick;
        if (u.LatestActivityUtcMs > 0) {
            int64_t nowUtc = UtcNowMs();
            if (nowUtc > u.LatestActivityUtcMs) {
                uint64_t logIdle = (uint64_t)(nowUtc - u.LatestActivityUtcMs);
                // Use the minimum of time since last log and time since last observed active state
                agyIdleMs = std::min(agyIdleFromTick, logIdle);
            }
        }
        uint64_t sinceStartOrWakeMs = (nowTick >= _startOrWakeTickMs) ? (nowTick - _startOrWakeTickMs) : 0ULL;

        bool agyOpen = AntigravityProcessTracker::IsAntigravityWindowOpen();
        if (ShouldTurnOffScreenNow(
                _config.TurnOffScreenOnIdle,
                agyOpen,
                _screenTurnedOffByGems,
                u.ActivityState,
                agyIdleMs,
                userIdleMs,
                sinceStartOrWakeMs,
                thresholdMs)) {
            TurnOffMonitorOnly();
            _screenTurnedOffByGems = true;
        }
    }

    void EnterActiveState() {
        _isSessionActive = true;
        _startOrWakeTickMs = GetTickCount64();
        _lastAgyActiveTickMs = _startOrWakeTickMs;
        _screenTurnedOffByGems = false;
        _monitor->Resume();
        AddTrayIcon();
        _overlay->EnsureVisualResources();
        UpdateSystemWakeLock();
        RefreshUi();
        if (!_hiddenForSession) ShowOverlay();
    }

    void EnterStandbyState() {
        _isSessionActive = false;
        _hiddenForSession = false;
        _screenTurnedOffByGems = false;
        UpdateSystemWakeLock();
        if (_settings) _settings->Close();
        if (_overlay) {
            _overlay->Hide();
            _overlay->ReleaseVisualResources();
        }
        RemoveTrayIcon();
        _monitor->Pause();
        AvatarBank::TrimProcessMemory();
    }

    void SyncNow() {
        _monitor->ScanAndUpdate(true, true);
        CheckAntigravityLifecycle();
        RefreshUi();
    }

    void ResetFromNow() {
        _config.ResetBaselineIsoUtc = FormatIsoUtcMs(UtcNowMs());
        _config.Offset5hCredits = 0.0;
        _config.Offset5hCycleStartIsoUtc.clear();
        _config.OffsetWeeklyCredits = 0.0;
        _config.OffsetWeeklyCycleStartIsoUtc.clear();
        StorageService::SaveConfig(_config);
        _monitor->UpdateConfig(_config);
        RefreshUi();
    }

    void RestoreFullHistory() {
        _config.ResetBaselineIsoUtc.clear();
        _config.Offset5hCredits = 0.0;
        _config.Offset5hCycleStartIsoUtc.clear();
        _config.OffsetWeeklyCredits = 0.0;
        _config.OffsetWeeklyCycleStartIsoUtc.clear();
        StorageService::SaveConfig(_config);
        _monitor->UpdateConfig(_config);
        RefreshUi();
    }

    void OpenSettings(bool focusResync) {
        if (_settings) _settings->ShowOrActivate(_hInst, focusResync);
    }

    void HideForCurrentSession() {
        _hiddenForSession = true;
        if (_overlay) _overlay->Hide();
    }

    void ShowOverlay() {
        _hiddenForSession = false;
        if (_overlay) _overlay->Show();
    }

    void ToggleOverlayVisibility() {
        if (_overlay && _overlay->IsVisible()) HideForCurrentSession();
        else ShowOverlay();
    }

    void RefreshUi() {
        if (!_monitor || !_overlay) return;
        UsageSnapshot snap = SnapshotBuilder::BuildFromAntigravity(_config, _monitor->GetLatestUsage(), _pulseCounter.load());
        _overlay->UpdateSnapshot(snap);

        wchar_t tip[96];
        swprintf(tip, 96, L"Gems — 5h: %ls | Hebdo: %.0f%%", snap.CompactText.c_str(), snap.WeeklyPercent);
        UpdateTrayTooltip(tip);
    }

    HINSTANCE _hInst = nullptr;
    HANDLE _showEvent = nullptr;
    HANDLE _waitStopEvent = nullptr;
    std::thread _showWaitThread;
    bool _startedViaAutoStart = false;

    HWND _hostHwnd = nullptr;
    HICON _trayIconHandle = nullptr;
    bool _trayVisible = false;
    std::wstring _lastTrayTip;

    AppConfig _config;
    std::unique_ptr<AntigravityLogMonitor> _monitor;
    std::unique_ptr<OverlayWindow> _overlay;
    std::unique_ptr<SettingsDialog> _settings;

    std::atomic<int64_t> _pulseCounter{0};
    bool _isSessionActive = false;
    bool _hiddenForSession = false;
    bool _manualStandbyOverride = false;

    // Idle tracking state for automatic screen-off-only power management
    ULONGLONG _startOrWakeTickMs = 0;
    ULONGLONG _lastAgyActiveTickMs = 0;
    int64_t _lastObservedAgyEventUtcMs = 0;
    bool _screenTurnedOffByGems = false;
};

// -----------------------------------------------------------------------------
// Automated unit & integration test suite (--smoke-test)
// -----------------------------------------------------------------------------
static bool RunSmokeTest(HINSTANCE hInst) {
    // 1. Verify token parsing for a PLANNER_RESPONSE line
    StepUsageEntry parsed;
    std::string sampleLine = "{\"step_index\":192,\"source\":\"MODEL\",\"type\":\"PLANNER_RESPONSE\",\"status\":\"DONE\",\"created_at\":\"2026-12-07T18:16:08Z\",\"model\":\"gemini-4-carbon-high\",\"input_tokens\":15333,\"cache_read_tokens\":209646,\"output_tokens\":400}";
    if (!AntigravityLogMonitor::TryParsePlannerResponseLine(sampleLine, UtcNowMs(), parsed) ||
        parsed.InputTokens != 15333 || parsed.CacheReadTokens != 209646 || parsed.OutputTokens != 400) {
        fprintf(stderr, "TryParsePlannerResponseLine failed\n");
        return false;
    }

    // 2. Verify 5h cycle auto-reset and flexible FR/EN duration parser
    int64_t t0 = 0;
    ParseIsoUtcMs("2026-12-07T10:00:00Z", t0);
    std::vector<int64_t> tsList = { t0, t0 + 2LL * 3600000LL, t0 + 45LL * 360000LL };
    int64_t cStart = 0, cReset = 0;
    AntigravityLogMonitor::ComputeCycleWindow(tsList, t0 + 49LL * 360000LL, 5LL * 3600000LL, "", 0, true, cStart, cReset);
    if (cStart != t0 || cReset != t0 + 5LL * 3600000LL) {
        fprintf(stderr, "Active cycle window calculation failed\n");
        return false;
    }
    AntigravityLogMonitor::ComputeCycleWindow(tsList, t0 + 5LL * 3600000LL, 5LL * 3600000LL, "", 0, true, cStart, cReset);
    if (cStart <= t0 + 45LL * 360000LL || cReset != 0) {
        fprintf(stderr, "Expired cycle did not auto-reset to 0\n");
        return false;
    }

    int64_t durMs = 0;
    if (!SnapshotBuilder::TryParseFlexibleDurationMs(L"4 hours, 47 minutes", durMs) || durMs != (4 * 60 + 47) * 60000LL) {
        fprintf(stderr, "Flexible English duration parsing failed\n");
        return false;
    }
    if (!SnapshotBuilder::TryParseFlexibleDurationMs(L"1j 20h", durMs) || durMs != (44 * 60) * 60000LL) {
        fprintf(stderr, "Flexible French duration parsing failed\n");
        return false;
    }

    // 2b. Verify automatic balance resync for 5h (89% remaining -> 11% used) and Weekly (52% -> 48%)
    {
        AppConfig testCfg;
        testCfg.CreditBudget = 100.0;
        testCfg.WeeklyCreditBudget = 295.0;
        SnapshotBuilder::ApplyAutoResync(testCfg, nullptr, 89.0, 52.0, L"4h 47m", L"1j 20h", false);

        AggregatedUsage dummyUsage;
        dummyUsage.BrainDirectoryExists = true;
        ParseIsoUtcMs(testCfg.Offset5hCycleStartIsoUtc, dummyUsage.PrimaryCycleStartUtcMs);
        ParseIsoUtcMs(testCfg.OffsetWeeklyCycleStartIsoUtc, dummyUsage.WeeklyCycleStartUtcMs);
        UsageSnapshot resyncSnap = SnapshotBuilder::BuildFromAntigravity(testCfg, dummyUsage, 1);
        if (std::fabs(resyncSnap.ProgressPercent - 11.0) > 0.2 || std::fabs(resyncSnap.WeeklyPercent - 48.0) > 0.2) {
            fprintf(stderr, "AutoResync balance calibration failed (got %.1f%% / %.1f%%)\n",
                resyncSnap.ProgressPercent, resyncSnap.WeeklyPercent);
            return false;
        }
        // Once the cycle resets (+6h later), the offset must automatically clear back to 0%
        dummyUsage.PrimaryCycleStartUtcMs += 6LL * 3600000LL;
        UsageSnapshot afterResetSnap = SnapshotBuilder::BuildFromAntigravity(testCfg, dummyUsage, 2);
        if (afterResetSnap.ProgressPercent > 0.01) {
            fprintf(stderr, "Cycle offset did not auto-clear after cycle reset\n");
            return false;
        }
    }

    // 3. Verify lossless RLE opening and decoding for all four 30 fps (.rba) animations
    AvatarBank bank;
    std::vector<uint32_t> pxBuf;
    std::vector<uint8_t> scratch;
    AgentActivityState states[4] = {
        AgentActivityState::Working, AgentActivityState::Thinking,
        AgentActivityState::Idle, AgentActivityState::WaitingPermission
    };
    for (int i = 0; i < 4; i++) {
        RbaStream* s = bank.GetStream(states[i]);
        if (!s || s->FrameCount() < 250 || s->Fps() != 30) {
            fprintf(stderr, "RBA animation %d failed to open\n", i);
            return false;
        }
        if (!s->DecodeFrame(0, pxBuf, scratch) || !s->DecodeFrame(150, pxBuf, scratch) || !s->DecodeFrame(299, pxBuf, scratch)) {
            fprintf(stderr, "RBA animation %d failed to decode frames\n", i);
            return false;
        }
    }
    bank.CloseAll();

    // 4. Verify anti-interference filtering and parallel tool calls waiting for permission
    TranscriptCacheItem sim;
    int64_t simT0 = 0;
    ParseIsoUtcMs("2026-12-12T19:00:00Z", simT0);
    AntigravityLogMonitor::ParseTranscriptLines(
        "{\"type\":\"USER_INPUT\",\"status\":\"DONE\",\"created_at\":\"2026-12-12T19:00:00Z\"}\n",
        simT0, sim, false, simT0);
    if (AntigravityLogMonitor::ResolveItemActivityState(&sim, simT0) != AgentActivityState::Thinking) {
        fprintf(stderr, "USER_INPUT should map to Thinking\n");
        return false;
    }

    AntigravityLogMonitor::ParseTranscriptLines(
        "{\"type\":\"PLANNER_RESPONSE\",\"status\":\"DONE\",\"created_at\":\"2026-12-12T19:00:00Z\",\"tool_calls\":[{\"name\":\"update_focus\",\"args\":{}}]}\n",
        simT0, sim, false, simT0 + 500);
    if (AntigravityLogMonitor::ResolveItemActivityState(&sim, simT0 + 600) != AgentActivityState::Thinking) {
        fprintf(stderr, "Meta-only tool call should stay in Thinking\n");
        return false;
    }

    AntigravityLogMonitor::ParseTranscriptLines(
        "{\"type\":\"PLANNER_RESPONSE\",\"status\":\"DONE\",\"created_at\":\"2026-12-12T18:59:45Z\",\"tool_calls\":[{\"name\":\"update_focus\",\"args\":{}},{\"name\":\"write_file\",\"args\":{}},{\"name\":\"run_command\",\"args\":{\"BypassSandbox\":\"true\"}}]}\n",
        simT0, sim, false, simT0 + 1000);
    AntigravityLogMonitor::ParseTranscriptLines(
        "{\"type\":\"GENERIC\",\"status\":\"DONE\",\"created_at\":\"2026-12-12T19:00:01Z\",\"content\":\"Created At: x\\nCompleted At: x\\nOK\"}\n",
        simT0, sim, false, simT0 + 1100);
    if (AntigravityLogMonitor::ResolveItemActivityState(&sim, simT0 + 2000) != AgentActivityState::Working) {
        fprintf(stderr, "Should stay Working right after update_focus finishes\n");
        return false;
    }
    if (AntigravityLogMonitor::ResolveItemActivityState(&sim, simT0 + 4000) != AgentActivityState::WaitingPermission) {
        fprintf(stderr, "Pending BypassSandbox/write_file must transition to WaitingPermission\n");
        return false;
    }

    AntigravityLogMonitor::ParseTranscriptLines(
        "{\"type\":\"GENERIC\",\"status\":\"DONE\",\"created_at\":\"2026-12-12T19:00:10Z\",\"content\":\"Created At: x\\nCompleted At: x\\nCreated file.\"}\n",
        simT0, sim, false, simT0 + 10000);
    if (AntigravityLogMonitor::ResolveItemActivityState(&sim, simT0 + 10500) != AgentActivityState::WaitingPermission) {
        fprintf(stderr, "Should stay WaitingPermission while BypassSandbox command is pending\n");
        return false;
    }

    AntigravityLogMonitor::ParseTranscriptLines(
        "{\"type\":\"GENERIC\",\"status\":\"DONE\",\"created_at\":\"2026-12-12T19:00:20Z\",\"content\":\"Created At: x\\nCompleted At: x\\nCommand exited with code 0.\"}\n",
        simT0, sim, false, simT0 + 20000);
    if (AntigravityLogMonitor::ResolveItemActivityState(&sim, simT0 + 20500) != AgentActivityState::Thinking) {
        fprintf(stderr, "All parallel tools done should map to Thinking\n");
        return false;
    }

    AntigravityLogMonitor::ParseTranscriptLines(
        "{\"type\":\"PLANNER_RESPONSE\",\"status\":\"DONE\",\"created_at\":\"2026-12-12T19:00:25Z\",\"content\":\"Fini!\"}\n",
        simT0, sim, false, simT0 + 25000);
    if (AntigravityLogMonitor::ResolveItemActivityState(&sim, simT0 + 25500) != AgentActivityState::Idle) {
        fprintf(stderr, "Final PLANNER_RESPONSE should map to Idle\n");
        return false;
    }

    // 5. Verify GDI+ / UpdateLayeredWindow rendering of the floating overlay window
    AppConfig cfg;
    AntigravityLogMonitor mon(cfg);
    mon.ScanAndUpdate(false, true);
    UsageSnapshot snap = SnapshotBuilder::BuildFromAntigravity(cfg, mon.GetLatestUsage(), 1);

    OverlayWindow::Callbacks emptyCb;
    OverlayWindow win(&cfg, emptyCb);
    if (!win.Create(hInst)) {
        fprintf(stderr, "OverlayWindow::Create failed\n");
        return false;
    }
    for (int i = 0; i < 4; i++) {
        snap.ActivityState = states[i];
        win.UpdateSnapshot(snap);
        if (!win.RenderFrameOnceForTest()) {
            fprintf(stderr, "RenderFrameOnceForTest failed for state %d\n", i);
            return false;
        }
    }
    win.Destroy();

    // 6. Verify loading the embedded Gems robot head icon resource
    HICON testIcon = LoadGemsTrayIcon(hInst);
    if (!testIcon) {
        fprintf(stderr, "Embedded IDI_APPICON failed to load\n");
        return false;
    }
    DestroyIcon(testIcon);

    // 7. Verify screen-off-only idle policy after 30 min (without touching the real monitor)
    const uint64_t t30 = 30ULL * 60000ULL;
    if (ShouldTurnOffScreenNow(true, true, false, AgentActivityState::Working, t30, t30, t30, t30)) {
        fprintf(stderr, "Must NOT turn off screen while Antigravity is Working\n");
        return false;
    }
    if (ShouldTurnOffScreenNow(true, true, false, AgentActivityState::Idle, t30, 5ULL * 60000ULL, t30, t30)) {
        fprintf(stderr, "Must NOT turn off screen while user recently used mouse/keyboard\n");
        return false;
    }
    if (ShouldTurnOffScreenNow(true, true, false, AgentActivityState::Idle, 10ULL * 60000ULL, t30, t30, t30)) {
        fprintf(stderr, "Must NOT turn off screen if Antigravity was active 10m ago\n");
        return false;
    }
    if (!ShouldTurnOffScreenNow(true, true, false, AgentActivityState::Idle, t30, t30, t30, t30)) {
        fprintf(stderr, "Should turn off screen when both Antigravity and user are idle >= 30m\n");
        return false;
    }
    return true;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int) {
    // Enable per-monitor DPI awareness (crisp rendering without Windows scaling blur)
    typedef BOOL(WINAPI* SetDpiCtxFn)(DPI_AWARENESS_CONTEXT);
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32) {
        auto fn = reinterpret_cast<SetDpiCtxFn>(reinterpret_cast<void*>(GetProcAddress(hUser32, "SetProcessDpiAwarenessContext")));
        if (fn) fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        else SetProcessDPIAware();
    }

    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_WIN95_CLASSES | ICC_BAR_CLASSES };
    InitCommonControlsEx(&icc);

    GdiplusStartupInput gsi;
    ULONG_PTR gdiToken = 0;
    if (GdiplusStartup(&gdiToken, &gsi, nullptr) != Ok) return 1;

    // Parse command-line arguments (--smoke-test or --autostart)
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool isSmokeTest = false;
    bool isAutoStart = false;
    if (argv) {
        for (int i = 1; i < argc; i++) {
            if (wcscmp(argv[i], L"--smoke-test") == 0) isSmokeTest = true;
            else if (wcscmp(argv[i], L"--autostart") == 0) isAutoStart = true;
        }
        LocalFree(argv);
    }

    if (isSmokeTest) {
        bool ok = RunSmokeTest(hInst);
        if (ok) {
            printf("SMOKE_TEST_OK\n");
            fflush(stdout);
        }
        GdiplusShutdown(gdiToken);
        return ok ? 0 : 1;
    }

    // Single-instance guard: if Gems is already running, simply signal it to show itself
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\Gems_SingleInstance");
    DWORD mutexErr = GetLastError();
    HANDLE hShowEvent = CreateEventW(nullptr, FALSE, FALSE, L"Local\\Gems_ShowWindow");

    if (mutexErr == ERROR_ALREADY_EXISTS) {
        if (!isAutoStart && hShowEvent) SetEvent(hShowEvent);
        if (hShowEvent) CloseHandle(hShowEvent);
        if (hMutex) CloseHandle(hMutex);
        GdiplusShutdown(gdiToken);
        return 0;
    }

    int exitCode = 0;
    {
        MonitorApp app(hInst, hShowEvent, isAutoStart);
        if (app.Start()) {
            MSG msg = {};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            exitCode = (int)msg.wParam;
        } else {
            exitCode = 1;
        }
        app.Shutdown();
    }

    if (hShowEvent) CloseHandle(hShowEvent);
    if (hMutex) CloseHandle(hMutex);
    GdiplusShutdown(gdiToken);
    return exitCode;
}

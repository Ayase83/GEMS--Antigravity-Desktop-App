#pragma once
#include "models.h"
#include "log_monitor.h"
#include <functional>

// =============================================================================
// settings_dialog.h — Settings & Automatic Resynchronization Window
// =============================================================================
// Combines in a lightweight dark Win32 window (destroyed immediately on close):
//   1. One-click automatic resynchronization of 5-hour and weekly credit balances
//      and reset timers from the remaining % shown in Antigravity.
//   2. Polling interval configuration (log scan & Antigravity process check).
//   3. Fine calibration of budgets, token rates, scale, opacity, and power options.
// =============================================================================

namespace gcm {

class SettingsDialog {
public:
    struct Callbacks {
        std::function<void()> onSaved;
        std::function<void()> onResetNow;
        std::function<void()> onRestoreHistory;
    };

    SettingsDialog(AppConfig* config, AntigravityLogMonitor* monitor, Callbacks cb);
    ~SettingsDialog();

    // Open or bring the window to front (if focusResync == true, focus the 5h % input)
    void ShowOrActivate(HINSTANCE hInst, bool focusResync = false);
    void Close();
    bool IsOpen() const { return _hwnd != nullptr && IsWindow(_hwnd); }

private:
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT WndProc(UINT msg, WPARAM wp, LPARAM lp);

    void CreateControls(HINSTANCE hInst);
    void LoadFields();
    void SaveIntoConfig();
    void PerformAutoResync();
    void RefreshStatusLabel(const std::wstring& customMsg = L"");
    void UpdateScaleLabel(double scale);

    static std::wstring FormatRemainingAnchor(const std::string& anchorIso, int64_t periodMs, bool oneShotFuture);
    static bool TryParseDoubleW(const std::wstring& s, double& outVal);

    AppConfig* _config = nullptr;
    AntigravityLogMonitor* _monitor = nullptr;
    Callbacks _cb;

    HWND _hwnd = nullptr;
    HFONT _font = nullptr;
    HFONT _fontBold = nullptr;
    HFONT _fontSection = nullptr;
    HBRUSH _bgBrush = nullptr;
    HBRUSH _editBrush = nullptr;

    // Section 1: Quick resynchronization with Antigravity
    HWND _lblStatus = nullptr;
    HWND _edRem5hPct = nullptr;
    HWND _edSync5h = nullptr;
    HWND _edRemWeeklyPct = nullptr;
    HWND _edSyncWeekly = nullptr;
    HWND _chkRecalibrateBudgets = nullptr;

    // Section 2: Sync intervals & manual budgets
    HWND _edLogSyncSec = nullptr;
    HWND _edProcSyncSec = nullptr;
    HWND _edBudget5h = nullptr;
    HWND _edBudgetWeekly = nullptr;
    HWND _edInCost = nullptr;
    HWND _edCacheCost = nullptr;
    HWND _edOutCost = nullptr;
    HWND _edCreditsPerUsd = nullptr;
    HWND _edBrainDir = nullptr;

    // Section 3: Appearance & behavior
    HWND _lblScale = nullptr;
    HWND _slScale = nullptr;
    HWND _slOpacity = nullptr;
    HWND _chkTopmost = nullptr;
    HWND _chkLock = nullptr;
    HWND _chkSyncAgy = nullptr;
    HWND _chkScreenOff = nullptr;
    HWND _edScreenOffMin = nullptr;
};

} // namespace gcm

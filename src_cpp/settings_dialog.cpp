#include "settings_dialog.h"
#include "storage.h"
#include "resource.h"
#include <commctrl.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>

// =============================================================================
// settings_dialog.cpp — Dark Win32 resynchronization and settings interface
// =============================================================================

namespace gcm {

static const wchar_t* kSettingsClassName = L"GemsSettingsWnd";

enum SettingsCtrlIds {
    kIdBtnAutoResync = 2000,
    kIdBtnResetNow = 2001,
    kIdBtnRestore = 2002,
    kIdBtnSave = 2003,
    kIdBtnClose = 2004,
    kIdSlScale = 2005,
    kIdSlOpacity = 2006
};

SettingsDialog::SettingsDialog(AppConfig* config, AntigravityLogMonitor* monitor, Callbacks cb)
    : _config(config), _monitor(monitor), _cb(std::move(cb)) {}

SettingsDialog::~SettingsDialog() {
    Close();
}

void SettingsDialog::ShowOrActivate(HINSTANCE hInst, bool focusResync) {
    if (_hwnd && IsWindow(_hwnd)) {
        ShowWindow(_hwnd, SW_SHOW);
        SetForegroundWindow(_hwnd);
        LoadFields();
        if (focusResync && _edRem5hPct) {
            SetFocus(_edRem5hPct);
            SendMessageW(_edRem5hPct, EM_SETSEL, 0, -1);
        }
        return;
    }

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = StaticWndProc;
    wc.hInstance = hInst;
    wc.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR);
    wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kSettingsClassName;
    RegisterClassExW(&wc);

    _bgBrush = CreateSolidBrush(RGB(17, 24, 39));
    _editBrush = CreateSolidBrush(RGB(15, 23, 42));
    _font = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    _fontSection = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    _fontBold = CreateFontW(-15, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

    int winW = 530, winH = 695;
    int sx = std::max(10, (GetSystemMetrics(SM_CXSCREEN) - winW) / 2);
    int sy = std::max(10, (GetSystemMetrics(SM_CYSCREEN) - winH) / 2);

    _hwnd = CreateWindowExW(
        WS_EX_TOPMOST,
        kSettingsClassName,
        L"Paramètres & Synchronisation — Gems",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        sx, sy, winW, winH,
        nullptr, nullptr, hInst, this);
    if (!_hwnd) return;

    CreateControls(hInst);
    LoadFields();
    ShowWindow(_hwnd, SW_SHOW);
    SetForegroundWindow(_hwnd);
    if (focusResync && _edRem5hPct) {
        SetFocus(_edRem5hPct);
        SendMessageW(_edRem5hPct, EM_SETSEL, 0, -1);
    }
}

void SettingsDialog::Close() {
    if (_hwnd && IsWindow(_hwnd)) {
        DestroyWindow(_hwnd);
    }
    _hwnd = nullptr;
    if (_font) { DeleteObject(_font); _font = nullptr; }
    if (_fontSection) { DeleteObject(_fontSection); _fontSection = nullptr; }
    if (_fontBold) { DeleteObject(_fontBold); _fontBold = nullptr; }
    if (_bgBrush) { DeleteObject(_bgBrush); _bgBrush = nullptr; }
    if (_editBrush) { DeleteObject(_editBrush); _editBrush = nullptr; }
}

static HWND MakeLabel(HWND parent, HINSTANCE hInst, HFONT font, const wchar_t* text, int x, int y, int w, int h) {
    HWND hw = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE, x, y, w, h, parent, nullptr, hInst, nullptr);
    SendMessageW(hw, WM_SETFONT, (WPARAM)font, TRUE);
    return hw;
}

static HWND MakeEdit(HWND parent, HINSTANCE hInst, HFONT font, int x, int y, int w, int h) {
    HWND hw = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, x, y, w, h, parent, nullptr, hInst, nullptr);
    SendMessageW(hw, WM_SETFONT, (WPARAM)font, TRUE);
    return hw;
}

static HWND MakeBtn(HWND parent, HINSTANCE hInst, HFONT font, const wchar_t* text, int id, int x, int y, int w, int h) {
    HWND hw = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, x, y, w, h, parent, (HMENU)(INT_PTR)id, hInst, nullptr);
    SendMessageW(hw, WM_SETFONT, (WPARAM)font, TRUE);
    return hw;
}

static HWND MakeChk(HWND parent, HINSTANCE hInst, HFONT font, const wchar_t* text, int x, int y, int w, int h) {
    HWND hw = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, x, y, w, h, parent, nullptr, hInst, nullptr);
    SendMessageW(hw, WM_SETFONT, (WPARAM)font, TRUE);
    return hw;
}

void SettingsDialog::CreateControls(HINSTANCE hInst) {
    int x = 16, y = 10, fullW = 482, halfW = 235;

    MakeLabel(_hwnd, hInst, _fontBold, L"Gems • Synchronisation & Paramètres", x, y, fullW, 22);
    y += 22;
    _lblStatus = MakeLabel(_hwnd, hInst, _font, L"Connecté", x, y, fullW, 18);
    y += 24;

    // --- SECTION 1: Automatic resynchronization with Antigravity ---
    MakeLabel(_hwnd, hInst, _fontSection, L"1. Resynchronisation automatique des soldes et resets Antigravity", x, y, fullW, 19);
    y += 21;

    MakeLabel(_hwnd, hInst, _font, L"Solde 5h % restant (ex: 89) :", x, y, halfW, 17);
    MakeLabel(_hwnd, hInst, _font, L"Délai avant reset 5h (ex: 4h 47m, vide=auto) :", x + halfW + 12, y, halfW, 17);
    y += 18;
    _edRem5hPct = MakeEdit(_hwnd, hInst, _font, x, y, halfW, 23);
    _edSync5h = MakeEdit(_hwnd, hInst, _font, x + halfW + 12, y, halfW, 23);
    y += 28;

    MakeLabel(_hwnd, hInst, _font, L"Solde Hebdo % restant (ex: 52) :", x, y, halfW, 17);
    MakeLabel(_hwnd, hInst, _font, L"Délai avant reset Hebdo (ex: 1j 20h) :", x + halfW + 12, y, halfW, 17);
    y += 18;
    _edRemWeeklyPct = MakeEdit(_hwnd, hInst, _font, x, y, halfW, 23);
    _edSyncWeekly = MakeEdit(_hwnd, hInst, _font, x + halfW + 12, y, halfW, 23);
    y += 26;

    _chkRecalibrateBudgets = MakeChk(_hwnd, hInst, _font,
        L"Recalibrer aussi automatiquement l'échelle des budgets futurs sur mes logs", x, y, fullW, 20);
    SendMessageW(_chkRecalibrateBudgets, BM_SETCHECK, BST_CHECKED, 0);
    y += 24;

    MakeBtn(_hwnd, hInst, _fontSection, L"Synchroniser automatiquement", kIdBtnAutoResync, x, y, 222, 28);
    MakeBtn(_hwnd, hInst, _font, L"Remettre à 0", kIdBtnResetNow, x + 230, y, 115, 28);
    MakeBtn(_hwnd, hInst, _font, L"Restaurer hist.", kIdBtnRestore, x + 353, y, 129, 28);
    y += 36;

    // --- SECTION 2: Sync intervals & manual budgets ---
    MakeLabel(_hwnd, hInst, _fontSection, L"2. Délais d'actualisation & Calibrage manuel", x, y, fullW, 19);
    y += 21;

    MakeLabel(_hwnd, hInst, _font, L"Délai lecture logs (secondes, 1..120) :", x, y, halfW, 17);
    MakeLabel(_hwnd, hInst, _font, L"Délai vérif. Antigravity ouvert (sec, 2..120) :", x + halfW + 12, y, halfW, 17);
    y += 18;
    _edLogSyncSec = MakeEdit(_hwnd, hInst, _font, x, y, halfW, 23);
    _edProcSyncSec = MakeEdit(_hwnd, hInst, _font, x + halfW + 12, y, halfW, 23);
    y += 28;

    MakeLabel(_hwnd, hInst, _font, L"Budget crédits 5h :", x, y, halfW, 17);
    MakeLabel(_hwnd, hInst, _font, L"Budget crédits Hebdo (7j) :", x + halfW + 12, y, halfW, 17);
    y += 18;
    _edBudget5h = MakeEdit(_hwnd, hInst, _font, x, y, halfW, 23);
    _edBudgetWeekly = MakeEdit(_hwnd, hInst, _font, x + halfW + 12, y, halfW, 23);
    y += 28;

    int qW = 113, qGap = 10;
    MakeLabel(_hwnd, hInst, _font, L"Input ($/1M) :", x, y, qW, 17);
    MakeLabel(_hwnd, hInst, _font, L"Cache ($/1M) :", x + (qW + qGap), y, qW, 17);
    MakeLabel(_hwnd, hInst, _font, L"Output ($/1M) :", x + 2 * (qW + qGap), y, qW, 17);
    MakeLabel(_hwnd, hInst, _font, L"Crédits / $1 :", x + 3 * (qW + qGap), y, qW, 17);
    y += 18;
    _edInCost = MakeEdit(_hwnd, hInst, _font, x, y, qW, 23);
    _edCacheCost = MakeEdit(_hwnd, hInst, _font, x + (qW + qGap), y, qW, 23);
    _edOutCost = MakeEdit(_hwnd, hInst, _font, x + 2 * (qW + qGap), y, qW, 23);
    _edCreditsPerUsd = MakeEdit(_hwnd, hInst, _font, x + 3 * (qW + qGap), y, qW, 23);
    y += 28;

    MakeLabel(_hwnd, hInst, _font, L"Dossier local Antigravity (brain) :", x, y, fullW, 17);
    y += 18;
    _edBrainDir = MakeEdit(_hwnd, hInst, _font, x, y, fullW, 23);
    y += 30;

    // --- SECTION 3: Appearance & behavior ---
    _lblScale = MakeLabel(_hwnd, hInst, _font, L"Taille du widget : 100% (barre 90×28 px, Gems 75 px)", x, y, fullW, 17);
    y += 18;
    _slScale = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_AUTOTICKS,
        x, y, halfW, 24, _hwnd, (HMENU)(INT_PTR)kIdSlScale, hInst, nullptr);
    SendMessageW(_slScale, TBM_SETRANGE, TRUE, MAKELONG(60, 250));
    SendMessageW(_slScale, TBM_SETTICFREQ, 25, 0);

    MakeLabel(_hwnd, hInst, _font, L"Opacité :", x + halfW + 12, y - 18, halfW, 17);
    _slOpacity = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_AUTOTICKS,
        x + halfW + 12, y, halfW, 24, _hwnd, (HMENU)(INT_PTR)kIdSlOpacity, hInst, nullptr);
    SendMessageW(_slOpacity, TBM_SETRANGE, TRUE, MAKELONG(40, 100));
    SendMessageW(_slOpacity, TBM_SETTICFREQ, 10, 0);
    y += 28;

    _chkTopmost = MakeChk(_hwnd, hInst, _font, L"Toujours au premier plan", x, y, 220, 20);
    _chkLock = MakeChk(_hwnd, hInst, _font, L"Verrouiller position", x + 235, y, 220, 20);
    y += 21;
    _chkSyncAgy = MakeChk(_hwnd, hInst, _font, L"S'ouvrir et se fermer automatiquement avec Antigravity", x, y, fullW, 20);
    y += 23;
    _chkScreenOff = MakeChk(_hwnd, hInst, _font, L"Éteindre l'écran seul après inactivité (PC actif pour remote) — délai (min) :", x, y, 422, 22);
    _edScreenOffMin = MakeEdit(_hwnd, hInst, _font, x + 428, y, 54, 22);
    y += 30;

    MakeBtn(_hwnd, hInst, _fontSection, L"Enregistrer", kIdBtnSave, x + fullW - 212, y, 102, 30);
    MakeBtn(_hwnd, hInst, _font, L"Fermer", kIdBtnClose, x + fullW - 100, y, 100, 30);
}

static std::wstring DoubleToW(double v) {
    wchar_t buf[64];
    swprintf(buf, 64, L"%.6g", v);
    return buf;
}

static std::wstring IntToW(int v) {
    wchar_t buf[32];
    swprintf(buf, 32, L"%d", v);
    return buf;
}

static std::wstring GetEditTextW(HWND h) {
    int len = GetWindowTextLengthW(h);
    if (len <= 0) return L"";
    std::wstring s(len + 1, L'\0');
    GetWindowTextW(h, &s[0], len + 1);
    s.resize(len);
    return s;
}

void SettingsDialog::LoadFields() {
    // Pre-fill current remaining % so the user immediately sees the synced state
    if (_monitor) {
        UsageSnapshot snap = SnapshotBuilder::BuildFromAntigravity(*_config, _monitor->GetLatestUsage(), 0);
        int rem5h = (int)std::lround(std::max(0.0, 100.0 - snap.ProgressPercent));
        int rem7d = (int)std::lround(std::max(0.0, 100.0 - snap.WeeklyPercent));
        SetWindowTextW(_edRem5hPct, IntToW(rem5h).c_str());
        SetWindowTextW(_edRemWeeklyPct, IntToW(rem7d).c_str());
    }

    SetWindowTextW(_edSync5h, FormatRemainingAnchor(_config->Anchor5hResetIsoUtc, 5LL * 3600LL * 1000LL, true).c_str());
    SetWindowTextW(_edSyncWeekly, FormatRemainingAnchor(_config->AnchorWeeklyResetIsoUtc, 7LL * 24LL * 3600LL * 1000LL, false).c_str());

    SetWindowTextW(_edLogSyncSec, IntToW(_config->LogSyncIntervalSec).c_str());
    SetWindowTextW(_edProcSyncSec, IntToW(_config->ProcessSyncIntervalSec).c_str());

    SetWindowTextW(_edBrainDir, Utf8ToWide(_config->BrainDirectory).c_str());
    SetWindowTextW(_edBudget5h, DoubleToW(_config->CreditBudget).c_str());
    SetWindowTextW(_edBudgetWeekly, DoubleToW(_config->WeeklyCreditBudget).c_str());
    SetWindowTextW(_edInCost, DoubleToW(_config->InputCostPer1M).c_str());
    SetWindowTextW(_edCacheCost, DoubleToW(_config->CacheCostPer1M).c_str());
    SetWindowTextW(_edOutCost, DoubleToW(_config->OutputCostPer1M).c_str());
    SetWindowTextW(_edCreditsPerUsd, DoubleToW(_config->CreditsPerDollar).c_str());

    int scalePos = (int)std::lround(_config->WidgetScale * 100.0);
    SendMessageW(_slScale, TBM_SETPOS, TRUE, scalePos);
    UpdateScaleLabel(_config->WidgetScale);

    int opPos = (int)std::lround(_config->Opacity * 100.0);
    SendMessageW(_slOpacity, TBM_SETPOS, TRUE, opPos);

    SendMessageW(_chkTopmost, BM_SETCHECK, _config->AlwaysOnTop ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(_chkLock, BM_SETCHECK, _config->LockPosition ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(_chkSyncAgy, BM_SETCHECK, _config->SyncWithAntigravity ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(_chkScreenOff, BM_SETCHECK, _config->TurnOffScreenOnIdle ? BST_CHECKED : BST_UNCHECKED, 0);
    SetWindowTextW(_edScreenOffMin, IntToW(_config->ScreenOffIdleMinutes).c_str());

    RefreshStatusLabel();
}

void SettingsDialog::RefreshStatusLabel(const std::wstring& customMsg) {
    if (!_lblStatus || !_monitor) return;
    if (!customMsg.empty()) {
        SetWindowTextW(_lblStatus, customMsg.c_str());
        return;
    }
    AggregatedUsage u = _monitor->GetLatestUsage();
    if (!u.BrainDirectoryExists) {
        std::wstring msg = L"Dossier brain non trouvé : " + Utf8ToWide(_config->BrainDirectory);
        SetWindowTextW(_lblStatus, msg.c_str());
        return;
    }
    UsageSnapshot snap = SnapshotBuilder::BuildFromAntigravity(*_config, u, 0);
    wchar_t buf[320];
    swprintf(buf, 320, L"Actuel — 5h : %ls%ls (%.0f%% restants) • Hebdo : %.0f%% utilisés (%.0f%% restants) • %ls",
        snap.PrimaryValueText.c_str(), snap.BudgetText.c_str(),
        std::max(0.0, 100.0 - snap.ProgressPercent),
        snap.WeeklyPercent,
        std::max(0.0, 100.0 - snap.WeeklyPercent),
        snap.ResetSummaryLine.c_str());
    SetWindowTextW(_lblStatus, buf);
}

void SettingsDialog::UpdateScaleLabel(double scale) {
    if (!_lblScale) return;
    int pct = (int)std::lround(scale * 100.0);
    int bw = (int)std::lround(90.0 * scale);
    int bh = (int)std::lround(28.0 * scale);
    int rh = (int)std::lround(75.0 * scale);
    wchar_t buf[160];
    swprintf(buf, 160, L"Taille : %d%% (barre %d×%d px, Gems %d px)", pct, bw, bh, rh);
    SetWindowTextW(_lblScale, buf);
}

std::wstring SettingsDialog::FormatRemainingAnchor(const std::string& anchorIso, int64_t periodMs, bool oneShotFuture) {
    int64_t anchorMs = 0;
    if (anchorIso.empty() || !ParseIsoUtcMs(anchorIso, anchorMs)) return L"";
    int64_t nowMs = UtcNowMs();
    int64_t nextReset = anchorMs;
    if (oneShotFuture) {
        if (nowMs >= anchorMs) return L"";
    } else {
        int64_t cycles = (int64_t)std::floor((double)(nowMs - anchorMs) / (double)periodMs);
        nextReset = anchorMs + (cycles + 1) * periodMs;
    }
    int64_t remMins = std::max<int64_t>(1, (int64_t)std::ceil((double)(nextReset - nowMs) / 60000.0));
    int totalHours = (int)(remMins / 60);
    int mins = (int)(remMins % 60);
    wchar_t buf[64];
    if (totalHours >= 24) {
        swprintf(buf, 64, L"%dj %dh %02dm", totalHours / 24, totalHours % 24, mins);
    } else if (totalHours > 0) {
        swprintf(buf, 64, L"%dh %02dm", totalHours, mins);
    } else {
        swprintf(buf, 64, L"%dm", mins);
    }
    return buf;
}

bool SettingsDialog::TryParseDoubleW(const std::wstring& s, double& outVal) {
    std::string u = WideToUtf8(s);
    // Strip any trailing '%' symbol (e.g. "89%")
    for (char& c : u) {
        if (c == ',') c = '.';
        if (c == '%') c = ' ';
    }
    const char* p = u.c_str();
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') return false;
    char* endPtr = nullptr;
    double v = strtod(p, &endPtr);
    if (endPtr == p) return false;
    outVal = v;
    return true;
}

// Runs automatic resynchronization of 5h/weekly credit balances and reset timers.
void SettingsDialog::PerformAutoResync() {
    // Save any pending changes to intervals, rates, or appearance first
    SaveIntoConfig();

    double rem5h = -1.0;
    double remWeekly = -1.0;
    double parsed = 0.0;
    if (TryParseDoubleW(GetEditTextW(_edRem5hPct), parsed)) {
        rem5h = std::max(0.0, std::min(100.0, parsed));
    }
    if (TryParseDoubleW(GetEditTextW(_edRemWeeklyPct), parsed)) {
        remWeekly = std::max(0.0, std::min(100.0, parsed));
    }

    bool recalib = (SendMessageW(_chkRecalibrateBudgets, BM_GETCHECK, 0, 0) == BST_CHECKED);
    std::wstring summary = SnapshotBuilder::ApplyAutoResync(
        *_config,
        _monitor,
        rem5h,
        remWeekly,
        GetEditTextW(_edSync5h),
        GetEditTextW(_edSyncWeekly),
        recalib);

    StorageService::SaveConfig(*_config);
    LoadFields();
    RefreshStatusLabel(summary);
    if (_cb.onSaved) _cb.onSaved();
}

void SettingsDialog::SaveIntoConfig() {
    double dVal = 0.0;
    std::wstring brain = GetEditTextW(_edBrainDir);
    _config->BrainDirectory = brain.empty() ? WideToUtf8(GetDefaultBrainDirectoryW()) : WideToUtf8(brain);

    if (TryParseDoubleW(GetEditTextW(_edLogSyncSec), dVal)) {
        _config->LogSyncIntervalSec = std::max(1, std::min(120, (int)std::lround(dVal)));
    }
    if (TryParseDoubleW(GetEditTextW(_edProcSyncSec), dVal)) {
        _config->ProcessSyncIntervalSec = std::max(2, std::min(120, (int)std::lround(dVal)));
    }

    if (TryParseDoubleW(GetEditTextW(_edBudget5h), dVal) && dVal > 0) _config->CreditBudget = dVal;
    if (TryParseDoubleW(GetEditTextW(_edBudgetWeekly), dVal) && dVal > 0) _config->WeeklyCreditBudget = dVal;
    if (TryParseDoubleW(GetEditTextW(_edInCost), dVal) && dVal >= 0) _config->InputCostPer1M = dVal;
    if (TryParseDoubleW(GetEditTextW(_edCacheCost), dVal) && dVal >= 0) _config->CacheCostPer1M = dVal;
    if (TryParseDoubleW(GetEditTextW(_edOutCost), dVal) && dVal >= 0) _config->OutputCostPer1M = dVal;
    if (TryParseDoubleW(GetEditTextW(_edCreditsPerUsd), dVal) && dVal > 0) _config->CreditsPerDollar = dVal;

    int scPos = (int)SendMessageW(_slScale, TBM_GETPOS, 0, 0);
    _config->WidgetScale = std::max(0.6, std::min(2.5, scPos / 100.0));
    int opPos = (int)SendMessageW(_slOpacity, TBM_GETPOS, 0, 0);
    _config->Opacity = std::max(0.4, std::min(1.0, opPos / 100.0));

    _config->AlwaysOnTop = (SendMessageW(_chkTopmost, BM_GETCHECK, 0, 0) == BST_CHECKED);
    _config->LockPosition = (SendMessageW(_chkLock, BM_GETCHECK, 0, 0) == BST_CHECKED);
    _config->SyncWithAntigravity = (SendMessageW(_chkSyncAgy, BM_GETCHECK, 0, 0) == BST_CHECKED);
    _config->TurnOffScreenOnIdle = (SendMessageW(_chkScreenOff, BM_GETCHECK, 0, 0) == BST_CHECKED);
    if (TryParseDoubleW(GetEditTextW(_edScreenOffMin), dVal)) {
        _config->ScreenOffIdleMinutes = std::max(1, std::min(480, (int)std::lround(dVal)));
    }

    // Update reset timers if edited via the standard Save button
    std::wstring s5 = GetEditTextW(_edSync5h);
    int64_t durMs = 0;
    if (s5.empty()) {
        _config->Anchor5hResetIsoUtc.clear();
    } else if (SnapshotBuilder::TryParseFlexibleDurationMs(s5, durMs)) {
        _config->Anchor5hResetIsoUtc = FormatIsoUtcMs(UtcNowMs() + durMs);
    }

    std::wstring s7 = GetEditTextW(_edSyncWeekly);
    if (!s7.empty() && SnapshotBuilder::TryParseFlexibleDurationMs(s7, durMs)) {
        _config->AnchorWeeklyResetIsoUtc = FormatIsoUtcMs(UtcNowMs() + durMs);
    }
}

LRESULT CALLBACK SettingsDialog::StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    SettingsDialog* self = nullptr;
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        self = (SettingsDialog*)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)self);
        self->_hwnd = hwnd;
    } else {
        self = (SettingsDialog*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    }
    if (self) return self->WndProc(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT SettingsDialog::WndProc(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND: {
            RECT rc = {};
            GetClientRect(_hwnd, &rc);
            FillRect((HDC)wp, &rc, _bgBrush);
            return 1;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC hdc = (HDC)wp;
            HWND ctrl = (HWND)lp;
            SetTextColor(hdc, ctrl == _lblStatus ? RGB(125, 211, 252) : RGB(226, 232, 240));
            SetBkColor(hdc, RGB(17, 24, 39));
            return (LRESULT)_bgBrush;
        }
        case WM_CTLCOLOREDIT: {
            HDC hdc = (HDC)wp;
            SetTextColor(hdc, RGB(255, 255, 255));
            SetBkColor(hdc, RGB(15, 23, 42));
            return (LRESULT)_editBrush;
        }
        case WM_HSCROLL:
            if ((HWND)lp == _slScale) {
                int pos = (int)SendMessageW(_slScale, TBM_GETPOS, 0, 0);
                UpdateScaleLabel(pos / 100.0);
            }
            return 0;

        case WM_COMMAND: {
            int id = LOWORD(wp);
            if (id == kIdBtnAutoResync) {
                PerformAutoResync();
            } else if (id == kIdBtnResetNow) {
                if (_cb.onResetNow) _cb.onResetNow();
                LoadFields();
            } else if (id == kIdBtnRestore) {
                if (_cb.onRestoreHistory) _cb.onRestoreHistory();
                LoadFields();
            } else if (id == kIdBtnSave) {
                SaveIntoConfig();
                StorageService::SaveConfig(*_config);
                if (_cb.onSaved) _cb.onSaved();
                LoadFields();
                RefreshStatusLabel(L"Paramètres enregistrés et appliqués !");
            } else if (id == kIdBtnClose) {
                DestroyWindow(_hwnd);
            }
            return 0;
        }

        case WM_CLOSE:
            DestroyWindow(_hwnd);
            return 0;

        case WM_DESTROY:
            _hwnd = nullptr;
            return 0;
    }
    return DefWindowProcW(_hwnd, msg, wp, lp);
}

} // namespace gcm

#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <string>
#include <vector>

// =============================================================================
// models.h — Shared data models and utility helpers for Gems
// =============================================================================
// Contains:
//   - Visual status enums (alert colors and the 4 robot activity states).
//   - UTC timestamp conversions (Windows FILETIME <-> Unix ms <-> ISO-8601).
//   - UTF-8 <-> UTF-16 string conversion helpers and French number formatting.
//   - Configuration (AppConfig), raw aggregated metrics (AggregatedUsage),
//     and render-ready UI snapshots (UsageSnapshot).
// =============================================================================

namespace gcm {

// Color alert level for the 5h progress bar and 7-day weekly pie chart
enum class StatusLevel {
    Ok = 0,       // Green / Cyan-Blue: normal usage (< 70%)
    Warning = 1,  // Orange: elevated usage (70% to 89%)
    Error = 2,    // Red: quota nearly exhausted (>= 90%) or error
    Idle = 3      // Slate gray: directory not found or idle
};

// The 4 animated states of Gems (mapped to the 4 30-fps .rba files)
enum class AgentActivityState {
    Idle = 0,              // Sleeping with "z Z Z"
    Thinking = 1,          // Thinking with "...?"
    Working = 2,           // Juggling the Antigravity "A" coin
    WaitingPermission = 3  // Holding a locked file icon with "!"
};

// -----------------------------------------------------------------------------
// UTC time helpers (Unix epoch in milliseconds since 1970-01-01)
// -----------------------------------------------------------------------------

// Converts a Windows FILETIME (100-ns intervals since 1601) to Unix UTC milliseconds (0 if unset).
inline int64_t FileTimeToUnixMs(const FILETIME& ft) {
    ULARGE_INTEGER uli;
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    // Offset between 1601-01-01 and 1970-01-01 in 100-nanosecond ticks
    if (uli.QuadPart < 116444736000000000ULL) return 0;
    return (int64_t)((uli.QuadPart - 116444736000000000ULL) / 10000ULL);
}

// Converts Unix UTC milliseconds to a Windows FILETIME structure.
inline FILETIME UnixMsToFileTime(int64_t ms) {
    FILETIME ft = {0, 0};
    if (ms <= 0) return ft;
    ULARGE_INTEGER uli;
    uli.QuadPart = (uint64_t)ms * 10000ULL + 116444736000000000ULL;
    ft.dwLowDateTime = uli.LowPart;
    ft.dwHighDateTime = uli.HighPart;
    return ft;
}

// Returns the current system time in UTC milliseconds.
inline int64_t UtcNowMs() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return FileTimeToUnixMs(ft);
}

// Parses an ISO-8601 timestamp (e.g. "2026-12-12T19:14:22.123Z" or with "+01:00" offset)
// into Unix UTC milliseconds.
inline bool ParseIsoUtcMs(const std::string& iso, int64_t& outMs) {
    outMs = 0;
    if (iso.size() < 19) return false;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) < 6) {
        return false;
    }

    // Optional fractional milliseconds after the decimal point
    int ms = 0;
    size_t dot = iso.find('.', 19);
    if (dot != std::string::npos) {
        int mult = 100;
        for (size_t i = dot + 1; i < iso.size() && mult >= 1 && iso[i] >= '0' && iso[i] <= '9'; i++) {
            ms += (iso[i] - '0') * mult;
            mult /= 10;
        }
    }

    // Optional explicit timezone offset (+HH:MM or -HH:MM)
    int tzOffsetMin = 0;
    size_t tPos = iso.find('T');
    if (tPos != std::string::npos) {
        size_t plusPos = iso.find('+', tPos + 8);
        size_t minusPos = iso.find('-', tPos + 8);
        size_t tzPos = (plusPos != std::string::npos) ? plusPos : minusPos;
        if (tzPos != std::string::npos) {
            int tzh = 0, tzm = 0;
            int sign = (iso[tzPos] == '-') ? -1 : 1;
            if (sscanf(iso.c_str() + tzPos + 1, "%d:%d", &tzh, &tzm) >= 1) {
                tzOffsetMin = sign * (tzh * 60 + tzm);
            }
        }
    }

    SYSTEMTIME st = {};
    st.wYear = (WORD)y;
    st.wMonth = (WORD)mo;
    st.wDay = (WORD)d;
    st.wHour = (WORD)h;
    st.wMinute = (WORD)mi;
    st.wSecond = (WORD)s;
    st.wMilliseconds = (WORD)ms;

    FILETIME ft;
    if (!SystemTimeToFileTime(&st, &ft)) return false;
    outMs = FileTimeToUnixMs(ft) - (int64_t)tzOffsetMin * 60000LL;
    return outMs > 0;
}

// Formats Unix UTC milliseconds into standard ISO-8601 ("YYYY-MM-DDTHH:MM:SS.mmmZ").
inline std::string FormatIsoUtcMs(int64_t unixMs) {
    if (unixMs <= 0) return "";
    FILETIME ft = UnixMsToFileTime(unixMs);
    SYSTEMTIME st = {};
    FileTimeToSystemTime(&ft, &st);
    char buf[40];
    snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return std::string(buf);
}

// -----------------------------------------------------------------------------
// String, path, and formatting helpers
// -----------------------------------------------------------------------------

// Converts a UTF-8 std::string to a Windows UTF-16 std::wstring.
inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

// Converts a Windows UTF-16 std::wstring to a UTF-8 std::string.
inline std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

// Returns the directory containing the running Gems.exe binary.
inline std::wstring GetExeDirectory() {
    wchar_t buf[MAX_PATH * 2];
    DWORD len = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    std::wstring p(buf, len);
    size_t slash = p.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? p.substr(0, slash) : L".";
}

// Returns the default Google Antigravity local transcript directory:
// %USERPROFILE%\.gemini\antigravity\brain
inline std::wstring GetDefaultBrainDirectoryW() {
    wchar_t home[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROFILE, nullptr, SHGFP_TYPE_CURRENT, home))) {
        return std::wstring(home) + L"\\.gemini\\antigravity\\brain";
    }
    return L".";
}

// Formats a floating-point value in French locale style (integer if whole, otherwise 1 decimal with comma: "11,4").
inline std::wstring FormatNumberFr(double val) {
    wchar_t buf[64];
    if (std::fabs(val - std::round(val)) < 0.05) {
        long long iv = (long long)std::llround(val);
        swprintf(buf, 64, L"%lld", iv);
        return buf;
    }
    swprintf(buf, 64, L"%.1f", val);
    std::wstring s(buf);
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == L'.') s[i] = L',';
    }
    return s;
}

// Converts a raw model identifier (e.g. "gemini-4-carbon-high")
// into a human-readable display string (e.g. "Gemini 4 Carbon (High)").
inline std::wstring PrettifyModelName(const std::string& raw) {
    if (raw.empty()) return L"Antigravity";
    std::string s = raw;
    if (s.rfind("models/", 0) == 0) s = s.substr(7);
    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == '-' || s[i] == '_')) i++;
        size_t start = i;
        while (i < s.size() && s[i] != '-' && s[i] != '_') i++;
        if (i <= start) break;
        std::string tok = s.substr(start, i - start);
        if (!out.empty()) out.push_back(' ');
        std::string low = tok;
        for (char& c : low) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (low == "xhigh") out += "(XHigh)";
        else if (low == "high") out += "(High)";
        else if (low == "medium") out += "(Med)";
        else if (low == "low") out += "(Low)";
        else {
            if (!tok.empty() && tok[0] >= 'a' && tok[0] <= 'z') tok[0] = (char)(tok[0] - 'a' + 'A');
            out += tok;
        }
    }
    return out.empty() ? L"Antigravity" : Utf8ToWide(out);
}

// -----------------------------------------------------------------------------
// Core configuration and usage tracking structures
// -----------------------------------------------------------------------------

// Persistent configuration stored in %LOCALAPPDATA%\Gems\config.json
struct AppConfig {
    // Reference credit budgets (default 100 for 5h so the bar reads directly as % used)
    double CreditBudget = 100.0;
    double WeeklyCreditBudget = 295.0;

    // Floating widget appearance and behavior preferences
    bool AlwaysOnTop = true;           // Keep Gems pinned above other windows
    bool LockPosition = false;         // Prevent mouse dragging
    bool SyncWithAntigravity = true;   // Auto-show / auto-standby with Antigravity.exe
    double Opacity = 0.96;             // Overall window opacity (0.40 to 1.00)
    double WidgetScale = 1.0;          // UI scale factor (0.60 = 60% to 2.50 = 250%)
    double WindowLeft = -1.0;          // Saved screen X position (-1 = bottom-right default)
    double WindowTop = -1.0;           // Saved screen Y position

    // Antigravity logs directory and cycle reset anchors
    std::string BrainDirectory;
    std::string ResetBaselineIsoUtc;       // Manual "Reset from now" baseline timestamp
    std::string Anchor5hResetIsoUtc;       // One-shot next 5h reset override (reverts to auto once passed)
    std::string AnchorWeeklyResetIsoUtc;   // Recurring 7-day weekly reset anchor

    // Cycle-scoped balance offsets produced by quick % resynchronization.
    // Automatically drop to 0 as soon as the 5h or 7-day cycle resets.
    double Offset5hCredits = 0.0;
    std::string Offset5hCycleStartIsoUtc;
    double OffsetWeeklyCredits = 0.0;
    std::string OffsetWeeklyCycleStartIsoUtc;

    // Polling intervals (in seconds) to keep CPU usage minimal
    int LogSyncIntervalSec = 10;       // Fallback log scan interval (default: 10 s)
    int ProcessSyncIntervalSec = 10;   // Antigravity.exe window check interval (default: 10 s)

    // Screen-off power policy (turns off monitor only; keeps PC awake for remote prompts)
    bool TurnOffScreenOnIdle = true;   // Turn off display when Antigravity & user are idle
    int ScreenOffIdleMinutes = 30;     // Idle duration in minutes before turning off monitor (default: 30)

    // Token-to-USD-to-Credits pricing calibration
    double InputCostPer1M = 1.25;
    double CacheCostPer1M = 0.125;
    double OutputCostPer1M = 5.00;
    double CreditsPerDollar = 12.5;

    AppConfig() {
        BrainDirectory = WideToUtf8(GetDefaultBrainDirectoryW());
    }
};

// Single billable model response ("PLANNER_RESPONSE") parsed from transcript.jsonl
struct StepUsageEntry {
    int StepIndex = -1;
    int64_t CreatedAtUtcMs = 0;
    std::string Model;
    int64_t InputTokens = 0;
    int64_t CacheReadTokens = 0;
    int64_t OutputTokens = 0;
};

// Raw aggregated token and cost metrics for both the 5-hour and 7-day cycles
struct AggregatedUsage {
    // Active 5-hour session metrics
    int64_t TotalInputTokens = 0;
    int64_t TotalCacheReadTokens = 0;
    int64_t TotalOutputTokens = 0;
    int64_t CurrentContextTokens = 0;
    int StepCount = 0;
    int ConversationCount = 0;
    double TotalEstimatedUsd = 0.0;
    std::string LastModel;

    // Computed cycle window bounds (UTC milliseconds)
    int64_t OldestStepInWindowUtcMs = 0;
    int64_t LatestStepUtcMs = 0;
    int64_t PrimaryCycleStartUtcMs = 0;
    int64_t PrimaryResetAtUtcMs = 0;
    int64_t WeeklyCycleStartUtcMs = 0;
    int64_t WeeklyResetAtUtcMs = 0;

    // Live Antigravity agent activity state
    AgentActivityState ActivityState = AgentActivityState::Idle;
    int64_t LatestActivityUtcMs = 0;   // UTC timestamp of the most recent activity event
    bool BrainDirectoryExists = false;
    std::string ErrorMessage;

    // Cumulative 7-day weekly cycle metrics
    int64_t WeeklyInputTokens = 0;
    int64_t WeeklyCacheReadTokens = 0;
    int64_t WeeklyOutputTokens = 0;
    int WeeklyStepCount = 0;
    double WeeklyEstimatedUsd = 0.0;
};

// Formatted UI snapshot ready to render in the overlay window and context menu
struct UsageSnapshot {
    std::wstring HeaderTitle = L"Antigravity";
    std::wstring PrimaryValueText = L"0";
    std::wstring BudgetText = L"/100";
    std::wstring CompactText = L"0/100 cr";
    std::wstring ResetSummaryLine = L"5h : auto • Hebdo : prêt";
    double ProgressPercent = 0.0;
    StatusLevel Level = StatusLevel::Ok;
    double WeeklyPercent = 0.0;
    StatusLevel WeeklyLevel = StatusLevel::Ok;
    AgentActivityState ActivityState = AgentActivityState::Idle;
    std::wstring WeeklyTooltipText = L"Quota hebdomadaire (7 jours)";
    std::wstring TooltipText = L"Gems";
    int64_t PulseId = 0;
};

} // namespace gcm

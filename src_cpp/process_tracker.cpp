#include "process_tracker.h"
#include <tlhelp32.h>
#include <unordered_set>

// =============================================================================
// process_tracker.cpp — Low-overhead (1 us HWND cache) Antigravity.exe tracker
// =============================================================================

namespace gcm {

// Cached HWND and PID of the last known Antigravity window:
// avoids taking a full OS process snapshot as long as that window stays alive.
static HWND g_cachedHwnd = nullptr;
static DWORD g_cachedPid = 0;

struct EnumCtx {
    const std::unordered_set<DWORD>* pids;
    bool foundOpenWindow;
    int totalDesktopWindows;
};

// Win32 callback invoked for each top-level desktop window during a full lookup
static BOOL CALLBACK EnumWindowsCallback(HWND hWnd, LPARAM lParam) {
    EnumCtx* ctx = (EnumCtx*)lParam;
    if (!IsWindowVisible(hWnd)) return TRUE;
    ctx->totalDesktopWindows++;

    DWORD pid = 0;
    GetWindowThreadProcessId(hWnd, &pid);
    if (ctx->pids->find(pid) == ctx->pids->end()) return TRUE;

    // A minimized Antigravity window still counts as open
    if (IsIconic(hWnd)) {
        ctx->foundOpenWindow = true;
        g_cachedHwnd = hWnd;
        g_cachedPid = pid;
        return FALSE;
    }

    // Verify it is a real main UI window (>= 200x150 px) rather than a tiny helper window
    RECT rc = {};
    if (GetWindowRect(hWnd, &rc)) {
        if ((rc.right - rc.left) >= 200 && (rc.bottom - rc.top) >= 150) {
            ctx->foundOpenWindow = true;
            g_cachedHwnd = hWnd;
            g_cachedPid = pid;
            return FALSE;
        }
    }
    return TRUE;
}

bool AntigravityProcessTracker::IsAntigravityWindowOpen() {
    // 1. Fast path (~1 microsecond, 0 allocations):
    //    verify whether the cached Antigravity window handle is still valid.
    if (g_cachedHwnd != nullptr && g_cachedPid != 0) {
        if (IsWindow(g_cachedHwnd) && IsWindowVisible(g_cachedHwnd)) {
            DWORD pid = 0;
            GetWindowThreadProcessId(g_cachedHwnd, &pid);
            if (pid == g_cachedPid) return true;
        }
        g_cachedHwnd = nullptr;
        g_cachedPid = 0;
    }

    // 2. Full lookup only when cache is empty or Antigravity was closed/restarted:
    //    enumerate processes named "Antigravity.exe" via Toolhelp32.
    std::unordered_set<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;

    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"Antigravity.exe") == 0) {
                pids.insert(pe.th32ProcessID);
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);

    if (pids.empty()) return false;

    // 3. Confirm at least one matching process owns a visible top-level window
    EnumCtx ctx;
    ctx.pids = &pids;
    ctx.foundOpenWindow = false;
    ctx.totalDesktopWindows = 0;
    EnumWindows(EnumWindowsCallback, (LPARAM)&ctx);

    // Fallback when running on an isolated non-interactive desktop handle
    if (ctx.totalDesktopWindows == 0) {
        return !pids.empty();
    }
    return ctx.foundOpenWindow;
}

std::wstring StartupRegistryHelper::GetCurrentExecutablePath() {
    wchar_t buf[MAX_PATH * 2];
    DWORD len = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    return std::wstring(buf, len);
}

void StartupRegistryHelper::ApplyAutoStart(bool enabled) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE | KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
        return;
    }
    // Always clean up the legacy "GeminiCreditMonitor" entry if present
    RegDeleteValueW(hKey, L"GeminiCreditMonitor");

    if (enabled) {
        std::wstring exe = GetCurrentExecutablePath();
        if (!exe.empty()) {
            std::wstring cmd = L"\"" + exe + L"\" --autostart";
            RegSetValueExW(hKey, L"Gems", 0, REG_SZ,
                (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteValueW(hKey, L"Gems");
    }
    RegCloseKey(hKey);
}

} // namespace gcm

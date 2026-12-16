#include "storage.h"
#include <cstdio>
#include <cstdlib>
#include <sstream>

// =============================================================================
// storage.cpp — Zero-dependency JSON reader/writer for AppConfig
// =============================================================================
// Uses a lightweight purpose-built JSON serializer/parser instead of a third-party
// library to keep Gems.exe compact (~360 KB) and memory usage minimal (~3.3 MB).
// =============================================================================

namespace gcm {

static std::wstring g_cachedDataDir;

// Escapes special characters before writing a JSON string value.
static std::string EscapeJsonString(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back((char)c);
                }
                break;
        }
    }
    return out;
}

// Locates the start offset of the value associated with a JSON key ("key": <value>).
static bool FindJsonValuePos(const std::string& json, const char* key, size_t& outValPos) {
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) pos++;
    if (pos >= json.size() || json[pos] != ':') return false;
    pos++;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) pos++;
    if (pos >= json.size()) return false;
    outValPos = pos;
    return true;
}

// Reads and unescapes a JSON string value (\", \\, \n, \uXXXX, etc.).
static bool ReadJsonString(const std::string& json, const char* key, std::string& outVal) {
    size_t pos = 0;
    if (!FindJsonValuePos(json, key, pos) || json[pos] != '"') return false;
    pos++;
    std::string res;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '"') {
            outVal = res;
            return true;
        }
        if (c == '\\' && pos < json.size()) {
            char esc = json[pos++];
            switch (esc) {
                case '"': res.push_back('"'); break;
                case '\\': res.push_back('\\'); break;
                case '/': res.push_back('/'); break;
                case 'b': res.push_back('\b'); break;
                case 'f': res.push_back('\f'); break;
                case 'n': res.push_back('\n'); break;
                case 'r': res.push_back('\r'); break;
                case 't': res.push_back('\t'); break;
                case 'u':
                    if (pos + 4 <= json.size()) {
                        unsigned code = 0;
                        sscanf(json.c_str() + pos, "%4x", &code);
                        pos += 4;
                        if (code < 0x80) res.push_back((char)code);
                        else {
                            wchar_t wc = (wchar_t)code;
                            res += WideToUtf8(std::wstring(1, wc));
                        }
                    }
                    break;
                default: res.push_back(esc); break;
            }
        } else {
            res.push_back(c);
        }
    }
    return false;
}

// Reads a JSON floating-point number (double).
static bool ReadJsonDouble(const std::string& json, const char* key, double& outVal) {
    size_t pos = 0;
    if (!FindJsonValuePos(json, key, pos)) return false;
    char* endPtr = nullptr;
    double v = strtod(json.c_str() + pos, &endPtr);
    if (endPtr == json.c_str() + pos) return false;
    outVal = v;
    return true;
}

// Reads a JSON integer (int).
static bool ReadJsonInt(const std::string& json, const char* key, int& outVal) {
    double dv = 0.0;
    if (!ReadJsonDouble(json, key, dv)) return false;
    outVal = (int)std::lround(dv);
    return true;
}

// Reads a JSON boolean (true / false).
static bool ReadJsonBool(const std::string& json, const char* key, bool& outVal) {
    size_t pos = 0;
    if (!FindJsonValuePos(json, key, pos)) return false;
    if (json.compare(pos, 4, "true") == 0) { outVal = true; return true; }
    if (json.compare(pos, 5, "false") == 0) { outVal = false; return true; }
    return false;
}

// Formats a floating-point value compactly for JSON output.
static std::string FormatJsonDouble(double v) {
    if (!std::isfinite(v)) return "0";
    char buf[64];
    snprintf(buf, sizeof(buf), "%.10g", v);
    return std::string(buf);
}

// Verifies write permissions by creating and deleting a tiny probe file.
bool StorageService::TryEnsureWritable(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    wchar_t probe[MAX_PATH * 2];
    swprintf(probe, MAX_PATH * 2, L"%ls\\.write_probe_%lu", dir.c_str(), GetCurrentProcessId());
    HANDLE h = CreateFileW(probe, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    WriteFile(h, "ok", 2, &written, nullptr);
    CloseHandle(h);
    DeleteFileW(probe);
    return true;
}

// Selects the data directory (%LOCALAPPDATA%\Gems, or .\data in portable/sandboxed mode).
std::wstring StorageService::GetDataDir() {
    if (!g_cachedDataDir.empty()) return g_cachedDataDir;

    // Optional environment variable override
    wchar_t envBuf[MAX_PATH * 2];
    DWORD envLen = GetEnvironmentVariableW(L"GCM_DATA_DIR", envBuf, MAX_PATH * 2);
    if (envLen > 0 && envLen < MAX_PATH * 2) {
        std::wstring envDir(envBuf, envLen);
        CreateDirectoryW(envDir.c_str(), nullptr);
        g_cachedDataDir = envDir;
        return g_cachedDataDir;
    }

    // Primary location under AppData\Local\Gems
    wchar_t localApp[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, localApp))) {
        std::wstring primary = std::wstring(localApp) + L"\\Gems";
        if (TryEnsureWritable(primary)) {
            // One-time seamless migration from legacy GeminiCreditMonitor config if present
            std::wstring newCfg = primary + L"\\config.json";
            if (GetFileAttributesW(newCfg.c_str()) == INVALID_FILE_ATTRIBUTES) {
                std::wstring oldCfg = std::wstring(localApp) + L"\\GeminiCreditMonitor\\config-antigravity.json";
                if (GetFileAttributesW(oldCfg.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    CopyFileW(oldCfg.c_str(), newCfg.c_str(), TRUE);
                }
            }
            g_cachedDataDir = primary;
            return g_cachedDataDir;
        }
    }

    // Portable fallback in a local "data" directory next to Gems.exe
    std::wstring fallback = GetExeDirectory() + L"\\data";
    CreateDirectoryW(fallback.c_str(), nullptr);
    g_cachedDataDir = fallback;
    return g_cachedDataDir;
}

std::wstring StorageService::GetConfigPath() {
    return GetDataDir() + L"\\config.json";
}

AppConfig StorageService::LoadConfig() {
    AppConfig cfg;
    std::wstring path = GetConfigPath();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz = {};
        if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < 2 * 1024 * 1024) {
            std::string json((size_t)sz.QuadPart, '\0');
            DWORD read = 0;
            if (ReadFile(h, &json[0], (DWORD)sz.QuadPart, &read, nullptr)) {
                json.resize(read);
                ReadJsonDouble(json, "CreditBudget", cfg.CreditBudget);
                ReadJsonDouble(json, "WeeklyCreditBudget", cfg.WeeklyCreditBudget);
                ReadJsonBool(json, "AlwaysOnTop", cfg.AlwaysOnTop);
                ReadJsonBool(json, "LockPosition", cfg.LockPosition);
                ReadJsonBool(json, "SyncWithAntigravity", cfg.SyncWithAntigravity);
                ReadJsonDouble(json, "Opacity", cfg.Opacity);
                ReadJsonDouble(json, "WidgetScale", cfg.WidgetScale);
                ReadJsonDouble(json, "WindowLeft", cfg.WindowLeft);
                ReadJsonDouble(json, "WindowTop", cfg.WindowTop);
                ReadJsonString(json, "BrainDirectory", cfg.BrainDirectory);
                ReadJsonString(json, "ResetBaselineIsoUtc", cfg.ResetBaselineIsoUtc);
                ReadJsonString(json, "Anchor5hResetIsoUtc", cfg.Anchor5hResetIsoUtc);
                ReadJsonString(json, "AnchorWeeklyResetIsoUtc", cfg.AnchorWeeklyResetIsoUtc);
                ReadJsonDouble(json, "Offset5hCredits", cfg.Offset5hCredits);
                ReadJsonString(json, "Offset5hCycleStartIsoUtc", cfg.Offset5hCycleStartIsoUtc);
                ReadJsonDouble(json, "OffsetWeeklyCredits", cfg.OffsetWeeklyCredits);
                ReadJsonString(json, "OffsetWeeklyCycleStartIsoUtc", cfg.OffsetWeeklyCycleStartIsoUtc);
                ReadJsonInt(json, "LogSyncIntervalSec", cfg.LogSyncIntervalSec);
                ReadJsonInt(json, "ProcessSyncIntervalSec", cfg.ProcessSyncIntervalSec);
                ReadJsonBool(json, "TurnOffScreenOnIdle", cfg.TurnOffScreenOnIdle);
                ReadJsonInt(json, "ScreenOffIdleMinutes", cfg.ScreenOffIdleMinutes);
                ReadJsonDouble(json, "InputCostPer1M", cfg.InputCostPer1M);
                ReadJsonDouble(json, "CacheCostPer1M", cfg.CacheCostPer1M);
                ReadJsonDouble(json, "OutputCostPer1M", cfg.OutputCostPer1M);
                ReadJsonDouble(json, "CreditsPerDollar", cfg.CreditsPerDollar);
            }
        }
        CloseHandle(h);
    }

    // Sanity bounds in case config.json was edited manually
    if (cfg.BrainDirectory.empty()) cfg.BrainDirectory = WideToUtf8(GetDefaultBrainDirectoryW());
    if (cfg.CreditBudget <= 0.0) cfg.CreditBudget = 100.0;
    if (cfg.WeeklyCreditBudget <= 0.0) cfg.WeeklyCreditBudget = 295.0;
    if (cfg.Opacity < 0.3 || cfg.Opacity > 1.0) cfg.Opacity = 0.96;
    if (cfg.WidgetScale < 0.6 || cfg.WidgetScale > 2.5) cfg.WidgetScale = 1.0;
    if (cfg.LogSyncIntervalSec < 1 || cfg.LogSyncIntervalSec > 120) cfg.LogSyncIntervalSec = 10;
    if (cfg.ProcessSyncIntervalSec < 2 || cfg.ProcessSyncIntervalSec > 120) cfg.ProcessSyncIntervalSec = 10;
    if (cfg.ScreenOffIdleMinutes < 1 || cfg.ScreenOffIdleMinutes > 480) cfg.ScreenOffIdleMinutes = 30;
    if (cfg.InputCostPer1M < 0.0) cfg.InputCostPer1M = 1.25;
    if (cfg.CacheCostPer1M < 0.0) cfg.CacheCostPer1M = 0.125;
    if (cfg.OutputCostPer1M < 0.0) cfg.OutputCostPer1M = 5.00;
    if (cfg.CreditsPerDollar <= 0.0) cfg.CreditsPerDollar = 12.5;
    return cfg;
}

// Writes to a temporary file first and atomically replaces the target to prevent corruption.
bool StorageService::WriteAtomic(const std::wstring& path, const std::string& content) {
    size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        CreateDirectoryW(path.substr(0, slash).c_str(), nullptr);
    }
    wchar_t tmp[MAX_PATH * 2];
    swprintf(tmp, MAX_PATH * 2, L"%ls.tmp.%lu", path.c_str(), GetTickCount());
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(h, content.data(), (DWORD)content.size(), &written, nullptr);
    CloseHandle(h);
    if (!ok || written != content.size()) {
        DeleteFileW(tmp);
        return false;
    }
    if (!MoveFileExW(tmp, path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp);
        return false;
    }
    return true;
}

bool StorageService::SaveConfig(const AppConfig& c) {
    std::ostringstream oss;
    oss << "{"
        << "\"CreditBudget\":" << FormatJsonDouble(c.CreditBudget) << ","
        << "\"WeeklyCreditBudget\":" << FormatJsonDouble(c.WeeklyCreditBudget) << ","
        << "\"AlwaysOnTop\":" << (c.AlwaysOnTop ? "true" : "false") << ","
        << "\"LockPosition\":" << (c.LockPosition ? "true" : "false") << ","
        << "\"SyncWithAntigravity\":" << (c.SyncWithAntigravity ? "true" : "false") << ","
        << "\"Opacity\":" << FormatJsonDouble(c.Opacity) << ","
        << "\"WidgetScale\":" << FormatJsonDouble(c.WidgetScale) << ","
        << "\"WindowLeft\":" << FormatJsonDouble(c.WindowLeft) << ","
        << "\"WindowTop\":" << FormatJsonDouble(c.WindowTop) << ","
        << "\"BrainDirectory\":\"" << EscapeJsonString(c.BrainDirectory) << "\","
        << "\"ResetBaselineIsoUtc\":\"" << EscapeJsonString(c.ResetBaselineIsoUtc) << "\","
        << "\"Anchor5hResetIsoUtc\":\"" << EscapeJsonString(c.Anchor5hResetIsoUtc) << "\","
        << "\"AnchorWeeklyResetIsoUtc\":\"" << EscapeJsonString(c.AnchorWeeklyResetIsoUtc) << "\","
        << "\"Offset5hCredits\":" << FormatJsonDouble(c.Offset5hCredits) << ","
        << "\"Offset5hCycleStartIsoUtc\":\"" << EscapeJsonString(c.Offset5hCycleStartIsoUtc) << "\","
        << "\"OffsetWeeklyCredits\":" << FormatJsonDouble(c.OffsetWeeklyCredits) << ","
        << "\"OffsetWeeklyCycleStartIsoUtc\":\"" << EscapeJsonString(c.OffsetWeeklyCycleStartIsoUtc) << "\","
        << "\"LogSyncIntervalSec\":" << c.LogSyncIntervalSec << ","
        << "\"ProcessSyncIntervalSec\":" << c.ProcessSyncIntervalSec << ","
        << "\"TurnOffScreenOnIdle\":" << (c.TurnOffScreenOnIdle ? "true" : "false") << ","
        << "\"ScreenOffIdleMinutes\":" << c.ScreenOffIdleMinutes << ","
        << "\"InputCostPer1M\":" << FormatJsonDouble(c.InputCostPer1M) << ","
        << "\"CacheCostPer1M\":" << FormatJsonDouble(c.CacheCostPer1M) << ","
        << "\"OutputCostPer1M\":" << FormatJsonDouble(c.OutputCostPer1M) << ","
        << "\"CreditsPerDollar\":" << FormatJsonDouble(c.CreditsPerDollar)
        << "}";
    return WriteAtomic(GetConfigPath(), oss.str());
}

} // namespace gcm

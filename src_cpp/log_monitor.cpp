#include "log_monitor.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

// =============================================================================
// log_monitor.cpp — Incremental log tailing, 4-state detection, and auto-resync
// =============================================================================

namespace gcm {

static const int64_t kHourMs = 3600LL * 1000LL;
static const int64_t kDayMs = 24LL * kHourMs;

// Converts an ASCII string to lowercase.
static std::string ToLowerAscii(const std::string& s) {
    std::string r = s;
    for (char& c : r) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return r;
}

// Case-insensitive substring search.
static bool ContainsInsensitive(const std::string& haystack, const char* needle) {
    size_t nLen = strlen(needle);
    if (nLen == 0 || haystack.size() < nLen) return false;
    for (size_t i = 0; i + nLen <= haystack.size(); i++) {
        bool ok = true;
        for (size_t j = 0; j < nLen; j++) {
            char a = haystack[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

// Fast zero-DOM extractor for a JSON string field ("key":"value") within a JSONL line.
static bool ExtractJsonStringField(const std::string& line, const char* key, size_t maxSearchPos, std::string& outVal) {
    std::string pat = std::string("\"") + key + "\":\"";
    size_t pos = line.find(pat);
    if (pos == std::string::npos || pos > maxSearchPos) return false;
    pos += pat.size();
    size_t end = pos;
    while (end < line.size()) {
        if (line[end] == '\\') { end += 2; continue; }
        if (line[end] == '"') break;
        end++;
    }
    if (end >= line.size()) return false;
    outVal = line.substr(pos, end - pos);
    return true;
}

// Fast zero-DOM extractor for a 64-bit integer field ("key":12345) within a JSONL line.
static bool ExtractJsonInt64Field(const std::string& line, const char* key, int64_t& outVal) {
    std::string pat = std::string("\"") + key + "\":";
    size_t pos = line.find(pat);
    if (pos == std::string::npos) return false;
    pos += pat.size();
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) pos++;
    if (pos >= line.size()) return false;
    char* endPtr = nullptr;
    long long v = strtoll(line.c_str() + pos, &endPtr, 10);
    if (endPtr == line.c_str() + pos) return false;
    outVal = (int64_t)v;
    return true;
}

// Maps a consumption percentage to its visual status color.
static StatusLevel LevelFromPercent(double pct) {
    if (pct >= 90.0) return StatusLevel::Error;
    if (pct >= 70.0) return StatusLevel::Warning;
    return StatusLevel::Ok;
}

// Formats a remaining duration for tooltips ("45 min", "4h 47m", "1j 20h 00m").
static std::wstring FormatLongSpan(int64_t diffMs) {
    int totalMins = (int)std::ceil((double)diffMs / 60000.0);
    if (totalMins < 1) totalMins = 1;
    wchar_t buf[64];
    if (totalMins < 60) {
        swprintf(buf, 64, L"%d min", totalMins);
        return buf;
    }
    int totalHours = totalMins / 60;
    int remMins = totalMins % 60;
    if (totalHours >= 24) {
        swprintf(buf, 64, L"%dj %dh %02dm", totalHours / 24, totalHours % 24, remMins);
        return buf;
    }
    swprintf(buf, 64, L"%dh %02dm", totalHours, remMins);
    return buf;
}

// Formats a compact remaining duration for the context menu header ("4h47", "1j20h").
static std::wstring FormatShortSpan(int64_t diffMs) {
    int totalMins = std::max(1, (int)std::ceil((double)diffMs / 60000.0));
    wchar_t buf[48];
    if (totalMins < 60) {
        swprintf(buf, 48, L"%dm", totalMins);
        return buf;
    }
    int totalHours = totalMins / 60;
    int remMins = totalMins % 60;
    if (totalHours >= 24) {
        swprintf(buf, 48, L"%dj%02dh", totalHours / 24, totalHours % 24);
        return buf;
    }
    swprintf(buf, 48, L"%dh%02d", totalHours, remMins);
    return buf;
}

// Formats a UTC timestamp in local time ("00:59" or "lun. 16:13").
static std::wstring FormatLocalTimeHM(int64_t unixUtcMs, bool includeDay) {
    FILETIME ftUtc = UnixMsToFileTime(unixUtcMs);
    FILETIME ftLocal = {};
    SYSTEMTIME st = {};
    FileTimeToLocalFileTime(&ftUtc, &ftLocal);
    FileTimeToSystemTime(&ftLocal, &st);
    wchar_t buf[64];
    if (includeDay) {
        static const wchar_t* days[7] = { L"dim.", L"lun.", L"mar.", L"mer.", L"jeu.", L"ven.", L"sam." };
        const wchar_t* dStr = (st.wDayOfWeek < 7) ? days[st.wDayOfWeek] : L"";
        swprintf(buf, 64, L"%ls %02u:%02u", dStr, st.wHour, st.wMinute);
    } else {
        swprintf(buf, 64, L"%02u:%02u", st.wHour, st.wMinute);
    }
    return buf;
}

static std::wstring FormatActivityLabel(AgentActivityState state) {
    if (state == AgentActivityState::WaitingPermission) return L"Autorisation requise (débloquer fichier/action)";
    if (state == AgentActivityState::Working) return L"Au travail";
    if (state == AgentActivityState::Thinking) return L"En réflexion";
    return L"Au repos";
}

// -----------------------------------------------------------------------------
// Cycle-scoped balance offsets & flexible FR/EN duration parser
// -----------------------------------------------------------------------------

double SnapshotBuilder::GetActiveCycleOffset(double savedOffset, const std::string& savedCycleStartIso, int64_t currentCycleStartMs) {
    if (std::fabs(savedOffset) < 0.001 || savedCycleStartIso.empty() || currentCycleStartMs <= 0) {
        return 0.0;
    }
    int64_t savedStartMs = 0;
    if (!ParseIsoUtcMs(savedCycleStartIso, savedStartMs)) {
        return 0.0;
    }
    // Apply the offset only while inside the same cycle (2-minute tolerance).
    // Once a new cycle begins after a reset, the offset automatically drops to 0.
    if (std::llabs(currentCycleStartMs - savedStartMs) <= 120000LL) {
        return savedOffset;
    }
    return 0.0;
}

// Accepts French and English duration formats ("4h 47m", "1j 20h", "1d20h", "45m",
// "1 day, 20 hours", "4 hours, 47 minutes") for easy copy-paste from Antigravity.
bool SnapshotBuilder::TryParseFlexibleDurationMs(const std::wstring& input, int64_t& outDurationMs) {
    outDurationMs = 0;
    std::string raw = ToLowerAscii(WideToUtf8(input));
    if (raw.empty()) return false;

    int days = 0, hours = 0, mins = 0;
    bool foundAny = false;
    size_t i = 0;

    while (i < raw.size()) {
        // Advance to the next digit
        while (i < raw.size() && (raw[i] < '0' || raw[i] > '9')) i++;
        if (i >= raw.size()) break;

        int val = 0;
        while (i < raw.size() && raw[i] >= '0' && raw[i] <= '9') {
            val = val * 10 + (raw[i] - '0');
            i++;
        }
        while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t')) i++;

        // Read trailing unit token (j/jour/d/day, h/hour/heure, m/min/minute)
        std::string unit;
        while (i < raw.size() && raw[i] >= 'a' && raw[i] <= 'z') {
            unit.push_back(raw[i]);
            i++;
        }

        if (unit.empty()) {
            // Bare number without unit defaults to hours
            hours += val;
            foundAny = true;
        } else if (unit[0] == 'j' || unit[0] == 'd') {
            days += val;
            foundAny = true;
        } else if (unit[0] == 'h') {
            hours += val;
            foundAny = true;
        } else if (unit[0] == 'm') {
            mins += val;
            foundAny = true;
        }
    }

    int64_t totalMs = ((int64_t)days * 24LL * 60LL + (int64_t)hours * 60LL + (int64_t)mins) * 60000LL;
    if (!foundAny || totalMs <= 0) return false;
    outDurationMs = totalMs;
    return true;
}

std::wstring SnapshotBuilder::ApplyAutoResync(
    AppConfig& config,
    AntigravityLogMonitor* monitor,
    double remaining5hPct,
    double remainingWeeklyPct,
    const std::wstring& reset5hDurationText,
    const std::wstring& resetWeeklyDurationText,
    bool recalibrateFutureBudgets) {

    int64_t nowMs = UtcNowMs();

    // 1. Update reset countdown anchors if provided by the user
    int64_t dur5hMs = 0;
    if (!reset5hDurationText.empty()) {
        if (TryParseFlexibleDurationMs(reset5hDurationText, dur5hMs)) {
            config.Anchor5hResetIsoUtc = FormatIsoUtcMs(nowMs + dur5hMs);
        }
    } else {
        // Empty field restores automatic activity-driven 5h tracking
        config.Anchor5hResetIsoUtc.clear();
    }

    int64_t durWeeklyMs = 0;
    if (!resetWeeklyDurationText.empty()) {
        if (TryParseFlexibleDurationMs(resetWeeklyDurationText, durWeeklyMs)) {
            config.AnchorWeeklyResetIsoUtc = FormatIsoUtcMs(nowMs + durWeeklyMs);
        }
    }

    // 2. Recompute raw token usage within the updated cycle windows
    AggregatedUsage usage;
    if (monitor) {
        monitor->UpdateConfig(config);
        usage = monitor->GetLatestUsage();
    }

    double creditBudget = config.CreditBudget > 0.0 ? config.CreditBudget : 100.0;

    // 3. Resynchronize 5-hour balance from % remaining shown in Antigravity
    if (remaining5hPct >= 0.0 && remaining5hPct <= 100.0) {
        double used5hPct = std::max(0.0, std::min(100.0, 100.0 - remaining5hPct));
        double target5hCredits = (used5hPct / 100.0) * creditBudget;

        // If requested and local logs have enough activity, recalibrate CreditsPerDollar
        // so future turns naturally track Antigravity's real burn rate.
        if (recalibrateFutureBudgets && usage.TotalEstimatedUsd >= 0.08 && used5hPct >= 2.0) {
            double calibratedCpd = target5hCredits / usage.TotalEstimatedUsd;
            if (calibratedCpd >= 0.5 && calibratedCpd <= 500.0) {
                config.CreditsPerDollar = std::round(calibratedCpd * 100.0) / 100.0;
            }
        }

        // Compute exact residual offset for the active 5h cycle (guarantees 0.0% immediate error)
        int64_t cycle5hStart = usage.PrimaryCycleStartUtcMs;
        if (cycle5hStart <= 0 || cycle5hStart > nowMs) {
            int64_t anchorMs = 0;
            if (!config.Anchor5hResetIsoUtc.empty() && ParseIsoUtcMs(config.Anchor5hResetIsoUtc, anchorMs)) {
                cycle5hStart = anchorMs - 5LL * kHourMs;
            } else {
                config.Anchor5hResetIsoUtc = FormatIsoUtcMs(nowMs + 5LL * kHourMs);
                cycle5hStart = nowMs;
                if (monitor) {
                    monitor->UpdateConfig(config);
                    usage = monitor->GetLatestUsage();
                }
            }
        }
        double raw5h = usage.TotalEstimatedUsd * config.CreditsPerDollar;
        config.Offset5hCredits = target5hCredits - raw5h;
        config.Offset5hCycleStartIsoUtc = FormatIsoUtcMs(cycle5hStart);
    }

    // 4. Resynchronize 7-day weekly balance
    if (remainingWeeklyPct >= 0.0 && remainingWeeklyPct <= 100.0) {
        double usedWeeklyPct = std::max(0.0, std::min(100.0, 100.0 - remainingWeeklyPct));
        double rawWeekly = usage.WeeklyEstimatedUsd * config.CreditsPerDollar;

        if (recalibrateFutureBudgets && rawWeekly >= 2.0 && usedWeeklyPct >= 2.0) {
            double calibratedWeeklyBudget = rawWeekly / (usedWeeklyPct / 100.0);
            if (calibratedWeeklyBudget >= 10.0 && calibratedWeeklyBudget <= 100000.0) {
                config.WeeklyCreditBudget = std::round(calibratedWeeklyBudget * 10.0) / 10.0;
            }
        }

        double weeklyBudget = config.WeeklyCreditBudget > 0.0 ? config.WeeklyCreditBudget : 295.0;
        double targetWeeklyCredits = (usedWeeklyPct / 100.0) * weeklyBudget;

        int64_t cycleWeeklyStart = usage.WeeklyCycleStartUtcMs;
        if (cycleWeeklyStart <= 0 || cycleWeeklyStart > nowMs) {
            int64_t anchorMs = 0;
            if (!config.AnchorWeeklyResetIsoUtc.empty() && ParseIsoUtcMs(config.AnchorWeeklyResetIsoUtc, anchorMs)) {
                int64_t cycles = (int64_t)std::floor((double)(nowMs - anchorMs) / (double)(7LL * kDayMs));
                cycleWeeklyStart = anchorMs + cycles * (7LL * kDayMs);
            } else {
                config.AnchorWeeklyResetIsoUtc = FormatIsoUtcMs(nowMs + 7LL * kDayMs);
                cycleWeeklyStart = nowMs;
                if (monitor) {
                    monitor->UpdateConfig(config);
                    usage = monitor->GetLatestUsage();
                }
            }
        }
        config.OffsetWeeklyCredits = targetWeeklyCredits - rawWeekly;
        config.OffsetWeeklyCycleStartIsoUtc = FormatIsoUtcMs(cycleWeeklyStart);
    }

    if (monitor) {
        monitor->UpdateConfig(config);
        usage = monitor->GetLatestUsage();
    }

    UsageSnapshot snap = BuildFromAntigravity(config, usage, 0);
    wchar_t summary[256];
    swprintf(summary, 256, L"Synchronisé ! 5h : %ls%ls (%.0f%%) • Hebdo : %.0f%% utilisés",
        snap.PrimaryValueText.c_str(), snap.BudgetText.c_str(), snap.ProgressPercent, snap.WeeklyPercent);
    return summary;
}

// -----------------------------------------------------------------------------
// UI snapshot builder
// -----------------------------------------------------------------------------

UsageSnapshot SnapshotBuilder::BuildFromAntigravity(const AppConfig& config, const AggregatedUsage& usage, int64_t pulseId) {
    UsageSnapshot snap;
    snap.PulseId = pulseId;
    snap.ActivityState = usage.ActivityState;
    snap.HeaderTitle = usage.LastModel.empty() ? L"Antigravity" : PrettifyModelName(usage.LastModel);

    if (!usage.ErrorMessage.empty()) {
        snap.PrimaryValueText = L"Err";
        snap.BudgetText = L"";
        snap.CompactText = L"Err";
        snap.Level = StatusLevel::Error;
        snap.TooltipText = Utf8ToWide(usage.ErrorMessage);
        return snap;
    }

    if (!usage.BrainDirectoryExists) {
        snap.PrimaryValueText = L"--";
        snap.BudgetText = L"";
        snap.CompactText = L"--";
        snap.Level = StatusLevel::Idle;
        snap.TooltipText = L"Dossier attendu : " + Utf8ToWide(config.BrainDirectory);
        return snap;
    }

    double creditsPerDollar = config.CreditsPerDollar > 0.0 ? config.CreditsPerDollar : 12.5;
    double creditBudget = config.CreditBudget > 0.0 ? config.CreditBudget : 100.0;
    double weeklyCreditBudget = config.WeeklyCreditBudget > 0.0 ? config.WeeklyCreditBudget : 295.0;

    // Apply cycle-scoped resync offsets (automatically 0 after a cycle reset)
    double off5h = GetActiveCycleOffset(config.Offset5hCredits, config.Offset5hCycleStartIsoUtc, usage.PrimaryCycleStartUtcMs);
    double offWeekly = GetActiveCycleOffset(config.OffsetWeeklyCredits, config.OffsetWeeklyCycleStartIsoUtc, usage.WeeklyCycleStartUtcMs);

    double estimatedCredits = std::max(0.0, usage.TotalEstimatedUsd * creditsPerDollar + off5h);
    double weeklyCredits = std::max(0.0, usage.WeeklyEstimatedUsd * creditsPerDollar + offWeekly);

    snap.PrimaryValueText = FormatNumberFr(estimatedCredits);
    snap.BudgetText = L"/" + FormatNumberFr(creditBudget);
    snap.ProgressPercent = std::min(100.0, (estimatedCredits / creditBudget) * 100.0);
    snap.WeeklyPercent = std::min(100.0, (weeklyCredits / weeklyCreditBudget) * 100.0);
    snap.CompactText = snap.PrimaryValueText + snap.BudgetText + L" cr";

    int64_t nowMs = UtcNowMs();
    std::wstring short5h = (usage.PrimaryResetAtUtcMs > nowMs)
        ? FormatShortSpan(usage.PrimaryResetAtUtcMs - nowMs)
        : L"prêt";
    std::wstring short7d = (usage.WeeklyResetAtUtcMs > nowMs)
        ? FormatShortSpan(usage.WeeklyResetAtUtcMs - nowMs)
        : L"prêt";
    snap.ResetSummaryLine = L"Reset 5h : " + short5h + L"  •  Hebdo : " + short7d;

    std::wstring weeklyResetNote = L"Cycle hebdo prêt (0%)";
    if (usage.WeeklyResetAtUtcMs > nowMs) {
        weeklyResetNote = L"Reset hebdo dans " + FormatLongSpan(usage.WeeklyResetAtUtcMs - nowMs) +
            L" (" + FormatLocalTimeHM(usage.WeeklyResetAtUtcMs, true) + L")";
    }

    snap.WeeklyLevel = (weeklyCredits < 0.05) ? StatusLevel::Ok : LevelFromPercent(snap.WeeklyPercent);
    {
        wchar_t buf[512];
        swprintf(buf, 512,
            L"Quota hebdomadaire (cycle 7 jours)\nUtilisé : %.1f%% (%.0f%% restants — %ls / %ls cr)\n%ls\nRéponses IA (7j) : %d",
            snap.WeeklyPercent,
            std::max(0.0, 100.0 - snap.WeeklyPercent),
            FormatNumberFr(weeklyCredits).c_str(),
            FormatNumberFr(weeklyCreditBudget).c_str(),
            weeklyResetNote.c_str(),
            usage.WeeklyStepCount);
        snap.WeeklyTooltipText = buf;
    }

    snap.Level = (estimatedCredits < 0.05) ? StatusLevel::Ok : LevelFromPercent(snap.ProgressPercent);

    std::wstring tooltipResetLine = (usage.PrimaryResetAtUtcMs > nowMs)
        ? (L"Reset 5h dans " + FormatLongSpan(usage.PrimaryResetAtUtcMs - nowMs) +
           L" (" + FormatLocalTimeHM(usage.PrimaryResetAtUtcMs, false) + L")")
        : L"Cycle 5h réinitialisé (0%)";

    {
        wchar_t buf[640];
        swprintf(buf, 640,
            L"Session 5h : %ls / %ls cr (%.1f%% utilisés • %.0f%% restants)\n%ls\nModèle : %ls (%d rép.)\nÉtat : %ls\n%ls",
            FormatNumberFr(estimatedCredits).c_str(),
            FormatNumberFr(creditBudget).c_str(),
            snap.ProgressPercent,
            std::max(0.0, 100.0 - snap.ProgressPercent),
            tooltipResetLine.c_str(),
            snap.HeaderTitle.c_str(),
            usage.StepCount,
            FormatActivityLabel(usage.ActivityState).c_str(),
            weeklyResetNote.c_str());
        snap.TooltipText = buf;
    }

    return snap;
}

// -----------------------------------------------------------------------------
// Parallel tool-call classification and permission-wait detection
// -----------------------------------------------------------------------------

static bool IsFileToolName(const std::string& name) {
    static const char* kFileTools[] = {
        "write_file", "edit_file", "read_file", "write_to_file",
        "replace_file_content", "multi_replace_file_content",
        "view_file", "view_file_outline", "view_code_item", "delete_file"
    };
    std::string low = ToLowerAscii(name);
    for (const char* ft : kFileTools) {
        if (low == ft) return true;
    }
    return false;
}

// Internal UI status tools (~50 ms) that should not cause a brief Working spike during Thinking
static bool IsMetaUiToolName(const std::string& name) {
    std::string low = ToLowerAscii(name);
    return low == "update_focus" || low == "update_steps";
}

// Assigns each tool call its permission-wait threshold before transitioning to WaitingPermission
static PendingToolCall ClassifyToolCall(const std::string& name, bool bypassSandbox) {
    PendingToolCall pt;
    pt.Name = name;
    std::string low = ToLowerAscii(name);

    if (low == "ask_question") {
        pt.ImmediatePermission = true;
        pt.MayRequirePermission = true;
        pt.PermissionDelaySeconds = 0.0;
        return pt;
    }
    if (bypassSandbox) {
        // Unsandboxed command: if still pending after 2.6 s, likely awaiting user approval
        pt.MayRequirePermission = true;
        pt.PermissionDelaySeconds = 2.6;
        return pt;
    }
    if (IsFileToolName(low)) {
        // File access/edit: completes almost instantly when allowed; > 3.0 s indicates file-unlock prompt
        pt.MayRequirePermission = true;
        pt.PermissionDelaySeconds = 3.0;
        return pt;
    }
    if (low == "run_command") {
        // Sandboxed command: WaitMsBeforeAsync is at most 10 s before emitting a RUNNING background line
        pt.MayRequirePermission = true;
        pt.PermissionDelaySeconds = 11.5;
        return pt;
    }
    return pt;
}

// Scans the JSON "tool_calls":[{...},{...}] array of a model response to extract all parallel tool calls.
static std::vector<PendingToolCall> ExtractPendingToolCalls(const std::string& line) {
    std::vector<PendingToolCall> list;
    size_t pos = line.find("\"tool_calls\":[");
    if (pos == std::string::npos) return list;
    pos += 14;

    int depth = 0;
    bool inStr = false;
    size_t objStart = std::string::npos;

    for (size_t i = pos; i < line.size(); i++) {
        char c = line[i];
        if (inStr) {
            if (c == '\\') { i++; continue; }
            if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') { inStr = true; continue; }
        if (c == '{') {
            if (depth == 0) objStart = i;
            depth++;
        } else if (c == '}') {
            depth--;
            if (depth == 0 && objStart != std::string::npos) {
                std::string obj = line.substr(objStart, i - objStart + 1);
                std::string name;
                ExtractJsonStringField(obj, "name", obj.size(), name);
                bool bypass =
                    ContainsInsensitive(obj, "\"BypassSandbox\":\"true\"") ||
                    ContainsInsensitive(obj, "\"BypassSandbox\":true");
                if (!name.empty() || bypass) {
                    list.push_back(ClassifyToolCall(name.empty() ? "run_command" : name, bypass));
                }
                objStart = std::string::npos;
            }
        } else if (c == ']' && depth == 0) {
            break;
        }
    }

    if (list.empty()) {
        std::string tail = line.substr(pos);
        bool bypass = ContainsInsensitive(tail, "\"BypassSandbox\":\"true\"") ||
                      ContainsInsensitive(tail, "\"BypassSandbox\":true");
        list.push_back(ClassifyToolCall(bypass ? "run_command" : "unknown", bypass));
    }
    return list;
}

static bool HasImmediatePermissionTool(const std::vector<PendingToolCall>& tools) {
    for (const auto& t : tools) {
        if (t.ImmediatePermission) return true;
    }
    return false;
}

// Removes the completed tool from the pending queue when a GENERIC result line arrives,
// preserving any sibling parallel tools that are still waiting for user approval.
static void RemoveMatchingPendingTool(std::vector<PendingToolCall>& pending, const std::string& genericLine, bool isRunningBg) {
    if (pending.empty()) return;

    bool looksLikeCommand =
        isRunningBg ||
        ContainsInsensitive(genericLine, "Command exited with code") ||
        ContainsInsensitive(genericLine, "Tool is running as a background task");
    if (looksLikeCommand) {
        for (size_t i = 0; i < pending.size(); i++) {
            if (ToLowerAscii(pending[i].Name) == "run_command") {
                pending.erase(pending.begin() + i);
                return;
            }
        }
    }

    bool looksLikeMetaOk =
        genericLine.find("\\nOK\"") != std::string::npos ||
        genericLine.find("\"content\":\"OK\"") != std::string::npos;
    if (looksLikeMetaOk) {
        for (size_t i = 0; i < pending.size(); i++) {
            if (IsMetaUiToolName(pending[i].Name)) {
                pending.erase(pending.begin() + i);
                return;
            }
        }
    }

    bool looksLikeFile =
        ContainsInsensitive(genericLine, "Created file.") ||
        ContainsInsensitive(genericLine, "Appended to ") ||
        ContainsInsensitive(genericLine, "Applied ") ||
        ContainsInsensitive(genericLine, "Made 1 replacement") ||
        ContainsInsensitive(genericLine, "Showing lines ") ||
        ContainsInsensitive(genericLine, "Showing binary file ");
    if (looksLikeFile) {
        for (size_t i = 0; i < pending.size(); i++) {
            if (IsFileToolName(pending[i].Name)) {
                pending.erase(pending.begin() + i);
                return;
            }
        }
    }

    // Fallback: remove a non-permission tool first so permission-gated tools remain tracked
    for (size_t i = 0; i < pending.size(); i++) {
        if (!pending[i].MayRequirePermission) {
            pending.erase(pending.begin() + i);
            return;
        }
    }

    pending.erase(pending.begin());
}

// Advances a conversation's activity state machine from a newly read transcript.jsonl line.
static void ProcessActivityLine(const std::string& line, int64_t fallbackUtcMs, TranscriptCacheItem& item, bool isInitialLoad, int64_t observedNowUtcMs) {
    size_t prefixLen = std::min<size_t>(line.size(), 480);
    std::string prefix = line.substr(0, prefixLen);

    bool isUserInput = prefix.find("\"type\":\"USER_INPUT\"") != std::string::npos;
    bool isGeneric = prefix.find("\"type\":\"GENERIC\"") != std::string::npos;
    bool isPlanner = prefix.find("\"type\":\"PLANNER_RESPONSE\"") != std::string::npos;

    std::string statusVal;
    ExtractJsonStringField(prefix, "status", prefix.size(), statusVal);

    bool explicitPermStatus =
        ContainsInsensitive(statusVal, "WAITING") ||
        ContainsInsensitive(statusVal, "APPROVAL") ||
        ContainsInsensitive(statusVal, "PERMISSION") ||
        ContainsInsensitive(statusVal, "BLOCKED");

    if (!isUserInput && !isGeneric && !isPlanner && !explicitPermStatus) return;

    int64_t createdUtcMs = fallbackUtcMs;
    std::string createdStr;
    if (ExtractJsonStringField(prefix, "created_at", prefix.size(), createdStr)) {
        int64_t parsed = 0;
        if (ParseIsoUtcMs(createdStr, parsed)) createdUtcMs = parsed;
    }

    // During live tailing, anchor timing to disk observation time (observedNowUtcMs)
    // to avoid skew from the model's prior thinking duration.
    int64_t effectiveUtcMs = isInitialLoad ? createdUtcMs : observedNowUtcMs;

    if (explicitPermStatus) {
        item.LastAnyEventUtcMs = effectiveUtcMs;
        item.PendingSinceUtcMs = effectiveUtcMs;
        item.LastActivityState = AgentActivityState::WaitingPermission;
        item.PendingTools.clear();
        return;
    }

    if (ToLowerAscii(statusVal) == "canceled") {
        item.LastAnyEventUtcMs = effectiveUtcMs;
        item.PendingSinceUtcMs = 0;
        item.LastActivityState = AgentActivityState::Idle;
        item.PendingTools.clear();
        return;
    }

    if (isUserInput) {
        item.LastAnyEventUtcMs = effectiveUtcMs;
        item.PendingSinceUtcMs = 0;
        item.LastActivityState = AgentActivityState::Thinking;
        item.PendingTools.clear();
        return;
    }

    if (isGeneric) {
        item.LastAnyEventUtcMs = effectiveUtcMs;
        bool isRunningBg = (ToLowerAscii(statusVal) == "running");
        RemoveMatchingPendingTool(item.PendingTools, line, isRunningBg);

        if (isRunningBg) {
            item.LastActivityState = AgentActivityState::Working;
            return;
        }
        if (!item.PendingTools.empty()) {
            item.LastActivityState = HasImmediatePermissionTool(item.PendingTools)
                ? AgentActivityState::WaitingPermission
                : AgentActivityState::Working;
        } else {
            item.PendingSinceUtcMs = 0;
            item.LastActivityState = AgentActivityState::Thinking;
        }
        return;
    }

    // PLANNER_RESPONSE: without tool_calls, the final response is complete -> Idle
    item.LastAnyEventUtcMs = effectiveUtcMs;
    item.PendingTools.clear();

    if (line.find("\"tool_calls\":[") == std::string::npos) {
        item.PendingSinceUtcMs = 0;
        item.LastActivityState = AgentActivityState::Idle;
        return;
    }

    std::vector<PendingToolCall> tools = ExtractPendingToolCalls(line);
    if (tools.empty()) {
        item.PendingSinceUtcMs = 0;
        item.LastActivityState = AgentActivityState::Idle;
        return;
    }

    // If all tool calls are pure UI meta updates (update_focus / update_steps),
    // stay in Thinking to prevent a brief 50 ms flicker to Working.
    bool allMetaOnly = true;
    for (const auto& t : tools) {
        if (!IsMetaUiToolName(t.Name)) {
            allMetaOnly = false;
            break;
        }
    }
    if (allMetaOnly) {
        item.PendingSinceUtcMs = 0;
        item.LastActivityState = AgentActivityState::Thinking;
        return;
    }

    item.PendingTools = std::move(tools);
    item.PendingSinceUtcMs = effectiveUtcMs;
    item.LastActivityState = HasImmediatePermissionTool(item.PendingTools)
        ? AgentActivityState::WaitingPermission
        : AgentActivityState::Working;
}

// -----------------------------------------------------------------------------
// Token parsing and rolling cycle window calculation (5h & 7d)
// -----------------------------------------------------------------------------

bool AntigravityLogMonitor::TryParsePlannerResponseLine(const std::string& jsonLine, int64_t fallbackUtcMs, StepUsageEntry& outEntry) {
    outEntry = StepUsageEntry();
    if (jsonLine.find("\"type\":\"PLANNER_RESPONSE\"") == std::string::npos) return false;

    int64_t inTok = -1, outTok = -1, cacheTok = 0;
    bool hasIn = ExtractJsonInt64Field(jsonLine, "input_tokens", inTok);
    bool hasOut = ExtractJsonInt64Field(jsonLine, "output_tokens", outTok);
    if (!hasIn && !hasOut) return false;
    ExtractJsonInt64Field(jsonLine, "cache_read_tokens", cacheTok);

    int64_t stepIdx = -1;
    ExtractJsonInt64Field(jsonLine, "step_index", stepIdx);
    outEntry.StepIndex = (int)stepIdx;
    outEntry.InputTokens = std::max<int64_t>(0, hasIn ? inTok : 0);
    outEntry.OutputTokens = std::max<int64_t>(0, hasOut ? outTok : 0);
    outEntry.CacheReadTokens = std::max<int64_t>(0, cacheTok);

    ExtractJsonStringField(jsonLine, "model", std::min<size_t>(jsonLine.size(), 600), outEntry.Model);

    std::string createdStr;
    int64_t dtMs = 0;
    if (ExtractJsonStringField(jsonLine, "created_at", std::min<size_t>(jsonLine.size(), 400), createdStr) &&
        ParseIsoUtcMs(createdStr, dtMs)) {
        outEntry.CreatedAtUtcMs = dtMs;
    } else {
        outEntry.CreatedAtUtcMs = fallbackUtcMs;
    }
    return true;
}

void AntigravityLogMonitor::ParseTranscriptLines(const std::string& chunk, int64_t fallbackUtcMs, TranscriptCacheItem& item, bool isInitialLoad, int64_t observedNowUtcMs) {
    size_t start = 0;
    while (start < chunk.size()) {
        size_t nl = chunk.find('\n', start);
        size_t end = (nl == std::string::npos) ? chunk.size() : nl;
        size_t a = start, b = end;
        while (a < b && (chunk[a] == ' ' || chunk[a] == '\r' || chunk[a] == '\t')) a++;
        while (b > a && (chunk[b - 1] == ' ' || chunk[b - 1] == '\r' || chunk[b - 1] == '\t')) b--;

        if (b > a) {
            std::string line = chunk.substr(a, b - a);
            ProcessActivityLine(line, fallbackUtcMs, item, isInitialLoad, observedNowUtcMs);

            if (line.find("\"PLANNER_RESPONSE\"") != std::string::npos) {
                StepUsageEntry entry;
                if (TryParsePlannerResponseLine(line, fallbackUtcMs, entry)) {
                    bool dup = false;
                    if (entry.StepIndex >= 0) {
                        if (!item.SeenSteps.insert(entry.StepIndex).second) dup = true;
                    }
                    if (!dup) {
                        item.Entries.push_back(entry);
                        if (entry.CreatedAtUtcMs > item.LatestEntryUtcMs) {
                            item.LatestEntryUtcMs = entry.CreatedAtUtcMs;
                        }
                    }
                }
            }
        }
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
}

AgentActivityState AntigravityLogMonitor::ResolveItemActivityState(const TranscriptCacheItem* item, int64_t nowUtcMs) {
    if (!item || item->LastAnyEventUtcMs <= 0) return AgentActivityState::Idle;

    bool anyPermPending = false;
    double minPermDelay = 1e9;
    for (const auto& pt : item->PendingTools) {
        if (pt.ImmediatePermission) {
            anyPermPending = true;
            minPermDelay = 0.0;
            break;
        }
        if (pt.MayRequirePermission) {
            anyPermPending = true;
            if (pt.PermissionDelaySeconds < minPermDelay) minPermDelay = pt.PermissionDelaySeconds;
        }
    }

    int64_t refMs = (anyPermPending && item->PendingSinceUtcMs > 0) ? item->PendingSinceUtcMs : item->LastAnyEventUtcMs;
    double elapsedSec = (double)(nowUtcMs - refMs) / 1000.0;
    if (elapsedSec < 0.0) elapsedSec = 0.0;

    AgentActivityState resolved = item->LastActivityState;
    if (resolved == AgentActivityState::Working && anyPermPending && elapsedSec >= minPermDelay) {
        resolved = AgentActivityState::WaitingPermission;
    }

    // Keep WaitingPermission visible up to 15 minutes in case the user stepped away
    if (resolved == AgentActivityState::WaitingPermission) {
        return (elapsedSec > 15.0 * 60.0) ? AgentActivityState::Idle : AgentActivityState::WaitingPermission;
    }
    // Fall back to Idle after 3 minutes of inactivity
    if (elapsedSec > 3.0 * 60.0) {
        return AgentActivityState::Idle;
    }
    return resolved;
}

void AntigravityLogMonitor::ComputeCycleWindow(
    const std::vector<int64_t>& sortedTimestampsUtcMs,
    int64_t nowUtcMs,
    int64_t periodMs,
    const std::string& anchorIsoUtc,
    int64_t manualResetUtcMs,
    bool isOneShotFutureAnchor,
    int64_t& outCycleStartUtcMs,
    int64_t& outCycleResetAtUtcMs) {

    int64_t anchorMs = 0;
    if (!anchorIsoUtc.empty() && ParseIsoUtcMs(anchorIsoUtc, anchorMs)) {
        if (isOneShotFutureAnchor) {
            // For the 5h cycle: while a manually synced future anchor is active,
            // lock the window to [anchorMs - 5h, anchorMs). Once passed, revert to
            // activity-driven 5h windows so future sessions never drift.
            if (nowUtcMs < anchorMs) {
                outCycleStartUtcMs = anchorMs - periodMs;
                outCycleResetAtUtcMs = anchorMs;
                if (manualResetUtcMs > outCycleStartUtcMs && manualResetUtcMs <= nowUtcMs) {
                    outCycleStartUtcMs = manualResetUtcMs;
                }
                return;
            }
        } else {
            // For the 7-day weekly cycle: repeat on a fixed weekly schedule
            double delta = (double)(nowUtcMs - anchorMs);
            int64_t cyclesPassed = (int64_t)std::floor(delta / (double)periodMs);
            outCycleStartUtcMs = anchorMs + cyclesPassed * periodMs;
            outCycleResetAtUtcMs = outCycleStartUtcMs + periodMs;
            if (manualResetUtcMs > outCycleStartUtcMs && manualResetUtcMs <= nowUtcMs) {
                outCycleStartUtcMs = manualResetUtcMs;
            }
            return;
        }
    }

    // Activity-driven mode: the first message after expiration opens [t, t + periodMs).
    int64_t floorStart = manualResetUtcMs;
    if (isOneShotFutureAnchor && anchorMs > 0 && anchorMs <= nowUtcMs && anchorMs > floorStart) {
        floorStart = anchorMs;
    }

    int64_t activeStart = 0;
    int64_t activeEnd = 0;
    int64_t maxAllowed = nowUtcMs + 5LL * 60LL * 1000LL;

    for (int64_t t : sortedTimestampsUtcMs) {
        if (t < floorStart || t > maxAllowed) continue;
        if (activeStart == 0 || t >= activeEnd) {
            activeStart = t;
            activeEnd = t + periodMs;
        }
    }

    if (activeStart > 0 && nowUtcMs < activeEnd) {
        outCycleStartUtcMs = activeStart;
        outCycleResetAtUtcMs = activeEnd;
    } else {
        // Previous cycle expired -> counter resets to 0 until the next request
        outCycleStartUtcMs = nowUtcMs + 1;
        outCycleResetAtUtcMs = 0;
    }
}

// -----------------------------------------------------------------------------
// Background worker thread (ReadDirectoryChangesW + configurable fallback poll)
// -----------------------------------------------------------------------------

AntigravityLogMonitor::AntigravityLogMonitor(const AppConfig& config) : _config(config) {
    _wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

AntigravityLogMonitor::~AntigravityLogMonitor() {
    _running = false;
    _paused = true;
    if (_wakeEvent) SetEvent(_wakeEvent);
    if (_worker.joinable()) _worker.join();
    if (_wakeEvent) {
        CloseHandle(_wakeEvent);
        _wakeEvent = nullptr;
    }
}

void AntigravityLogMonitor::SetUsageChangedCallback(std::function<void(bool)> cb) {
    std::lock_guard<std::mutex> lk(_sync);
    _onUsageChanged = std::move(cb);
}

AggregatedUsage AntigravityLogMonitor::GetLatestUsage() const {
    std::lock_guard<std::mutex> lk(_sync);
    return _latestUsage;
}

void AntigravityLogMonitor::Start() {
    _paused = false;
    ScanAndUpdate(false, true);
    if (!_running.exchange(true)) {
        _worker = std::thread(&AntigravityLogMonitor::WorkerLoop, this);
    } else if (_wakeEvent) {
        SetEvent(_wakeEvent);
    }
}

void AntigravityLogMonitor::Pause() {
    _paused = true;
    if (_wakeEvent) SetEvent(_wakeEvent);
}

void AntigravityLogMonitor::Resume() {
    if (!_paused && _running) return;
    Start();
}

void AntigravityLogMonitor::UpdateConfig(const AppConfig& config) {
    {
        std::lock_guard<std::mutex> lk(_sync);
        _config = config;
    }
    if (!_paused) {
        ScanAndUpdate(false, true);
        if (_wakeEvent) SetEvent(_wakeEvent);
    }
}

// Kernel-event wait loop (0% CPU when idle):
// Wakes on filesystem notifications (ReadDirectoryChangesW), on the configured
// fallback poll interval (e.g. 10 s), or on an exact pending-permission deadline.
void AntigravityLogMonitor::WorkerLoop() {
    HANDLE dirHandle = INVALID_HANDLE_VALUE;
    std::wstring watchedDir;
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    alignas(4) BYTE notifyBuf[4096];
    bool pendingWatch = false;

    auto closeWatch = [&]() {
        if (dirHandle != INVALID_HANDLE_VALUE) {
            CancelIo(dirHandle);
            CloseHandle(dirHandle);
            dirHandle = INVALID_HANDLE_VALUE;
        }
        pendingWatch = false;
        watchedDir.clear();
    };

    while (_running) {
        if (_paused) {
            closeWatch();
            WaitForSingleObject(_wakeEvent, INFINITE);
            continue;
        }

        std::wstring targetDir;
        int64_t pollIntervalMs = 10000;
        int64_t waitMs = 10000;
        {
            std::lock_guard<std::mutex> lk(_sync);
            targetDir = _config.BrainDirectory.empty() ? GetDefaultBrainDirectoryW() : Utf8ToWide(_config.BrainDirectory);
            pollIntervalMs = (int64_t)std::max(1, std::min(120, _config.LogSyncIntervalSec)) * 1000LL;
            waitMs = std::max<int64_t>(200, std::min<int64_t>(pollIntervalMs, _nextPermCheckDelayMs));
        }

        if (targetDir != watchedDir) {
            closeWatch();
            dirHandle = CreateFileW(
                targetDir.c_str(),
                FILE_LIST_DIRECTORY,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
                nullptr);
            if (dirHandle != INVALID_HANDLE_VALUE) {
                watchedDir = targetDir;
            }
        }

        if (dirHandle != INVALID_HANDLE_VALUE && !pendingWatch) {
            ResetEvent(ov.hEvent);
            DWORD bytesRet = 0;
            BOOL ok = ReadDirectoryChangesW(
                dirHandle,
                notifyBuf,
                sizeof(notifyBuf),
                TRUE,
                FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_FILE_NAME,
                &bytesRet,
                &ov,
                nullptr);
            if (ok) pendingWatch = true;
        }

        HANDLE handles[2];
        DWORD count = 0;
        handles[count++] = _wakeEvent;
        if (pendingWatch && ov.hEvent) handles[count++] = ov.hEvent;

        DWORD res = WaitForMultipleObjects(count, handles, FALSE, (DWORD)waitMs);
        if (!_running) break;
        if (_paused) continue;

        if (res == WAIT_OBJECT_0 + 1 && pendingWatch) {
            DWORD transferred = 0;
            GetOverlappedResult(dirHandle, &ov, &transferred, FALSE);
            pendingWatch = false;
            // Short 180 ms coalesce window for burst log writes
            Sleep(180);
            if (_running && !_paused) ScanAndUpdate(true, false);
        } else if (res == WAIT_TIMEOUT) {
            ScanAndUpdate(true, false);
        }
    }

    closeWatch();
    if (ov.hEvent) CloseHandle(ov.hEvent);
}

void AntigravityLogMonitor::ScanAndUpdate(bool allowPulse, bool forcePublish) {
    AppConfig cfg;
    {
        std::lock_guard<std::mutex> lk(_sync);
        cfg = _config;
    }

    std::wstring brainDir = cfg.BrainDirectory.empty() ? GetDefaultBrainDirectoryW() : Utf8ToWide(cfg.BrainDirectory);
    AggregatedUsage agg;

    DWORD attr = GetFileAttributesW(brainDir.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        agg.BrainDirectoryExists = false;
        Publish(agg, false, forcePublish);
        return;
    }

    agg.BrainDirectoryExists = true;
    int globalStepCount = 0;

    {
        std::lock_guard<std::mutex> lk(_sync);

        std::wstring pattern = brainDir + L"\\*";
        WIN32_FIND_DATAW fd = {};
        HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;

                std::wstring convName = fd.cFileName;
                std::wstring transcriptPath = brainDir + L"\\" + convName + L"\\.system_generated\\logs\\transcript.jsonl";
                DWORD tAttr = GetFileAttributesW(transcriptPath.c_str());
                if (tAttr == INVALID_FILE_ATTRIBUTES || (tAttr & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;

                UpdateFileCacheLocked(WideToUtf8(convName), transcriptPath);
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }

        for (const auto& kv : _cache) {
            globalStepCount += (int)kv.second.Entries.size();
        }

        int64_t nextDelay = (int64_t)std::max(1, std::min(120, cfg.LogSyncIntervalSec)) * 1000LL;
        AggregateLocked(cfg, agg, nextDelay);
        _nextPermCheckDelayMs = nextDelay;
    }

    bool hasNewStep = (_lastKnownTotalSteps >= 0 && globalStepCount > _lastKnownTotalSteps);
    bool didAutoReset = (_lastPrimaryStepCount > 0 && agg.StepCount == 0) ||
                        (_lastWeeklyStepCount > 0 && agg.WeeklyStepCount == 0);
    _lastKnownTotalSteps = globalStepCount;
    _lastPrimaryStepCount = agg.StepCount;
    _lastWeeklyStepCount = agg.WeeklyStepCount;
    Publish(agg, allowPulse && (hasNewStep || didAutoReset), forcePublish || hasNewStep || didAutoReset);
}

// Reads only newly appended bytes from transcript.jsonl since the previous offset.
void AntigravityLogMonitor::UpdateFileCacheLocked(const std::string& convId, const std::wstring& filePath) {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(filePath.c_str(), GetFileExInfoStandard, &fad)) return;

    int64_t fileSize = ((int64_t)fad.nFileSizeHigh << 32) | (int64_t)fad.nFileSizeLow;
    int64_t lastWriteMs = FileTimeToUnixMs(fad.ftLastWriteTime);

    TranscriptCacheItem& item = _cache[filePath];
    if (item.FilePath.empty()) {
        item.ConversationId = convId;
        item.FilePath = filePath;
    }

    // Reset cache if the file was truncated or recreated
    if (fileSize < item.LastOffset) {
        item.LastOffset = 0;
        item.SeenSteps.clear();
        item.Entries.clear();
        item.LatestEntryUtcMs = 0;
        item.LastAnyEventUtcMs = 0;
        item.PendingSinceUtcMs = 0;
        item.LastActivityState = AgentActivityState::Idle;
        item.PendingTools.clear();
        item.HasInitializedOnce = false;
    }

    if (fileSize == item.LastOffset && lastWriteMs == item.LastWriteUtcMs) return;

    HANDLE h = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER liSize = {};
    if (!GetFileSizeEx(h, &liSize) || liSize.QuadPart <= item.LastOffset) {
        item.LastWriteUtcMs = lastWriteMs;
        CloseHandle(h);
        return;
    }

    LARGE_INTEGER seekPos = {};
    seekPos.QuadPart = item.LastOffset;
    if (!SetFilePointerEx(h, seekPos, nullptr, FILE_BEGIN)) {
        CloseHandle(h);
        return;
    }

    int64_t toRead = liSize.QuadPart - item.LastOffset;
    if (toRead > 64LL * 1024LL * 1024LL) toRead = 64LL * 1024LL * 1024LL;

    std::string buf((size_t)toRead, '\0');
    size_t totalRead = 0;
    while (totalRead < (size_t)toRead) {
        DWORD chunkSz = (DWORD)std::min<size_t>((size_t)toRead - totalRead, 4 * 1024 * 1024);
        DWORD got = 0;
        if (!ReadFile(h, &buf[totalRead], chunkSz, &got, nullptr) || got == 0) break;
        totalRead += got;
    }
    CloseHandle(h);

    // Stop at the last complete newline so partial in-flight JSON lines are never split
    int64_t lastNl = -1;
    for (int64_t k = (int64_t)totalRead - 1; k >= 0; k--) {
        if (buf[(size_t)k] == '\n') { lastNl = k; break; }
    }
    if (lastNl < 0) return;

    buf.resize((size_t)(lastNl + 1));
    item.LastOffset += (lastNl + 1);
    item.LastWriteUtcMs = lastWriteMs;

    bool isInitialLoad = !item.HasInitializedOnce;
    item.HasInitializedOnce = true;
    ParseTranscriptLines(buf, lastWriteMs, item, isInitialLoad, UtcNowMs());
}

void AntigravityLogMonitor::AggregateLocked(const AppConfig& cfg, AggregatedUsage& agg, int64_t& outNextPermCheckMs) {
    int64_t pollIntervalMs = (int64_t)std::max(1, std::min(120, cfg.LogSyncIntervalSec)) * 1000LL;
    outNextPermCheckMs = pollIntervalMs;
    int64_t nowMs = UtcNowMs();
    int64_t manualResetMs = 0;
    if (!cfg.ResetBaselineIsoUtc.empty()) {
        ParseIsoUtcMs(cfg.ResetBaselineIsoUtc, manualResetMs);
    }

    std::vector<int64_t> allTimestamps;
    const TranscriptCacheItem* mostRecentConv = nullptr;
    int64_t globalLatestMs = 0;
    StepUsageEntry globalLatestEntry;

    int64_t latestActivityMs = 0;
    const TranscriptCacheItem* latestActivityItem = nullptr;

    for (const auto& kv : _cache) {
        const TranscriptCacheItem& c = kv.second;
        if (c.LastAnyEventUtcMs > latestActivityMs) {
            latestActivityMs = c.LastAnyEventUtcMs;
            latestActivityItem = &c;
        }
        if (c.Entries.empty()) continue;

        for (const auto& e : c.Entries) {
            allTimestamps.push_back(e.CreatedAtUtcMs);
        }

        const StepUsageEntry& lastInConv = c.Entries.back();
        if (c.LatestEntryUtcMs >= globalLatestMs) {
            globalLatestMs = c.LatestEntryUtcMs;
            mostRecentConv = &c;
            globalLatestEntry = lastInConv;
        }
    }

    agg.ActivityState = ResolveItemActivityState(latestActivityItem, nowMs);
    agg.LatestActivityUtcMs = latestActivityMs;

    // Schedule an exact wakeup right after the earliest pending-permission threshold
    if (latestActivityItem && !latestActivityItem->PendingTools.empty() &&
        agg.ActivityState == AgentActivityState::Working) {
        double minDelay = 1e9;
        for (const auto& pt : latestActivityItem->PendingTools) {
            if (pt.MayRequirePermission && pt.PermissionDelaySeconds < minDelay) {
                minDelay = pt.PermissionDelaySeconds;
            }
        }
        if (minDelay < 1e8) {
            int64_t refMs = (latestActivityItem->PendingSinceUtcMs > 0)
                ? latestActivityItem->PendingSinceUtcMs
                : latestActivityItem->LastAnyEventUtcMs;
            int64_t remMs = (int64_t)std::ceil(minDelay * 1000.0) - (nowMs - refMs);
            if (remMs > 0 && remMs < pollIntervalMs) {
                outNextPermCheckMs = std::max<int64_t>(200, remMs + 120);
            }
        }
    }

    std::sort(allTimestamps.begin(), allTimestamps.end());

    if (mostRecentConv) {
        agg.CurrentContextTokens = globalLatestEntry.InputTokens + globalLatestEntry.CacheReadTokens;
        agg.LastModel = globalLatestEntry.Model;
    }

    // 1. Weekly (7-day) recurring cycle
    int64_t weeklyStartMs = 0, weeklyResetMs = 0;
    ComputeCycleWindow(allTimestamps, nowMs, 7LL * kDayMs, cfg.AnchorWeeklyResetIsoUtc, manualResetMs, false, weeklyStartMs, weeklyResetMs);
    agg.WeeklyCycleStartUtcMs = weeklyStartMs;
    agg.WeeklyResetAtUtcMs = weeklyResetMs;

    // 2. Primary 5-hour cycle (one-shot future anchor if set, otherwise activity-driven)
    int64_t primaryStartMs = 0, primaryResetMs = 0;
    ComputeCycleWindow(allTimestamps, nowMs, 5LL * kHourMs, cfg.Anchor5hResetIsoUtc, manualResetMs, true, primaryStartMs, primaryResetMs);
    agg.PrimaryCycleStartUtcMs = primaryStartMs;
    agg.PrimaryResetAtUtcMs = primaryResetMs;

    for (const auto& kv : _cache) {
        const TranscriptCacheItem& c = kv.second;
        bool convContributed = false;
        for (const auto& e : c.Entries) {
            if (e.CreatedAtUtcMs >= weeklyStartMs) {
                agg.WeeklyStepCount++;
                agg.WeeklyInputTokens += e.InputTokens;
                agg.WeeklyCacheReadTokens += e.CacheReadTokens;
                agg.WeeklyOutputTokens += e.OutputTokens;
            }
            if (e.CreatedAtUtcMs < primaryStartMs) continue;

            convContributed = true;
            agg.StepCount++;
            agg.TotalInputTokens += e.InputTokens;
            agg.TotalCacheReadTokens += e.CacheReadTokens;
            agg.TotalOutputTokens += e.OutputTokens;

            if (agg.OldestStepInWindowUtcMs == 0 || e.CreatedAtUtcMs < agg.OldestStepInWindowUtcMs) {
                agg.OldestStepInWindowUtcMs = e.CreatedAtUtcMs;
            }
            if (e.CreatedAtUtcMs >= agg.LatestStepUtcMs) {
                agg.LatestStepUtcMs = e.CreatedAtUtcMs;
                if (!e.Model.empty()) agg.LastModel = e.Model;
            }
        }
        if (convContributed) agg.ConversationCount++;
    }

    agg.TotalEstimatedUsd =
        (agg.TotalInputTokens / 1000000.0) * cfg.InputCostPer1M +
        (agg.TotalCacheReadTokens / 1000000.0) * cfg.CacheCostPer1M +
        (agg.TotalOutputTokens / 1000000.0) * cfg.OutputCostPer1M;

    agg.WeeklyEstimatedUsd =
        (agg.WeeklyInputTokens / 1000000.0) * cfg.InputCostPer1M +
        (agg.WeeklyCacheReadTokens / 1000000.0) * cfg.CacheCostPer1M +
        (agg.WeeklyOutputTokens / 1000000.0) * cfg.OutputCostPer1M;
}

// Diff-checks aggregated usage to skip redundant UI redraws and tray IPC updates.
bool AntigravityLogMonitor::HasUsageChanged(const AggregatedUsage& prev, const AggregatedUsage& next) {
    return prev.ActivityState != next.ActivityState ||
           prev.StepCount != next.StepCount ||
           prev.WeeklyStepCount != next.WeeklyStepCount ||
           prev.TotalInputTokens != next.TotalInputTokens ||
           prev.TotalCacheReadTokens != next.TotalCacheReadTokens ||
           prev.TotalOutputTokens != next.TotalOutputTokens ||
           prev.WeeklyInputTokens != next.WeeklyInputTokens ||
           prev.WeeklyCacheReadTokens != next.WeeklyCacheReadTokens ||
           prev.WeeklyOutputTokens != next.WeeklyOutputTokens ||
           prev.PrimaryCycleStartUtcMs != next.PrimaryCycleStartUtcMs ||
           prev.PrimaryResetAtUtcMs != next.PrimaryResetAtUtcMs ||
           prev.WeeklyCycleStartUtcMs != next.WeeklyCycleStartUtcMs ||
           prev.WeeklyResetAtUtcMs != next.WeeklyResetAtUtcMs ||
           prev.BrainDirectoryExists != next.BrainDirectoryExists ||
           prev.LastModel != next.LastModel ||
           prev.ErrorMessage != next.ErrorMessage;
}

void AntigravityLogMonitor::Publish(const AggregatedUsage& agg, bool pulse, bool forcePublish) {
    std::function<void(bool)> cb;
    bool shouldNotify = false;
    {
        std::lock_guard<std::mutex> lk(_sync);
        shouldNotify = forcePublish || !_hasPublishedOnce || HasUsageChanged(_latestUsage, agg);
        _latestUsage = agg;
        _hasPublishedOnce = true;
        cb = _onUsageChanged;
    }
    if (shouldNotify && cb) {
        cb(pulse);
    }
}

} // namespace gcm

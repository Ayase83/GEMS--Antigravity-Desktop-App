#pragma once
#include "models.h"
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// =============================================================================
// log_monitor.h — Real-time Antigravity transcript monitor & quota engine
// =============================================================================
// Incrementally tails local Antigravity "transcript.jsonl" files (byte-offset
// tracking, never re-reading old history):
//   1. Computes credit usage across the 5-hour session and 7-day weekly cycles.
//   2. Automatically resets counters when 5-hour or 7-day windows expire.
//   3. Supports automatic balance & reset timer resynchronization from the
//      remaining percentages displayed in Antigravity.
//   4. Tracks live agent activity across all 4 states (Idle, Thinking,
//      Working, WaitingPermission for file/command approvals).
// =============================================================================

namespace gcm {

// Represents an in-flight tool call emitted by the model awaiting its result
struct PendingToolCall {
    std::string Name;                    // Tool name (e.g. "write_file", "run_command")
    bool MayRequirePermission = false;   // Can block waiting for user approval
    double PermissionDelaySeconds = 0.0; // Threshold after which WaitingPermission triggers
    bool ImmediatePermission = false;    // Triggers immediately (e.g. "ask_question")
};

// In-memory incremental cache for a single transcript.jsonl file
struct TranscriptCacheItem {
    std::string ConversationId;
    std::wstring FilePath;
    int64_t LastOffset = 0;              // Last byte offset already read
    int64_t LastWriteUtcMs = 0;          // Last observed file modification time
    bool HasInitializedOnce = false;     // Distinguishes initial history load from live tailing
    std::unordered_set<int> SeenSteps;   // Deduplicates repeated step_index entries
    std::vector<StepUsageEntry> Entries; // Billable model responses for this conversation
    int64_t LatestEntryUtcMs = 0;
    int64_t LastAnyEventUtcMs = 0;
    int64_t PendingSinceUtcMs = 0;       // Timestamp when the current parallel tool batch started
    AgentActivityState LastActivityState = AgentActivityState::Idle;
    std::vector<PendingToolCall> PendingTools; // Unfinished parallel tool calls
};

class AntigravityLogMonitor;

// Builds render-ready UI snapshots and performs automatic quota resynchronization
class SnapshotBuilder {
public:
    // Converts raw aggregated usage + active cycle offsets into formatted UI values
    static UsageSnapshot BuildFromAntigravity(const AppConfig& config, const AggregatedUsage& usage, int64_t pulseId);

    // Returns the active credit offset for the current cycle (automatically 0 once a new cycle begins)
    static double GetActiveCycleOffset(double savedOffset, const std::string& savedCycleStartIso, int64_t currentCycleStartMs);

    // Parses human-readable durations in French or English
    // (e.g. "4h 47m", "1j 20h", "1d 20h", "4 hours, 47 minutes", "1 day, 20 hours") into milliseconds
    static bool TryParseFlexibleDurationMs(const std::wstring& input, int64_t& outDurationMs);

    // Automatically resynchronizes reset anchors, budget scaling, and/or cycle offsets
    // from the remaining percentages (5h / Weekly) and reset countdowns shown in Antigravity.
    static std::wstring ApplyAutoResync(
        AppConfig& config,
        AntigravityLogMonitor* monitor,
        double remaining5hPct,        // < 0 if omitted, otherwise 0..100 (% remaining)
        double remainingWeeklyPct,    // < 0 if omitted, otherwise 0..100 (% remaining)
        const std::wstring& reset5hDurationText,
        const std::wstring& resetWeeklyDurationText,
        bool recalibrateFutureBudgets);
};

// Background monitor for local Antigravity transcript logs
class AntigravityLogMonitor {
public:
    explicit AntigravityLogMonitor(const AppConfig& config);
    ~AntigravityLogMonitor();

    // Registers a callback invoked only when displayed metrics or activity state actually change
    void SetUsageChangedCallback(std::function<void(bool)> cb);
    AggregatedUsage GetLatestUsage() const;

    void Start();
    void Pause();
    void Resume();
    void UpdateConfig(const AppConfig& config);

    // Forces an immediate scan of newly appended bytes and recomputes aggregates
    void ScanAndUpdate(bool allowPulse, bool forcePublish = false);

    // Public static helpers used by automated self-tests (--smoke-test)
    static bool TryParsePlannerResponseLine(const std::string& jsonLine, int64_t fallbackUtcMs, StepUsageEntry& outEntry);
    static void ParseTranscriptLines(const std::string& chunk, int64_t fallbackUtcMs, TranscriptCacheItem& item, bool isInitialLoad, int64_t observedNowUtcMs);
    static AgentActivityState ResolveItemActivityState(const TranscriptCacheItem* item, int64_t nowUtcMs);

    // Computes the [start, nextReset) window for a 5-hour or 7-day cycle.
    // When isOneShotFutureAnchor is true (5h cycle), an expired anchor hands back to activity-driven mode.
    static void ComputeCycleWindow(
        const std::vector<int64_t>& sortedTimestampsUtcMs,
        int64_t nowUtcMs,
        int64_t periodMs,
        const std::string& anchorIsoUtc,
        int64_t manualResetUtcMs,
        bool isOneShotFutureAnchor,
        int64_t& outCycleStartUtcMs,
        int64_t& outCycleResetAtUtcMs);

private:
    void WorkerLoop();
    void UpdateFileCacheLocked(const std::string& convId, const std::wstring& filePath);
    void AggregateLocked(const AppConfig& cfg, AggregatedUsage& agg, int64_t& outNextPermCheckMs);
    void Publish(const AggregatedUsage& agg, bool pulse, bool forcePublish);

    static bool HasUsageChanged(const AggregatedUsage& prev, const AggregatedUsage& next);

    mutable std::mutex _sync;
    std::unordered_map<std::wstring, TranscriptCacheItem> _cache;
    AppConfig _config;
    AggregatedUsage _latestUsage;
    std::function<void(bool)> _onUsageChanged;

    int _lastKnownTotalSteps = -1;
    int _lastPrimaryStepCount = -1;
    int _lastWeeklyStepCount = -1;
    bool _hasPublishedOnce = false;

    std::atomic<bool> _running{false};
    std::atomic<bool> _paused{true};
    HANDLE _wakeEvent = nullptr;
    std::thread _worker;
    int64_t _nextPermCheckDelayMs = 10000;
};

} // namespace gcm

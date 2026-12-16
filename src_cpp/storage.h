#pragma once
#include "models.h"
#include <string>

// =============================================================================
// storage.h — Atomic JSON configuration persistence for Gems
// =============================================================================
// Stores user settings in %LOCALAPPDATA%\Gems\config.json (falling back to
// .\data\config.json in restricted environments, and automatically migrating
// from the legacy GeminiCreditMonitor config folder on first launch).
// =============================================================================

namespace gcm {

class StorageService {
public:
    // Resolves and caches a writable data directory
    static std::wstring GetDataDir();

    // Returns the full path to config.json
    static std::wstring GetConfigPath();

    // Loads and validates configuration from disk (returns defaults if missing)
    static AppConfig LoadConfig();

    // Atomically writes configuration (temp file + MoveFileExW replace)
    static bool SaveConfig(const AppConfig& config);

private:
    static bool TryEnsureWritable(const std::wstring& dir);
    static bool WriteAtomic(const std::wstring& path, const std::string& content);
};

} // namespace gcm

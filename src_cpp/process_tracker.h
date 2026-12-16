#pragma once
#include <windows.h>
#include <string>

// =============================================================================
// process_tracker.h — Antigravity window detection & Windows Startup helper
// =============================================================================
// Allows Gems to:
//   1. Detect whether a visible Google Antigravity (Antigravity.exe) window is
//      open so Gems can automatically appear and enter standby with it.
//   2. Register/unregister itself under HKCU\...\Run with "--autostart".
// =============================================================================

namespace gcm {

class AntigravityProcessTracker {
public:
    // Returns true if a main Antigravity.exe window is currently open on the desktop
    static bool IsAntigravityWindowOpen();
};

class StartupRegistryHelper {
public:
    // Returns the full filesystem path to Gems.exe
    static std::wstring GetCurrentExecutablePath();

    // Enables or disables automatic silent startup ("--autostart") on Windows login
    static void ApplyAutoStart(bool enabled);
};

} // namespace gcm

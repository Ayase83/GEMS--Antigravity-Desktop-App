#pragma once
#include "models.h"
#include <windows.h>

// =============================================================================
// context_menu.h — Custom "Dark Glass" right-click popup menu rendered in GDI+
// =============================================================================
// Replaces the classic gray Win32 popup menu with a rounded dark-glass layered
// window supporting per-pixel alpha transparency:
//   - Live header card (Gems icon, activity status badge, 5h/weekly summary).
//   - One-click inline size pills (75% | 100% | 125% | 150% | 200%).
//   - Quick access to automatic balance & reset timer resynchronization.
//   - Modern ON/OFF pill toggle switches for behavior options.
//   - Destroyed immediately on close: 0 bytes of RAM retained when closed.
// =============================================================================

namespace gcm {

// Action identifiers returned by the custom dark context menu
enum class PopupMenuCommand {
    None = 0,
    Scale75 = 1001,
    Scale100 = 1002,
    Scale125 = 1003,
    Scale150 = 1004,
    Scale200 = 1005,
    QuickResync = 1008,
    SyncNow = 1009,
    ResetNow = 1010,
    RestoreHistory = 1011,
    ToggleTopmost = 1012,
    ToggleLockPos = 1013,
    ToggleSyncAgy = 1014,
    ToggleScreenOff = 1018,
    OpenSettings = 1015,
    HideSession = 1016,
    QuitApp = 1017
};

class DarkContextMenu {
public:
    // Displays the dark popup menu near anchorScreenPt and returns the selected command
    static PopupMenuCommand ShowModal(
        HINSTANCE hInst,
        HWND ownerHwnd,
        POINT anchorScreenPt,
        const AppConfig& config,
        const UsageSnapshot& snapshot,
        AgentActivityState displayedState);
};

} // namespace gcm

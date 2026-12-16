#pragma once
#include "models.h"
#include "rba_player.h"
#include <objidl.h>
#include <gdiplus.h>
#include <functional>
#include <memory>
#include <vector>

// =============================================================================
// overlay_window.h — Transparent floating window for the Gems robot (Win32 + GDI+)
// =============================================================================
// Manages the main desktop overlay widget:
//   - Borderless window with per-pixel alpha transparency (UpdateLayeredWindow).
//   - Gems robot animated at 30.0 fps above a compact dark pill bar (90x28 px)
//     displaying 5-hour credits and the weekly (7-day) quota donut chart.
//   - Anti-interference stabilizer (confirmation + minimum state hold duration)
//     preventing noisy 1-second mode flickers between states.
//   - Choreographed transitions between the 4 states (without freezing the outgoing clip).
//   - Modern dark-glass context menu (DarkContextMenu) on right-click.
// =============================================================================

namespace gcm {

class OverlayWindow {
public:
    // User-triggered actions from the widget or its right-click context menu
    struct Callbacks {
        std::function<void()> onQuickResync;    // Open settings directly on the % resync section
        std::function<void()> onSyncNow;        // Force an immediate log and Antigravity scan
        std::function<void()> onResetNow;       // Reset counters starting from now
        std::function<void()> onRestoreHistory; // Restore full log history
        std::function<void()> onOpenSettings;   // Open full settings window
        std::function<void()> onHideToTray;     // Hide Gems for the current session
        std::function<void()> onExit;           // Quit Gems completely
        std::function<void()> onConfigChanged;  // Save and apply a config change (scale, position...)
    };

    OverlayWindow(AppConfig* config, Callbacks callbacks);
    ~OverlayWindow();

    bool Create(HINSTANCE hInst);
    void Destroy();
    void Show();
    void Hide();
    bool IsVisible() const;
    HWND Hwnd() const { return _hwnd; }
    AgentActivityState DisplayedState() const { return _displayedState; }

    // Re-apply scale, opacity, and always-on-top mode after settings change
    void ApplyConfig();

    // Update displayed numbers and submit the new state to the anti-interference stabilizer
    void UpdateSnapshot(const UsageSnapshot& snap);

    // Release all graphics buffers and close .rba streams when entering standby
    void ReleaseVisualResources();
    void EnsureVisualResources();

    // Single off-screen frame render used by the automated smoke test (--smoke-test)
    bool RenderFrameOnceForTest();

private:
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT WndProc(UINT msg, WPARAM wp, LPARAM lp);

    void UpdateWindowDimensions(bool reposition);
    void RecreateSurfaceBuffers();
    void RebuildBarCache();
    void RenderAndPresent();
    void StartAnimationTimer();
    void StopAnimationTimer();

    // Anti-interference stabilization and state transition triggers
    void RequestAvatarState(AgentActivityState target);
    void CommitAvatarState(AgentActivityState newState, bool animateTransition);
    UINT ComputeStabilizationDelayMs(AgentActivityState fromState, AgentActivityState toState) const;
    void OnAnimTick();

    // Modern dark-glass right-click menu and dynamic tooltips
    void ShowContextMenu(POINT screenPt);
    void UpdateTooltipForPoint(int x, int y);
    void SetWidgetScale(double scale);
    double NowSec() const;

    // Easing curves for natural 30 fps transitions
    static double EaseQuadIn(double t);
    static double EaseQuartOut(double t);
    static double EaseCubicOut(double t);
    static double EaseSineInOut(double t);
    static double EaseBackOut(double t, double amp);

    HINSTANCE _hInst = nullptr;
    AppConfig* _config = nullptr;
    Callbacks _cb;
    UsageSnapshot _lastSnapshot;

    HWND _hwnd = nullptr;
    HWND _tooltipHwnd = nullptr;
    std::wstring _currentTooltip;
    bool _trackingMouse = false;
    bool _isHovered = false;

    // Mouse drag-and-drop tracking
    bool _dragging = false;
    POINT _dragStartScreen = {};
    POINT _dragStartWin = {};

    // Physical dimensions computed from WidgetScale (100% baseline: 90x28 bar, 86x76 robot)
    int _winW = 110;
    int _winH = 112;
    int _padPx = 4;
    int _avatarAreaH = 75;
    int _avatarW = 86;
    int _avatarH = 76;
    int _barW = 90;
    int _barH = 28;
    int _barX = 10;
    int _barY = 77;
    int _avatarX = 12;
    int _avatarY = 3;

    // Single 32-bit DIB surface reused every frame for UpdateLayeredWindow
    HDC _memDc = nullptr;
    HBITMAP _dibBmp = nullptr;
    HBITMAP _oldBmp = nullptr;
    void* _dibBits = nullptr;

    // Cached bitmap for the bottom bar: redrawn only when text or border color changes
    std::unique_ptr<Gdiplus::Bitmap> _barCache;
    bool _barDirty = true;

    // Streaming decoder for the 4 .rba animations (~200 KB RAM total)
    AvatarBank _bank;
    std::vector<uint8_t> _rbaScratch;
    std::vector<uint32_t> _frontPixels;
    std::vector<uint32_t> _backPixels;

    AgentActivityState _displayedState = AgentActivityState::Idle;
    bool _avatarInitialized = false;
    int _frontFrameIdx = -1;
    double _frontStartSec = 0.0;

    // Outgoing animation state during a choreographed transition (~350 ms)
    bool _inTransition = false;
    AgentActivityState _outgoingState = AgentActivityState::Idle;
    int _outgoingFrameIdx = -1;
    double _outgoingStartSec = 0.0;
    double _transitionStartSec = 0.0;

    // Anti-interference hysteresis state and manual double-click preview state
    bool _hasPendingState = false;
    AgentActivityState _pendingState = AgentActivityState::Idle;
    double _lastStateCommitSec = -10.0;
    bool _previewActive = false;
    AgentActivityState _previewState = AgentActivityState::Idle;
    int _pulseTickCounter = 0;
    Gdiplus::Color _borderColor = Gdiplus::Color(72, 255, 255, 255);

    LARGE_INTEGER _qpcFreq = {};
    LARGE_INTEGER _qpcOrigin = {};
    bool _animRunning = false;
};

} // namespace gcm

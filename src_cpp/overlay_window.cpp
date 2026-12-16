#include "overlay_window.h"
#include "context_menu.h"
#include "resource.h"
#include <commctrl.h>
#include <windowsx.h>
#include <cmath>
#include <cstring>

using namespace Gdiplus;

// =============================================================================
// overlay_window.cpp — 30 fps GDI+ rendering, transitions, 90x28 bar & interactions
// =============================================================================

namespace gcm {

static const wchar_t* kOverlayClassName = L"GemsOverlayWnd";

// Win32 timer IDs attached to the floating overlay window
enum TimerIds {
    kTimerAnim = 1,         // Main 33 ms cadence timer (~30.0 fps)
    kTimerDebounce = 2,     // Anti-interference stabilizer before switching state
    kTimerPreviewReset = 3  // Ends the 5 s manual preview after double-clicking Gems
};

static double Clamp01(double v) {
    if (v < 0.0) return 0.0;
    if (v > 1.0) return 1.0;
    return v;
}

// Easing functions for natural enter/exit motion of Gems
double OverlayWindow::EaseQuadIn(double t) { t = Clamp01(t); return t * t; }
double OverlayWindow::EaseQuartOut(double t) { t = 1.0 - Clamp01(t); return 1.0 - t * t * t * t; }
double OverlayWindow::EaseCubicOut(double t) { t = 1.0 - Clamp01(t); return 1.0 - t * t * t; }
double OverlayWindow::EaseSineInOut(double t) { t = Clamp01(t); return 0.5 - 0.5 * std::cos(t * 3.14159265358979323846); }
double OverlayWindow::EaseBackOut(double t, double amp) {
    t = Clamp01(t);
    double u = 1.0 - t;
    return 1.0 - (u * u * u - u * amp * std::sin(u * 3.14159265358979323846));
}

// Builds a rounded-rectangle GraphicsPath for GDI+.
static void AddRoundedRectPath(GraphicsPath& path, REAL x, REAL y, REAL w, REAL h, REAL r) {
    REAL d = r * 2.0f;
    if (d > w) d = w;
    if (d > h) d = h;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

// Status dot color on the left of the 5h credits display
static Color StatusColor(StatusLevel lvl) {
    if (lvl == StatusLevel::Error) return Color(255, 239, 68, 68);
    if (lvl == StatusLevel::Warning) return Color(255, 245, 158, 11);
    if (lvl == StatusLevel::Idle) return Color(255, 100, 116, 139);
    return Color(255, 34, 197, 94);
}

// Gradient for the 5h progress mini-bar
static void ProgressGradientColors(StatusLevel lvl, Color& c1, Color& c2) {
    if (lvl == StatusLevel::Error) { c1 = Color(255, 248, 113, 113); c2 = Color(255, 220, 38, 38); }
    else if (lvl == StatusLevel::Warning) { c1 = Color(255, 251, 191, 36); c2 = Color(255, 249, 115, 22); }
    else if (lvl == StatusLevel::Idle) { c1 = Color(255, 100, 116, 139); c2 = Color(255, 100, 116, 139); }
    else { c1 = Color(255, 56, 189, 248); c2 = Color(255, 52, 211, 153); }
}

// Gradient for the weekly (7-day) donut ring
static void PieGradientColors(StatusLevel lvl, Color& c1, Color& c2) {
    if (lvl == StatusLevel::Error) { c1 = Color(255, 248, 113, 113); c2 = Color(255, 220, 38, 38); }
    else if (lvl == StatusLevel::Warning) { c1 = Color(255, 251, 191, 36); c2 = Color(255, 249, 115, 22); }
    else if (lvl == StatusLevel::Idle) { c1 = Color(255, 100, 116, 139); c2 = Color(255, 100, 116, 139); }
    else { c1 = Color(255, 167, 139, 250); c2 = Color(255, 56, 189, 248); }
}

OverlayWindow::OverlayWindow(AppConfig* config, Callbacks callbacks)
    : _config(config), _cb(std::move(callbacks)) {
    QueryPerformanceFrequency(&_qpcFreq);
    QueryPerformanceCounter(&_qpcOrigin);
}

OverlayWindow::~OverlayWindow() {
    Destroy();
}

// High-precision monotonic clock (in seconds) to lock frames at 30.0 fps without drift.
double OverlayWindow::NowSec() const {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)(now.QuadPart - _qpcOrigin.QuadPart) / (double)_qpcFreq.QuadPart;
}

bool OverlayWindow::Create(HINSTANCE hInst) {
    _hInst = hInst;
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = StaticWndProc;
    wc.hInstance = hInst;
    wc.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR);
    wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kOverlayClassName;
    wc.style = CS_DBLCLKS;
    RegisterClassExW(&wc);

    // WS_EX_LAYERED: enables per-pixel alpha transparency via UpdateLayeredWindow
    // WS_EX_TOOLWINDOW: hides the window from the taskbar and Alt+Tab switcher
    DWORD exStyle = WS_EX_LAYERED | WS_EX_TOOLWINDOW | (_config->AlwaysOnTop ? WS_EX_TOPMOST : 0);
    _hwnd = CreateWindowExW(
        exStyle,
        kOverlayClassName,
        L"Gems",
        WS_POPUP,
        0, 0, 120, 120,
        nullptr, nullptr, hInst, this);
    if (!_hwnd) return false;

    // Create native Windows tooltip control (shows detailed stats on hover)
    _tooltipHwnd = CreateWindowExW(
        WS_EX_TOPMOST,
        TOOLTIPS_CLASSW,
        nullptr,
        WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        _hwnd, nullptr, hInst, nullptr);
    if (_tooltipHwnd) {
        SetWindowPos(_tooltipHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SendMessageW(_tooltipHwnd, TTM_SETMAXTIPWIDTH, 0, 350);
        SendMessageW(_tooltipHwnd, TTM_SETDELAYTIME, TTDT_INITIAL, 300);
        SendMessageW(_tooltipHwnd, TTM_SETDELAYTIME, TTDT_AUTOPOP, 12000);

        TOOLINFOW ti = {};
        ti.cbSize = sizeof(ti);
        ti.uFlags = TTF_SUBCLASS;
        ti.hwnd = _hwnd;
        ti.uId = 1;
        ti.lpszText = const_cast<wchar_t*>(L"Gems");
        GetClientRect(_hwnd, &ti.rect);
        SendMessageW(_tooltipHwnd, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    }

    UpdateWindowDimensions(true);
    CommitAvatarState(AgentActivityState::Idle, false);
    RenderAndPresent();
    return true;
}

void OverlayWindow::Destroy() {
    StopAnimationTimer();
    if (_hwnd) {
        KillTimer(_hwnd, kTimerDebounce);
        KillTimer(_hwnd, kTimerPreviewReset);
    }
    if (_tooltipHwnd) {
        DestroyWindow(_tooltipHwnd);
        _tooltipHwnd = nullptr;
    }
    if (_hwnd) {
        DestroyWindow(_hwnd);
        _hwnd = nullptr;
    }
    if (_memDc) {
        if (_oldBmp) SelectObject(_memDc, _oldBmp);
        if (_dibBmp) DeleteObject(_dibBmp);
        DeleteDC(_memDc);
        _memDc = nullptr;
        _dibBmp = nullptr;
        _oldBmp = nullptr;
        _dibBits = nullptr;
    }
    _barCache.reset();
    _bank.CloseAll();
}

void OverlayWindow::Show() {
    if (!_hwnd) return;
    EnsureVisualResources();
    ShowWindow(_hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(_hwnd, _config->AlwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST,
        0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    StartAnimationTimer();
    RenderAndPresent();
}

void OverlayWindow::Hide() {
    if (!_hwnd) return;
    StopAnimationTimer();
    ShowWindow(_hwnd, SW_HIDE);
}

bool OverlayWindow::IsVisible() const {
    return _hwnd && IsWindowVisible(_hwnd);
}

void OverlayWindow::ReleaseVisualResources() {
    StopAnimationTimer();
    if (_hwnd) {
        KillTimer(_hwnd, kTimerDebounce);
        KillTimer(_hwnd, kTimerPreviewReset);
    }
    _inTransition = false;
    _frontFrameIdx = -1;
    _outgoingFrameIdx = -1;
    _frontPixels.clear();
    _frontPixels.shrink_to_fit();
    _backPixels.clear();
    _backPixels.shrink_to_fit();
    _rbaScratch.clear();
    _rbaScratch.shrink_to_fit();
    _barCache.reset();
    _barDirty = true;
    _bank.CloseAll();
    AvatarBank::TrimProcessMemory();
}

void OverlayWindow::EnsureVisualResources() {
    if (!_bank.GetStream(_displayedState)) {
        _bank.EnsureStateOpen(_displayedState);
    }
    _barDirty = true;
    if (IsVisible()) {
        StartAnimationTimer();
        RenderAndPresent();
    }
}

bool OverlayWindow::RenderFrameOnceForTest() {
    _barDirty = true;
    RebuildBarCache();
    RbaStream* s = _bank.GetStream(_displayedState);
    if (!s) return false;
    if (!s->DecodeFrame(0, _frontPixels, _rbaScratch)) return false;
    RenderAndPresent();
    return true;
}

void OverlayWindow::StartAnimationTimer() {
    if (_hwnd && !_animRunning) {
        SetTimer(_hwnd, kTimerAnim, 33, nullptr);
        _animRunning = true;
    }
}

void OverlayWindow::StopAnimationTimer() {
    if (_hwnd && _animRunning) {
        KillTimer(_hwnd, kTimerAnim);
        _animRunning = false;
    }
}

// Computes all physical widget coordinates from the chosen scale factor (60% to 250%).
// The horizontal center of the Gems robot and the dark bar are aligned to the pixel.
void OverlayWindow::UpdateWindowDimensions(bool reposition) {
    double s = (_config->WidgetScale >= 0.6 && _config->WidgetScale <= 2.5) ? _config->WidgetScale : 1.0;

    _padPx = std::max(4, (int)std::lround(6.0 * s));
    _barW = std::max(60, (int)std::lround(90.0 * s));
    _barH = std::max(18, (int)std::lround(28.0 * s));
    _avatarAreaH = std::max(45, (int)std::lround(75.0 * s));
    _avatarW = std::max(52, (int)std::lround(86.0 * s));
    _avatarH = std::max(46, (int)std::lround(76.0 * s));

    int contentW = std::max(_barW + 2, _avatarW + 4);
    int overlapY = std::max(1, (int)std::lround(2.0 * s));
    int topExtra = std::max(4, (int)std::lround(6.0 * s));

    _winW = contentW + _padPx * 2;
    _winH = topExtra + _avatarAreaH - overlapY + (_barH + 2) + _padPx;

    // Shared vertical center axis between Gems and the dark bar
    int centerX = _winW / 2;
    _barX = centerX - (_barW + 2) / 2;
    _barY = topExtra + _avatarAreaH - overlapY;
    _avatarX = centerX - _avatarW / 2;
    _avatarY = topExtra + _avatarAreaH - _avatarH;

    RecreateSurfaceBuffers();
    _barDirty = true;

    if (_hwnd) {
        int x = 0, y = 0;
        RECT curRc = {};
        GetWindowRect(_hwnd, &curRc);

        if (reposition) {
            RECT work = {};
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
            int vLeft = GetSystemMetrics(SM_XVIRTUALSCREEN);
            int vTop = GetSystemMetrics(SM_YVIRTUALSCREEN);
            int vRight = vLeft + GetSystemMetrics(SM_CXVIRTUALSCREEN);
            int vBottom = vTop + GetSystemMetrics(SM_CYVIRTUALSCREEN);

            if (_config->WindowLeft < 0 || _config->WindowTop < 0) {
                x = std::max((int)work.left + 8, (int)work.right - _winW - 14);
                y = std::max((int)work.top + 8, (int)work.bottom - _winH - 14);
            } else {
                x = (int)std::lround(_config->WindowLeft);
                y = (int)std::lround(_config->WindowTop);
                x = std::max(vLeft, std::min(vRight - 60, x));
                y = std::max(vTop, std::min(vBottom - 40, y));
            }
        } else {
            // When zooming (Ctrl+Wheel / menu), keep the bottom-center anchored in place
            int oldBottom = curRc.bottom;
            int oldCenterX = (curRc.left + curRc.right) / 2;
            x = oldCenterX - _winW / 2;
            y = oldBottom - _winH;
        }

        SetWindowPos(_hwnd, _config->AlwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST,
            x, y, _winW, _winH, SWP_NOACTIVATE);

        if (_tooltipHwnd) {
            TOOLINFOW ti = {};
            ti.cbSize = sizeof(ti);
            ti.hwnd = _hwnd;
            ti.uId = 1;
            ti.rect = { 0, 0, _winW, _winH };
            SendMessageW(_tooltipHwnd, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti);
        }
    }
}

// Creates the 32-bit PBGRA DIB memory buffer used by UpdateLayeredWindow.
void OverlayWindow::RecreateSurfaceBuffers() {
    if (_memDc) {
        if (_oldBmp) SelectObject(_memDc, _oldBmp);
        if (_dibBmp) DeleteObject(_dibBmp);
        DeleteDC(_memDc);
        _memDc = nullptr;
        _dibBmp = nullptr;
        _oldBmp = nullptr;
        _dibBits = nullptr;
    }

    HDC screenDc = GetDC(nullptr);
    _memDc = CreateCompatibleDC(screenDc);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = _winW;
    bmi.bmiHeader.biHeight = -_winH; // Negative height = top-down scanlines
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    _dibBmp = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &_dibBits, nullptr, 0);
    _oldBmp = (HBITMAP)SelectObject(_memDc, _dibBmp);
    ReleaseDC(nullptr, screenDc);

    _barCache.reset();
}

// Pre-renders the 90x28 dark bar (5h credits + gauge + weekly donut) into a cached bitmap.
// During Gems' 30 fps animation, GDI+ never re-renders text or the donut on every frame.
void OverlayWindow::RebuildBarCache() {
    double s = (_config->WidgetScale >= 0.6 && _config->WidgetScale <= 2.5) ? _config->WidgetScale : 1.0;
    int bw = _barW + 2;
    int bh = _barH + 2;

    if (!_barCache || (int)_barCache->GetWidth() != bw || (int)_barCache->GetHeight() != bh) {
        _barCache.reset(new Bitmap(bw, bh, PixelFormat32bppPARGB));
    }

    Graphics g(_barCache.get());
    g.Clear(Color(0, 0, 0, 0));
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);

    REAL sf = (REAL)s;

    // 1. Subtle 1 px outer dark halo (lightweight alternative to an expensive blur shader)
    {
        GraphicsPath outerP;
        AddRoundedRectPath(outerP, 0.5f, 0.5f, (REAL)bw - 1.0f, (REAL)bh - 1.0f, 9.0f * sf);
        Pen outerPen(Color(120, 0, 0, 0), 1.0f);
        g.DrawPath(&outerPen, &outerP);
    }

    // 2. Dark glass background and dynamic border (subtle white, blue on hover, orange on WaitingPermission)
    {
        GraphicsPath cardP;
        AddRoundedRectPath(cardP, 1.0f, 1.0f, (REAL)_barW, (REAL)_barH, 8.0f * sf);
        SolidBrush bgBrush(Color(242, 15, 21, 34));
        g.FillPath(&bgBrush, &cardP);

        Pen borderPen(_borderColor, std::max(1.0f, 1.0f * sf));
        g.DrawPath(&borderPen, &cardP);
    }

    REAL padL = 5.0f * sf;
    REAL padR = 3.5f * sf;
    REAL pieDia = 22.0f * sf;
    REAL pieX = 1.0f + (REAL)_barW - padR - pieDia;
    REAL pieY = 1.0f + ((REAL)_barH - pieDia) * 0.5f;

    // 3. Right side: Weekly (7-day) progress donut chart with centered %
    {
        SolidBrush pieBgBrush(Color(50, 255, 255, 255));
        g.FillEllipse(&pieBgBrush, pieX, pieY, pieDia, pieDia);

        double wp = std::max(0.0, std::min(100.0, _lastSnapshot.WeeklyPercent));
        if (wp > 0.1) {
            Color c1, c2;
            PieGradientColors(_lastSnapshot.WeeklyLevel, c1, c2);
            LinearGradientBrush pieBrush(RectF(pieX, pieY, pieDia, pieDia), c1, c2, 45.0f);
            if (wp >= 99.9) {
                g.FillEllipse(&pieBrush, pieX, pieY, pieDia, pieDia);
            } else {
                REAL sweep = (REAL)(wp * 3.6);
                g.FillPie(&pieBrush, pieX, pieY, pieDia, pieDia, -90.0f, sweep);
            }
        }

        REAL innerDia = 15.8f * sf;
        REAL innerX = pieX + (pieDia - innerDia) * 0.5f;
        REAL innerY = pieY + (pieDia - innerDia) * 0.5f;
        SolidBrush cutoutBrush(Color(255, 15, 21, 34));
        g.FillEllipse(&cutoutBrush, innerX, innerY, innerDia, innerDia);

        wchar_t pctBuf[16];
        swprintf(pctBuf, 16, L"%.0f%%", std::round(wp));

        FontFamily ff(L"Segoe UI");
        REAL pctFontPx = (wp >= 99.5 ? 6.4f : 7.3f) * sf;
        Font pctFont(&ff, pctFontPx, FontStyleBold, UnitPixel);
        SolidBrush whiteBrush(Color(255, 255, 255, 255));
        StringFormat sfCenter;
        sfCenter.SetAlignment(StringAlignmentCenter);
        sfCenter.SetLineAlignment(StringAlignmentCenter);
        sfCenter.SetFormatFlags(StringFormatFlagsNoWrap);
        g.DrawString(pctBuf, -1, &pctFont, RectF(pieX, pieY + 0.5f * sf, pieDia, pieDia), &sfCenter, &whiteBrush);
    }

    // 4. Left side: Status dot + 5h credits (auto-shrinks if text is wide) + progress bar
    REAL leftX = 1.0f + padL;
    REAL maxTextW = pieX - leftX - 3.5f * sf;
    REAL textRowY = 1.0f + 3.2f * sf;

    FontFamily ff(L"Segoe UI");
    StringFormat sfLeft(StringFormat::GenericTypographic());
    sfLeft.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);

    REAL dotDia = 4.5f * sf;
    REAL dotGap = 3.0f * sf;
    REAL valPx = 11.2f * sf;
    REAL budPx = 8.4f * sf;

    auto measureRow = [&](REAL scaleMul, REAL& outValW, REAL& outBudW, REAL& outValH, REAL& outBudH) {
        Font fVal(&ff, valPx * scaleMul, FontStyleBold, UnitPixel);
        Font fBud(&ff, budPx * scaleMul, FontStyleRegular, UnitPixel);
        RectF rVal, rBud;
        g.MeasureString(_lastSnapshot.PrimaryValueText.c_str(), -1, &fVal, PointF(0, 0), &sfLeft, &rVal);
        outValW = rVal.Width;
        outValH = rVal.Height;
        if (!_lastSnapshot.BudgetText.empty()) {
            g.MeasureString(_lastSnapshot.BudgetText.c_str(), -1, &fBud, PointF(0, 0), &sfLeft, &rBud);
            outBudW = rBud.Width;
            outBudH = rBud.Height;
        } else {
            outBudW = 0; outBudH = 0;
        }
    };

    REAL valW = 0, budW = 0, valH = 0, budH = 0;
    measureRow(1.0f, valW, budW, valH, budH);
    REAL totalW = dotDia + dotGap + valW + 1.0f * sf + budW;
    REAL textScale = 1.0f;
    if (totalW > maxTextW && totalW > 1.0f) {
        textScale = std::max(0.65f, (maxTextW - dotDia - dotGap) / std::max(1.0f, valW + 1.0f * sf + budW));
        measureRow(textScale, valW, budW, valH, budH);
    }

    {
        SolidBrush dotBrush(StatusColor(_lastSnapshot.Level));
        REAL dotY = textRowY + (valH - dotDia) * 0.52f;
        g.FillEllipse(&dotBrush, leftX, dotY, dotDia, dotDia);
    }

    {
        Font fVal(&ff, valPx * textScale, FontStyleBold, UnitPixel);
        Font fBud(&ff, budPx * textScale, FontStyleRegular, UnitPixel);
        SolidBrush valBrush(Color(255, 255, 255, 255));
        SolidBrush budBrush(Color(255, 203, 213, 225));

        REAL curX = leftX + dotDia + dotGap;
        g.DrawString(_lastSnapshot.PrimaryValueText.c_str(), -1, &fVal, PointF(curX, textRowY), &sfLeft, &valBrush);
        if (!_lastSnapshot.BudgetText.empty()) {
            REAL budY = textRowY + (valH - budH) - 0.8f * sf;
            g.DrawString(_lastSnapshot.BudgetText.c_str(), -1, &fBud, PointF(curX + valW + 0.8f * sf, budY), &sfLeft, &budBrush);
        }
    }

    {
        REAL trackW = std::max(20.0f, maxTextW - 1.0f * sf);
        REAL trackH = std::max(2.5f, 3.4f * sf);
        REAL trackY = 1.0f + (REAL)_barH - 4.0f * sf - trackH;
        REAL rad = trackH * 0.5f;

        GraphicsPath trackP;
        AddRoundedRectPath(trackP, leftX, trackY, trackW, trackH, rad);
        SolidBrush trackBg(Color(52, 255, 255, 255));
        g.FillPath(&trackBg, &trackP);

        double pct = std::max(0.0, std::min(100.0, _lastSnapshot.ProgressPercent));
        REAL fillW = trackW * (REAL)(pct / 100.0);
        if (fillW >= 1.5f) {
            Color c1, c2;
            ProgressGradientColors(_lastSnapshot.Level, c1, c2);
            LinearGradientBrush fillBrush(RectF(leftX, trackY, trackW, trackH), c1, c2, 0.0f);
            GraphicsPath fillP;
            AddRoundedRectPath(fillP, leftX, trackY, fillW, trackH, rad);
            g.FillPath(&fillBrush, &fillP);
        }
    }

    _barDirty = false;
}

// Draws a decoded 144x128 Gems frame with scale, vertical shift, and alpha (for transitions).
static void DrawPbgraFrameTransformed(
    Graphics& g,
    const std::vector<uint32_t>& pixels,
    int srcW, int srcH,
    REAL dstX, REAL dstY, REAL dstW, REAL dstH,
    double scaleX, double scaleY, double shiftY, double alpha) {

    if (pixels.size() < (size_t)(srcW * srcH) || alpha <= 0.005) return;

    Bitmap frameBmp(srcW, srcH, srcW * 4, PixelFormat32bppPARGB, (BYTE*)pixels.data());

    // Pivot point near the base of the robot (50% X, 82% Y)
    REAL pivX = dstX + dstW * 0.5f;
    REAL pivY = dstY + dstH * 0.82f;
    REAL drawW = dstW * (REAL)scaleX;
    REAL drawH = dstH * (REAL)scaleY;
    REAL drawX = pivX - drawW * 0.5f;
    REAL drawY = pivY - drawH * 0.82f + (REAL)shiftY;

    if (alpha >= 0.995) {
        g.DrawImage(&frameBmp, RectF(drawX, drawY, drawW, drawH), 0, 0, (REAL)srcW, (REAL)srcH, UnitPixel);
    } else {
        ColorMatrix cm = {{
            {1, 0, 0, 0, 0},
            {0, 1, 0, 0, 0},
            {0, 0, 1, 0, 0},
            {0, 0, 0, (REAL)alpha, 0},
            {0, 0, 0, 0, 1}
        }};
        ImageAttributes ia;
        ia.SetColorMatrix(&cm, ColorMatrixFlagsDefault, ColorAdjustTypeBitmap);
        g.DrawImage(&frameBmp, RectF(drawX, drawY, drawW, drawH), 0, 0, (REAL)srcW, (REAL)srcH, UnitPixel, &ia);
    }
}

// Composites the cached bar + current 30 fps Gems frame and presents it to the screen.
void OverlayWindow::RenderAndPresent() {
    if (!_hwnd || !_memDc || !_dibBits) return;
    if (_barDirty || !_barCache) RebuildBarCache();

    std::memset(_dibBits, 0, (size_t)_winW * (size_t)_winH * 4);

    Bitmap surfaceBmp(_winW, _winH, _winW * 4, PixelFormat32bppPARGB, (BYTE*)_dibBits);
    Graphics g(&surfaceBmp);
    g.SetCompositingMode(CompositingModeSourceOver);
    g.SetInterpolationMode(InterpolationModeBilinear);

    // 1. Direct blit of the cached bottom bar
    if (_barCache) {
        g.DrawImage(_barCache.get(), _barX, _barY);
    }

    // 2. Composite Gems (with choreographed transition when switching states)
    double now = NowSec();
    double s = (_config->WidgetScale >= 0.6 && _config->WidgetScale <= 2.5) ? _config->WidgetScale : 1.0;

    RbaStream* activeStream = _bank.GetStream(_displayedState);
    int srcW = activeStream ? (int)activeStream->Width() : 144;
    int srcH = activeStream ? (int)activeStream->Height() : 128;

    if (_inTransition) {
        double dt = now - _transitionStartSec;
        if (dt >= 0.36) {
            _inTransition = false;
            _outgoingFrameIdx = -1;
        } else {
            // Outgoing state fades out cleanly in 175 ms while still playing at 30 fps
            if (dt < 0.18 && !_backPixels.empty()) {
                double u = EaseQuadIn(dt / 0.175);
                double outAlpha = 1.0 - u;
                double outScale = 1.0 - 0.12 * u;
                double outShift = ((_outgoingState == AgentActivityState::Idle) ? -4.5 : 4.5) * s * u;
                DrawPbgraFrameTransformed(g, _backPixels, srcW, srcH,
                    (REAL)_avatarX, (REAL)_avatarY, (REAL)_avatarW, (REAL)_avatarH,
                    outScale, outScale, outShift, outAlpha);
            }

            // Incoming state enters after a 65 ms stagger with state-specific motion physics
            if (dt >= 0.065 && !_frontPixels.empty()) {
                double tIn = dt - 0.065;
                double inAlpha = EaseQuartOut(tIn / 0.21);

                double enterShiftY = 6.0 * s;
                double enterScaleX = 0.92;
                double enterScaleY = 0.92;
                double enterDur = 0.24;
                double motionP = EaseCubicOut(tIn / enterDur);

                if (_displayedState == AgentActivityState::WaitingPermission) {
                    enterShiftY = 10.0 * s;
                    enterScaleX = 0.88;
                    enterScaleY = 0.82;
                    enterDur = 0.28;
                    motionP = EaseBackOut(tIn / enterDur, 0.45);
                } else if (_displayedState == AgentActivityState::Working) {
                    enterShiftY = 7.0 * s;
                    enterScaleX = 0.90;
                    enterScaleY = 0.88;
                    enterDur = 0.25;
                    motionP = EaseBackOut(tIn / enterDur, 0.28);
                } else if (_displayedState == AgentActivityState::Idle) {
                    enterShiftY = -5.0 * s;
                    enterScaleX = 1.04;
                    enterScaleY = 1.04;
                    enterDur = 0.29;
                    motionP = EaseSineInOut(tIn / enterDur);
                }

                double curScaleX = enterScaleX + (1.0 - enterScaleX) * motionP;
                double curScaleY = enterScaleY + (1.0 - enterScaleY) * motionP;
                double curShiftY = enterShiftY * (1.0 - motionP);

                DrawPbgraFrameTransformed(g, _frontPixels, srcW, srcH,
                    (REAL)_avatarX, (REAL)_avatarY, (REAL)_avatarW, (REAL)_avatarH,
                    curScaleX, curScaleY, curShiftY, inAlpha);
            }
        }
    }

    if (!_inTransition && !_frontPixels.empty()) {
        DrawPbgraFrameTransformed(g, _frontPixels, srcW, srcH,
            (REAL)_avatarX, (REAL)_avatarY, (REAL)_avatarW, (REAL)_avatarH,
            1.0, 1.0, 0.0, 1.0);
    }

    // 3. Atomic update of the transparent Windows layered window
    HDC screenDc = GetDC(nullptr);
    POINT ptSrc = { 0, 0 };
    SIZE sz = { _winW, _winH };
    BLENDFUNCTION bf = {};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = (BYTE)std::max(80, std::min(255, (int)std::lround(_config->Opacity * 255.0)));
    bf.AlphaFormat = AC_SRC_ALPHA;

    UpdateLayeredWindow(_hwnd, screenDc, nullptr, &sz, _memDc, &ptSrc, 0, &bf, ULW_ALPHA);
    ReleaseDC(nullptr, screenDc);
}

// Animation tick invoked every 33 ms (~30 fps) only while Gems is visible.
void OverlayWindow::OnAnimTick() {
    if (!IsVisible()) return;
    double now = NowSec();
    bool needPresent = _inTransition || _barDirty;

    RbaStream* activeStream = _bank.GetStream(_displayedState);
    if (activeStream && activeStream->FrameCount() > 0) {
        double dt = std::max(0.0, now - _frontStartSec);
        int idx = (int)std::floor(dt * (double)activeStream->Fps()) % (int)activeStream->FrameCount();
        if (idx != _frontFrameIdx) {
            _frontFrameIdx = idx;
            activeStream->DecodeFrame((uint32_t)idx, _frontPixels, _rbaScratch);
            needPresent = true;
        }
    }

    if (_inTransition && (now - _transitionStartSec) < 0.18) {
        RbaStream* outStream = _bank.GetStream(_outgoingState);
        if (outStream && outStream->FrameCount() > 0) {
            double dtOut = std::max(0.0, now - _outgoingStartSec);
            int outIdx = (int)std::floor(dtOut * (double)outStream->Fps()) % (int)outStream->FrameCount();
            if (outIdx != _outgoingFrameIdx) {
                _outgoingFrameIdx = outIdx;
                outStream->DecodeFrame((uint32_t)outIdx, _backPixels, _rbaScratch);
                needPresent = true;
            }
        }
    }

    // Gentle 10 Hz orange border pulse while Gems is waiting for user permission
    if (_displayedState == AgentActivityState::WaitingPermission) {
        _pulseTickCounter++;
        if ((_pulseTickCounter % 3) == 0) {
            double wave = 0.5 + 0.5 * std::sin(now * 3.8);
            BYTE a = (BYTE)(155 + (int)std::lround(90.0 * wave));
            BYTE g = (BYTE)(146 + (int)std::lround(45.0 * wave));
            BYTE b = (BYTE)(60 - (int)std::lround(24.0 * wave));
            _borderColor = Color(a, 251, g, b);
            _barDirty = true;
            needPresent = true;
        }
    }

    if (needPresent) {
        RenderAndPresent();
    }
}

// Computes the stabilization delay before committing an automatic state change:
// combines a confirmation window (absorbs ~1s glitches) and a minimum dwell time (1.8s).
UINT OverlayWindow::ComputeStabilizationDelayMs(AgentActivityState fromState, AgentActivityState toState) const {
    UINT confirmMs = 1100;
    if (toState == AgentActivityState::WaitingPermission) {
        confirmMs = 350;
    } else if (fromState == AgentActivityState::Idle) {
        confirmMs = 450;
    } else if (toState == AgentActivityState::Idle) {
        confirmMs = 1800;
    } else if (fromState == AgentActivityState::Working && toState == AgentActivityState::Thinking) {
        confirmMs = 1650;
    } else if (fromState == AgentActivityState::Thinking && toState == AgentActivityState::Working) {
        confirmMs = 1150;
    } else if (fromState == AgentActivityState::WaitingPermission) {
        confirmMs = 500;
    }

    const double kMinDwellSec = 1.80;
    double elapsedSinceCommit = NowSec() - _lastStateCommitSec;
    UINT remainingDwellMs = 0;
    if (_avatarInitialized && elapsedSinceCommit >= 0.0 && elapsedSinceCommit < kMinDwellSec) {
        remainingDwellMs = (UINT)std::lround((kMinDwellSec - elapsedSinceCommit) * 1000.0);
    }

    return std::max(confirmMs, remainingDwellMs);
}

void OverlayWindow::RequestAvatarState(AgentActivityState target) {
    if (_previewActive) return;
    if (!_avatarInitialized) {
        CommitAvatarState(target, false);
        return;
    }

    // If raw state returns to the currently displayed state before the timer fires, cancel the glitch
    if (_displayedState == target) {
        if (_hasPendingState) {
            _hasPendingState = false;
            if (_hwnd) KillTimer(_hwnd, kTimerDebounce);
        }
        return;
    }

    // Do not restart the timer if we are already waiting to confirm this same target state
    if (_hasPendingState && _pendingState == target) {
        return;
    }

    _pendingState = target;
    _hasPendingState = true;
    UINT delayMs = ComputeStabilizationDelayMs(_displayedState, target);
    if (_hwnd) {
        SetTimer(_hwnd, kTimerDebounce, delayMs, nullptr);
    }
}

void OverlayWindow::CommitAvatarState(AgentActivityState newState, bool animateTransition) {
    if (_avatarInitialized && _displayedState == newState) return;

    double now = NowSec();
    _lastStateCommitSec = now;
    if (animateTransition && _avatarInitialized && !_frontPixels.empty()) {
        _inTransition = true;
        _outgoingState = _displayedState;
        _outgoingStartSec = _frontStartSec;
        _outgoingFrameIdx = _frontFrameIdx;
        _backPixels = _frontPixels;
        _transitionStartSec = now;
    } else {
        _inTransition = false;
        _outgoingFrameIdx = -1;
    }

    _displayedState = newState;
    _avatarInitialized = true;
    _frontStartSec = now;
    _frontFrameIdx = 0;

    if (newState == AgentActivityState::WaitingPermission) {
        _borderColor = Color(235, 251, 146, 60);
    } else if (_isHovered) {
        _borderColor = Color(145, 96, 165, 250);
    } else {
        _borderColor = Color(72, 255, 255, 255);
    }
    _barDirty = true;

    RbaStream* s = _bank.GetStream(newState);
    if (s && s->FrameCount() > 0) {
        s->DecodeFrame(0, _frontPixels, _rbaScratch);
    }
    if (IsVisible()) RenderAndPresent();
}

void OverlayWindow::ApplyConfig() {
    if (!_hwnd) return;
    UpdateWindowDimensions(false);
    SetWindowPos(_hwnd, _config->AlwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST,
        0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    _barDirty = true;
    if (IsVisible()) RenderAndPresent();
}

void OverlayWindow::UpdateSnapshot(const UsageSnapshot& snap) {
    _lastSnapshot = snap;
    _barDirty = true;
    RequestAvatarState(snap.ActivityState);
    if (IsVisible()) RenderAndPresent();
}

void OverlayWindow::SetWidgetScale(double scale) {
    double clamped = std::max(0.6, std::min(2.5, std::round(scale * 100.0) / 100.0));
    _config->WidgetScale = clamped;
    UpdateWindowDimensions(false);
    if (IsVisible()) RenderAndPresent();
    if (_cb.onConfigChanged) _cb.onConfigChanged();
}

// Displays the modern "Dark Glass" context menu on right-click over Gems or the bar.
void OverlayWindow::ShowContextMenu(POINT screenPt) {
    PopupMenuCommand cmd = DarkContextMenu::ShowModal(
        _hInst, _hwnd, screenPt, *_config, _lastSnapshot, _displayedState);

    switch (cmd) {
        case PopupMenuCommand::Scale75: SetWidgetScale(0.75); break;
        case PopupMenuCommand::Scale100: SetWidgetScale(1.0); break;
        case PopupMenuCommand::Scale125: SetWidgetScale(1.25); break;
        case PopupMenuCommand::Scale150: SetWidgetScale(1.5); break;
        case PopupMenuCommand::Scale200: SetWidgetScale(2.0); break;
        case PopupMenuCommand::QuickResync: if (_cb.onQuickResync) _cb.onQuickResync(); break;
        case PopupMenuCommand::SyncNow: if (_cb.onSyncNow) _cb.onSyncNow(); break;
        case PopupMenuCommand::ResetNow: if (_cb.onResetNow) _cb.onResetNow(); break;
        case PopupMenuCommand::RestoreHistory: if (_cb.onRestoreHistory) _cb.onRestoreHistory(); break;
        case PopupMenuCommand::ToggleTopmost:
            _config->AlwaysOnTop = !_config->AlwaysOnTop;
            ApplyConfig();
            if (_cb.onConfigChanged) _cb.onConfigChanged();
            break;
        case PopupMenuCommand::ToggleLockPos:
            _config->LockPosition = !_config->LockPosition;
            if (_cb.onConfigChanged) _cb.onConfigChanged();
            break;
        case PopupMenuCommand::ToggleSyncAgy:
            _config->SyncWithAntigravity = !_config->SyncWithAntigravity;
            if (_cb.onConfigChanged) _cb.onConfigChanged();
            break;
        case PopupMenuCommand::ToggleScreenOff:
            _config->TurnOffScreenOnIdle = !_config->TurnOffScreenOnIdle;
            if (_cb.onConfigChanged) _cb.onConfigChanged();
            break;
        case PopupMenuCommand::OpenSettings: if (_cb.onOpenSettings) _cb.onOpenSettings(); break;
        case PopupMenuCommand::HideSession: if (_cb.onHideToTray) _cb.onHideToTray(); break;
        case PopupMenuCommand::QuitApp: if (_cb.onExit) _cb.onExit(); break;
        default: break;
    }
}

void OverlayWindow::UpdateTooltipForPoint(int x, int y) {
    if (!_tooltipHwnd) return;
    std::wstring nextTip;
    if (y < _barY) {
        const wchar_t* lbl = L"Repos";
        if (_displayedState == AgentActivityState::Thinking) lbl = L"Réflexion";
        else if (_displayedState == AgentActivityState::Working) lbl = L"Au travail";
        else if (_displayedState == AgentActivityState::WaitingPermission) lbl = L"Autorisation requise (débloquer un fichier)";
        nextTip = std::wstring(L"Gems — État : ") + lbl + L"\nDouble-cliquer sur Gems pour tester les 4 états\nClic droit pour le menu rapide";
    } else if (x >= _barX + (_barW * 68 / 100)) {
        nextTip = _lastSnapshot.WeeklyTooltipText;
    } else {
        nextTip = _lastSnapshot.TooltipText;
    }

    if (nextTip != _currentTooltip) {
        _currentTooltip = nextTip;
        TOOLINFOW ti = {};
        ti.cbSize = sizeof(ti);
        ti.hwnd = _hwnd;
        ti.uId = 1;
        ti.lpszText = const_cast<wchar_t*>(_currentTooltip.c_str());
        SendMessageW(_tooltipHwnd, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
    }
}

LRESULT CALLBACK OverlayWindow::StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    OverlayWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        self = (OverlayWindow*)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)self);
        self->_hwnd = hwnd;
    } else {
        self = (OverlayWindow*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    }
    if (self) return self->WndProc(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT OverlayWindow::WndProc(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TIMER:
            if (wp == kTimerAnim) {
                OnAnimTick();
            } else if (wp == kTimerDebounce) {
                KillTimer(_hwnd, kTimerDebounce);
                if (_hasPendingState && !_previewActive) {
                    _hasPendingState = false;
                    CommitAvatarState(_pendingState, true);
                }
            } else if (wp == kTimerPreviewReset) {
                KillTimer(_hwnd, kTimerPreviewReset);
                _previewActive = false;
                CommitAvatarState(_lastSnapshot.ActivityState, true);
            }
            return 0;

        case WM_MOUSEMOVE: {
            if (!_trackingMouse) {
                TRACKMOUSEEVENT tme = {};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = _hwnd;
                TrackMouseEvent(&tme);
                _trackingMouse = true;
                _isHovered = true;
                if (_displayedState != AgentActivityState::WaitingPermission) {
                    _borderColor = Color(145, 96, 165, 250);
                    _barDirty = true;
                    RenderAndPresent();
                }
            }
            if (_dragging && !_config->LockPosition) {
                POINT cur = {};
                GetCursorPos(&cur);
                int nx = _dragStartWin.x + (cur.x - _dragStartScreen.x);
                int ny = _dragStartWin.y + (cur.y - _dragStartScreen.y);
                SetWindowPos(_hwnd, nullptr, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            } else {
                UpdateTooltipForPoint(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            _trackingMouse = false;
            _isHovered = false;
            if (_displayedState != AgentActivityState::WaitingPermission) {
                _borderColor = Color(72, 255, 255, 255);
                _barDirty = true;
                RenderAndPresent();
            }
            return 0;

        case WM_LBUTTONDBLCLK: {
            // Double-click on the robot: cycles through all 4 states in an instant 5 s preview
            int y = GET_Y_LPARAM(lp);
            if (y < _barY) {
                KillTimer(_hwnd, kTimerDebounce);
                _hasPendingState = false;
                AgentActivityState cur = _previewActive ? _previewState : _displayedState;
                if (cur == AgentActivityState::Idle) _previewState = AgentActivityState::Thinking;
                else if (cur == AgentActivityState::Thinking) _previewState = AgentActivityState::Working;
                else if (cur == AgentActivityState::Working) _previewState = AgentActivityState::WaitingPermission;
                else _previewState = AgentActivityState::Idle;

                _previewActive = true;
                SetTimer(_hwnd, kTimerPreviewReset, 5000, nullptr);
                CommitAvatarState(_previewState, true);
                return 0;
            }
            return 0;
        }

        case WM_LBUTTONDOWN:
            if (!_config->LockPosition) {
                _dragging = true;
                GetCursorPos(&_dragStartScreen);
                RECT rc = {};
                GetWindowRect(_hwnd, &rc);
                _dragStartWin = { rc.left, rc.top };
                SetCapture(_hwnd);
            }
            return 0;

        case WM_LBUTTONUP:
            if (_dragging) {
                _dragging = false;
                ReleaseCapture();
                RECT rc = {};
                GetWindowRect(_hwnd, &rc);
                if (rc.left != _dragStartWin.x || rc.top != _dragStartWin.y) {
                    _config->WindowLeft = (double)rc.left;
                    _config->WindowTop = (double)rc.top;
                    if (_cb.onConfigChanged) _cb.onConfigChanged();
                }
            }
            return 0;

        case WM_RBUTTONUP: {
            POINT pt = {};
            GetCursorPos(&pt);
            ShowContextMenu(pt);
            return 0;
        }

        case WM_MOUSEWHEEL:
            if ((GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) != 0) {
                int delta = GET_WHEEL_DELTA_WPARAM(wp);
                SetWidgetScale(_config->WidgetScale + (delta > 0 ? 0.10 : -0.10));
                return 0;
            }
            break;

        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                POINT pt = {};
                GetCursorPos(&pt);
                ScreenToClient(_hwnd, &pt);
                SetCursor(LoadCursorW(nullptr, pt.y < _barY ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
    }
    return DefWindowProcW(_hwnd, msg, wp, lp);
}

} // namespace gcm

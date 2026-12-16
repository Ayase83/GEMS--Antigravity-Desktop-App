#include "context_menu.h"
#include "resource.h"
#include <objidl.h>
#include <gdiplus.h>
#include <windowsx.h>
#include <cmath>
#include <vector>

using namespace Gdiplus;

// =============================================================================
// context_menu.cpp — GDI+ rendering and interaction for the dark context menu
// =============================================================================

namespace gcm {

static const wchar_t* kDarkMenuClassName = L"GemsDarkPopupMenuWnd";

namespace {

// Clickable region inside the custom popup menu
struct HitZone {
    RECT rc;
    PopupMenuCommand cmd;
    std::wstring label;
    bool isScalePill = false;
    bool isActivePill = false;
    bool isToggle = false;
    bool toggleValue = false;
    bool isAccent = false;
    bool isDanger = false;
};

// Ephemeral state allocated only while the popup menu is open
struct MenuState {
    HINSTANCE hInst = nullptr;
    HWND hwnd = nullptr;
    const AppConfig* cfg = nullptr;
    const UsageSnapshot* snap = nullptr;
    AgentActivityState state = AgentActivityState::Idle;

    double dpiScale = 1.0;
    int winW = 278;
    int winH = 382;
    int hoveredIdx = -1;
    bool closed = false;
    PopupMenuCommand chosen = PopupMenuCommand::None;
    std::vector<HitZone> zones;

    HDC memDc = nullptr;
    HBITMAP dib = nullptr;
    HBITMAP oldBmp = nullptr;
    void* bits = nullptr;
};

// Appends a rounded rectangle to a GDI+ GraphicsPath.
void AddRoundRect(GraphicsPath& p, REAL x, REAL y, REAL w, REAL h, REAL r) {
    REAL d = r * 2.0f;
    if (d > w) d = w;
    if (d > h) d = h;
    p.AddArc(x, y, d, d, 180.0f, 90.0f);
    p.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    p.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    p.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    p.CloseFigure();
}

// Computes the layout of all pills, action rows, and toggle switches.
void BuildMenuLayout(MenuState& ms) {
    ms.zones.clear();
    double s = ms.dpiScale;
    auto S = [s](double v) -> int { return (int)std::lround(v * s); };

    ms.winW = S(276);
    int padX = S(10);
    int innerW = ms.winW - padX * 2;
    int y = S(68); // Space reserved at top for the live summary header card

    // 1. Inline 5-pill widget scale selector (75% .. 200%)
    {
        struct ScaleOpt { const wchar_t* txt; double val; PopupMenuCommand cmd; };
        const ScaleOpt opts[5] = {
            { L"75%",  0.75, PopupMenuCommand::Scale75 },
            { L"100%", 1.00, PopupMenuCommand::Scale100 },
            { L"125%", 1.25, PopupMenuCommand::Scale125 },
            { L"150%", 1.50, PopupMenuCommand::Scale150 },
            { L"200%", 2.00, PopupMenuCommand::Scale200 }
        };
        int labelW = S(46);
        int gap = S(4);
        int pillW = (innerW - labelW - gap * 4) / 5;
        int pillH = S(24);
        int px = padX + labelW;
        for (int i = 0; i < 5; i++) {
            HitZone hz;
            hz.rc = { px, y, px + pillW, y + pillH };
            hz.cmd = opts[i].cmd;
            hz.label = opts[i].txt;
            hz.isScalePill = true;
            hz.isActivePill = (std::fabs(ms.cfg->WidgetScale - opts[i].val) < 0.03);
            ms.zones.push_back(hz);
            px += pillW + gap;
        }
        y += pillH + S(10);
    }

    auto addRow = [&](const wchar_t* label, PopupMenuCommand cmd, bool isToggle, bool toggleVal, bool accent, bool danger) {
        int rowH = S(28);
        HitZone hz;
        hz.rc = { padX, y, padX + innerW, y + rowH };
        hz.cmd = cmd;
        hz.label = label;
        hz.isToggle = isToggle;
        hz.toggleValue = toggleVal;
        hz.isAccent = accent;
        hz.isDanger = danger;
        ms.zones.push_back(hz);
        y += rowH + S(2);
    };

    // 2. Synchronization & counter actions
    addRow(L"Synchroniser soldes & délais...", PopupMenuCommand::QuickResync, false, false, true, false);
    addRow(L"Actualiser la lecture maintenant", PopupMenuCommand::SyncNow, false, false, false, false);
    addRow(L"Remettre les compteurs à zéro", PopupMenuCommand::ResetNow, false, false, false, false);
    addRow(L"Restaurer l'historique complet", PopupMenuCommand::RestoreHistory, false, false, false, false);

    y += S(7); // Visual separator

    // 3. Behavior toggle switches
    addRow(L"Toujours au premier plan", PopupMenuCommand::ToggleTopmost, true, ms.cfg->AlwaysOnTop, false, false);
    addRow(L"Verrouiller la position", PopupMenuCommand::ToggleLockPos, true, ms.cfg->LockPosition, false, false);
    addRow(L"Ouvrir / fermer avec Antigravity", PopupMenuCommand::ToggleSyncAgy, true, ms.cfg->SyncWithAntigravity, false, false);

    wchar_t scrLabel[96];
    swprintf(scrLabel, 96, L"Éteindre l'écran (%d min inactif)", ms.cfg->ScreenOffIdleMinutes);
    addRow(scrLabel, PopupMenuCommand::ToggleScreenOff, true, ms.cfg->TurnOffScreenOnIdle, false, false);

    y += S(7); // Visual separator

    // 4. Footer actions
    addRow(L"Paramètres avancés...", PopupMenuCommand::OpenSettings, false, false, false, false);
    addRow(L"Masquer pour cette session", PopupMenuCommand::HideSession, false, false, false, false);
    addRow(L"Quitter Gems", PopupMenuCommand::QuitApp, false, false, false, true);

    ms.winH = y + S(10);
}

// Renders the entire dark-glass menu into its 32-bit DIB and presents it via UpdateLayeredWindow.
void RenderMenu(MenuState& ms) {
    if (!ms.hwnd || !ms.memDc || !ms.bits) return;
    std::memset(ms.bits, 0, (size_t)ms.winW * (size_t)ms.winH * 4);

    Bitmap surface(ms.winW, ms.winH, ms.winW * 4, PixelFormat32bppPARGB, (BYTE*)ms.bits);
    Graphics g(&surface);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);

    REAL sf = (REAL)ms.dpiScale;

    // 1. Dark-glass rounded background card + subtle double border
    {
        GraphicsPath outerP;
        AddRoundRect(outerP, 0.5f, 0.5f, (REAL)ms.winW - 1.0f, (REAL)ms.winH - 1.0f, 12.0f * sf);
        Pen darkHalo(Color(160, 0, 0, 0), 1.0f);
        g.DrawPath(&darkHalo, &outerP);

        GraphicsPath cardP;
        AddRoundRect(cardP, 1.5f, 1.5f, (REAL)ms.winW - 3.0f, (REAL)ms.winH - 3.0f, 11.0f * sf);
        SolidBrush bg(Color(247, 15, 21, 34));
        g.FillPath(&bg, &cardP);

        Pen glassBorder(Color(95, 148, 163, 184), 1.0f);
        g.DrawPath(&glassBorder, &cardP);
    }

    FontFamily ff(L"Segoe UI");
    Font fTitle(&ff, 13.0f * sf, FontStyleBold, UnitPixel);
    Font fSub(&ff, 10.5f * sf, FontStyleRegular, UnitPixel);
    Font fBadge(&ff, 10.0f * sf, FontStyleBold, UnitPixel);
    Font fItem(&ff, 12.0f * sf, FontStyleRegular, UnitPixel);
    Font fItemBold(&ff, 12.0f * sf, FontStyleBold, UnitPixel);
    Font fPill(&ff, 10.5f * sf, FontStyleBold, UnitPixel);

    // 2. Live summary header card (Gems icon + activity badge + 5h/weekly recap)
    {
        REAL hx = 8.0f * sf, hy = 8.0f * sf, hw = (REAL)ms.winW - 16.0f * sf, hh = 52.0f * sf;
        GraphicsPath hp;
        AddRoundRect(hp, hx, hy, hw, hh, 8.0f * sf);
        LinearGradientBrush hBg(RectF(hx, hy, hw, hh),
            Color(165, 30, 41, 59), Color(120, 15, 23, 42), 0.0f);
        g.FillPath(&hBg, &hp);
        Pen hPen(Color(55, 125, 211, 252), 1.0f);
        g.DrawPath(&hPen, &hp);

        // Mini Gems robot head icon
        int iconSz = (int)std::lround(22.0 * sf);
        HICON hIco = (HICON)LoadImageW(ms.hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, iconSz, iconSz, LR_DEFAULTCOLOR);
        if (hIco) {
            Bitmap icoBmp(hIco);
            g.DrawImage(&icoBmp, RectF(hx + 9.0f * sf, hy + 7.0f * sf, (REAL)iconSz, (REAL)iconSz));
            DestroyIcon(hIco);
        }

        SolidBrush white(Color(255, 255, 255, 255));
        g.DrawString(L"Gems", -1, &fTitle, PointF(hx + 36.0f * sf, hy + 6.0f * sf), &white);

        // Live activity status pill on the top right
        const wchar_t* stTxt = L"Repos";
        Color stBg(55, 148, 163, 184), stFg(255, 203, 213, 225);
        if (ms.state == AgentActivityState::Working) {
            stTxt = L"Au travail";
            stBg = Color(65, 56, 189, 248); stFg = Color(255, 125, 211, 252);
        } else if (ms.state == AgentActivityState::Thinking) {
            stTxt = L"Réflexion";
            stBg = Color(65, 167, 139, 250); stFg = Color(255, 216, 180, 254);
        } else if (ms.state == AgentActivityState::WaitingPermission) {
            stTxt = L"Autorisation !";
            stBg = Color(85, 251, 146, 60); stFg = Color(255, 253, 186, 116);
        }

        StringFormat sfCenter;
        sfCenter.SetAlignment(StringAlignmentCenter);
        sfCenter.SetLineAlignment(StringAlignmentCenter);
        RectF badgeMeasure;
        g.MeasureString(stTxt, -1, &fBadge, PointF(0, 0), &badgeMeasure);
        REAL bw = badgeMeasure.Width + 12.0f * sf;
        REAL bh = 18.0f * sf;
        REAL bx = hx + hw - bw - 8.0f * sf;
        REAL by = hy + 7.0f * sf;
        GraphicsPath bp;
        AddRoundRect(bp, bx, by, bw, bh, 9.0f * sf);
        SolidBrush bFill(stBg);
        g.FillPath(&bFill, &bp);
        SolidBrush bText(stFg);
        g.DrawString(stTxt, -1, &fBadge, RectF(bx, by, bw, bh), &sfCenter, &bText);

        // Live credits & weekly % summary line
        wchar_t recap[160];
        swprintf(recap, 160, L"5h : %ls%ls (%.0f%%)  •  Hebdo : %.0f%%",
            ms.snap->PrimaryValueText.c_str(), ms.snap->BudgetText.c_str(),
            ms.snap->ProgressPercent, ms.snap->WeeklyPercent);
        SolidBrush subBrush(Color(255, 186, 230, 253));
        g.DrawString(recap, -1, &fSub, PointF(hx + 9.0f * sf, hy + 31.0f * sf), &subBrush);
    }

    // "Taille" label to the left of the 5 scale pills
    {
        SolidBrush muted(Color(255, 148, 163, 184));
        g.DrawString(L"Taille", -1, &fPill, PointF(12.0f * sf, 73.0f * sf), &muted);
    }

    // 3. Subtle horizontal section dividers
    Pen sepPen(Color(38, 255, 255, 255), 1.0f);
    for (size_t i = 1; i < ms.zones.size(); i++) {
        if (!ms.zones[i].isScalePill && !ms.zones[i - 1].isScalePill) {
            int gap = ms.zones[i].rc.top - ms.zones[i - 1].rc.bottom;
            if (gap >= (int)std::lround(6.0 * sf)) {
                REAL sy = (ms.zones[i - 1].rc.bottom + ms.zones[i].rc.top) * 0.5f;
                g.DrawLine(&sepPen, 14.0f * sf, sy, (REAL)ms.winW - 14.0f * sf, sy);
            }
        }
    }

    // 4. Interactive zones (scale pills, action items, and ON/OFF toggle switches)
    StringFormat sfMidLeft;
    sfMidLeft.SetAlignment(StringAlignmentNear);
    sfMidLeft.SetLineAlignment(StringAlignmentCenter);
    sfMidLeft.SetFormatFlags(StringFormatFlagsNoWrap);

    StringFormat sfCenter;
    sfCenter.SetAlignment(StringAlignmentCenter);
    sfCenter.SetLineAlignment(StringAlignmentCenter);

    for (size_t i = 0; i < ms.zones.size(); i++) {
        const HitZone& hz = ms.zones[i];
        bool hov = ((int)i == ms.hoveredIdx);
        REAL rx = (REAL)hz.rc.left;
        REAL ry = (REAL)hz.rc.top;
        REAL rw = (REAL)(hz.rc.right - hz.rc.left);
        REAL rh = (REAL)(hz.rc.bottom - hz.rc.top);

        if (hz.isScalePill) {
            GraphicsPath pp;
            AddRoundRect(pp, rx, ry, rw, rh, 6.0f * sf);
            if (hz.isActivePill) {
                SolidBrush actBg(Color(230, 14, 165, 233));
                g.FillPath(&actBg, &pp);
            } else if (hov) {
                SolidBrush hovBg(Color(75, 56, 189, 248));
                g.FillPath(&hovBg, &pp);
            } else {
                SolidBrush idleBg(Color(35, 255, 255, 255));
                g.FillPath(&idleBg, &pp);
            }
            SolidBrush txtB(hz.isActivePill ? Color(255, 255, 255, 255) : Color(255, 203, 213, 225));
            g.DrawString(hz.label.c_str(), -1, &fPill, RectF(rx, ry, rw, rh), &sfCenter, &txtB);
            continue;
        }

        // Row hover / accent highlight
        if (hov) {
            GraphicsPath rp;
            AddRoundRect(rp, rx, ry, rw, rh, 6.5f * sf);
            Color hovColor = hz.isDanger
                ? Color(70, 239, 68, 68)
                : (hz.isAccent ? Color(70, 14, 165, 233) : Color(42, 255, 255, 255));
            SolidBrush hb(hovColor);
            g.FillPath(&hb, &rp);
        } else if (hz.isAccent) {
            GraphicsPath rp;
            AddRoundRect(rp, rx, ry, rw, rh, 6.5f * sf);
            SolidBrush ab(Color(26, 56, 189, 248));
            g.FillPath(&ab, &rp);
        }

        Color textColor(255, 226, 232, 240);
        if (hz.isDanger) textColor = hov ? Color(255, 254, 202, 202) : Color(255, 248, 113, 113);
        else if (hz.isAccent) textColor = Color(255, 125, 211, 252);
        else if (hov) textColor = Color(255, 255, 255, 255);

        SolidBrush tb(textColor);
        g.DrawString(hz.label.c_str(), -1, hz.isAccent ? &fItemBold : &fItem,
            RectF(rx + 10.0f * sf, ry, rw - (hz.isToggle ? 52.0f * sf : 16.0f * sf), rh), &sfMidLeft, &tb);

        // Modern pill toggle switch (ON = sky blue, OFF = slate)
        if (hz.isToggle) {
            REAL swW = 32.0f * sf;
            REAL swH = 16.0f * sf;
            REAL swX = rx + rw - swW - 8.0f * sf;
            REAL swY = ry + (rh - swH) * 0.5f;

            GraphicsPath sp;
            AddRoundRect(sp, swX, swY, swW, swH, swH * 0.5f);
            SolidBrush swBg(hz.toggleValue ? Color(235, 14, 165, 233) : Color(80, 100, 116, 139));
            g.FillPath(&swBg, &sp);

            REAL knobD = swH - 4.0f * sf;
            REAL knobX = hz.toggleValue ? (swX + swW - knobD - 2.0f * sf) : (swX + 2.0f * sf);
            REAL knobY = swY + 2.0f * sf;
            SolidBrush knobB(Color(255, 255, 255, 255));
            g.FillEllipse(&knobB, knobX, knobY, knobD, knobD);
        }
    }

    // 5. Present DIB via UpdateLayeredWindow
    HDC screenDc = GetDC(nullptr);
    POINT ptSrc = { 0, 0 };
    SIZE sz = { ms.winW, ms.winH };
    BLENDFUNCTION bf = {};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(ms.hwnd, screenDc, nullptr, &sz, ms.memDc, &ptSrc, 0, &bf, ULW_ALPHA);
    ReleaseDC(nullptr, screenDc);
}

int HitTestZones(const MenuState& ms, int x, int y) {
    POINT pt = { x, y };
    for (size_t i = 0; i < ms.zones.size(); i++) {
        if (PtInRect(&ms.zones[i].rc, pt)) return (int)i;
    }
    return -1;
}

LRESULT CALLBACK DarkMenuWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    MenuState* ms = nullptr;
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        ms = (MenuState*)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)ms);
        ms->hwnd = hwnd;
    } else {
        ms = (MenuState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    }
    if (!ms) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            int idx = HitTestZones(*ms, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (idx != ms->hoveredIdx) {
                ms->hoveredIdx = idx;
                RenderMenu(*ms);
            }
            SetCursor(LoadCursorW(nullptr, idx >= 0 ? IDC_HAND : IDC_ARROW));
            return 0;
        }
        case WM_MOUSELEAVE:
            if (ms->hoveredIdx != -1) {
                ms->hoveredIdx = -1;
                RenderMenu(*ms);
            }
            return 0;

        case WM_LBUTTONUP:
        case WM_RBUTTONUP: {
            int idx = HitTestZones(*ms, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (idx >= 0) {
                ms->chosen = ms->zones[(size_t)idx].cmd;
                ms->closed = true;
            } else {
                RECT rc = { 0, 0, ms->winW, ms->winH };
                POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                if (!PtInRect(&rc, pt)) ms->closed = true;
            }
            return 0;
        }

        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                ms->closed = true;
                return 0;
            }
            break;

        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                ms->closed = true;
                return 0;
            }
            break;

        case WM_KILLFOCUS:
            ms->closed = true;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

PopupMenuCommand DarkContextMenu::ShowModal(
    HINSTANCE hInst,
    HWND ownerHwnd,
    POINT anchorScreenPt,
    const AppConfig& config,
    const UsageSnapshot& snapshot,
    AgentActivityState displayedState) {

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DarkMenuWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kDarkMenuClassName;
    RegisterClassExW(&wc);

    MenuState ms;
    ms.hInst = hInst;
    ms.cfg = &config;
    ms.snap = &snapshot;
    ms.state = displayedState;

    // Scale menu cleanly to the system DPI for crisp typography
    HDC sdc = GetDC(nullptr);
    int dpi = GetDeviceCaps(sdc, LOGPIXELSX);
    ReleaseDC(nullptr, sdc);
    ms.dpiScale = (dpi > 0) ? (dpi / 96.0) : 1.0;

    BuildMenuLayout(ms);

    // Clamp popup position inside the work area of the monitor containing the cursor
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    HMONITOR hMon = MonitorFromPoint(anchorScreenPt, MONITOR_DEFAULTTONEAREST);
    RECT work = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        work = mi.rcWork;
    }

    int posX = anchorScreenPt.x;
    int posY = anchorScreenPt.y;
    if (posX + ms.winW > work.right - 6) posX = anchorScreenPt.x - ms.winW;
    if (posY + ms.winH > work.bottom - 6) posY = anchorScreenPt.y - ms.winH;
    posX = std::max((int)work.left + 6, std::min((int)work.right - ms.winW - 6, posX));
    posY = std::max((int)work.top + 6, std::min((int)work.bottom - ms.winH - 6, posY));

    // Allocate DIB surface only for the lifetime of the popup
    HDC screenDc = GetDC(nullptr);
    ms.memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = ms.winW;
    bmi.bmiHeader.biHeight = -ms.winH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    ms.dib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &ms.bits, nullptr, 0);
    ms.oldBmp = (HBITMAP)SelectObject(ms.memDc, ms.dib);
    ReleaseDC(nullptr, screenDc);

    HWND hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kDarkMenuClassName,
        L"GemsMenu",
        WS_POPUP,
        posX, posY, ms.winW, ms.winH,
        ownerHwnd, nullptr, hInst, &ms);

    if (hwnd) {
        RenderMenu(ms);
        ShowWindow(hwnd, SW_SHOW);
        SetForegroundWindow(hwnd);
        SetFocus(hwnd);

        // Lightweight local modal message loop until click or focus loss
        MSG msg = {};
        while (!ms.closed && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_QUIT) {
                PostQuitMessage((int)msg.wParam);
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        DestroyWindow(hwnd);
    }

    // Immediately release all GDI resources once closed
    if (ms.memDc) {
        if (ms.oldBmp) SelectObject(ms.memDc, ms.oldBmp);
        if (ms.dib) DeleteObject(ms.dib);
        DeleteDC(ms.memDc);
    }
    return ms.chosen;
}

} // namespace gcm

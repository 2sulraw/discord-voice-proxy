// SPDX-License-Identifier: GPL-3.0-or-later
// Obsidian UI — Lightweight, dependency-free Win32 Dark & Amber-Orange component library.
//
// Features:
//   - Zero external dependencies (Win32 GDI + ComCtl32; optional dwmapi/uxtheme via LoadLibrary)
//   - Double-buffered painting, dark title bar, dark scrollbars
//   - Reusable components: Cards, Headers, Status Dots, Primary/Secondary/Subtle/Tab Buttons,
//     Segmented Options, Pill Toggles, Switch Rows, Dark Inputs, and Log/Text Viewers.
//
// Quick usage:
//   obsidian::Context ui;
//   ui.Init(hwnd);                          // in WM_CREATE
//   ui.CreateCardHeader(...);               // paint in WM_PAINT via DoubleBuffer
//   ui.CreateButton(hwnd, id, ...);         // owner-drawn hover-aware buttons
//   if (ui.HandleDrawItem(lParam)) ...      // in WM_DRAWITEM
//   if (HBRUSH br = ui.HandleCtlColor(...)) // in WM_CTLCOLOREDIT / WM_CTLCOLORSTATIC
//   ui.Shutdown();                          // in WM_DESTROY

#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstring>
#include <string>
#include <vector>

namespace obsidian {

struct Palette {
    COLORREF bg         = RGB(13, 13, 16);
    COLORREF card       = RGB(22, 22, 27);
    COLORREF cardBorder = RGB(40, 40, 49);
    COLORREF divider    = RGB(34, 34, 42);
    COLORREF inputBg    = RGB(15, 15, 19);
    COLORREF inputBdr   = RGB(52, 52, 64);
    COLORREF btnSec     = RGB(34, 34, 42);
    COLORREF btnSecHov  = RGB(46, 46, 56);
    COLORREF rowHover   = RGB(30, 30, 37);
    COLORREF accent     = RGB(255, 122, 24);
    COLORREF accentHov  = RGB(255, 145, 58);
    COLORREF accentDim  = RGB(64, 34, 14);
    COLORREF text       = RGB(242, 242, 246);
    COLORREF logText    = RGB(212, 212, 222);
    COLORREF muted      = RGB(145, 145, 158);
    COLORREF darkText   = RGB(15, 15, 18);
    COLORREF green      = RGB(34, 197, 94);
    COLORREF amber      = RGB(245, 158, 11);
    COLORREF red        = RGB(239, 68, 68);
    COLORREF grayDot    = RGB(82, 82, 94);
};

enum class ControlKind {
    PrimaryButton,
    SecondaryButton,
    SubtleButton,
    TabButton,
    PillToggle,
    SegmentedOption,
    SwitchRow,
    DarkInput,
    DarkTextBox
};

struct ControlMeta {
    HWND        hwnd = NULL;
    ControlKind kind = ControlKind::SecondaryButton;
    bool        checked = false;
    bool        isHeaderBg = false; // true if placed on window bg instead of card bg
    std::string subtitle;
    std::string activeText;
    std::string inactiveText;
};

// ---------------- Low-level GDI & OS helpers ----------------

inline void EnableDarkTitleBar(HWND hwnd) {
    HMODULE dwm = LoadLibraryA("dwmapi.dll");
    if (!dwm) return;
    typedef HRESULT (WINAPI* PFN_DwmSet)(HWND, DWORD, LPCVOID, DWORD);
    PFN_DwmSet fn = (PFN_DwmSet)GetProcAddress(dwm, "DwmSetWindowAttribute");
    if (fn) {
        BOOL dark = TRUE;
        fn(hwnd, 20, &dark, sizeof(dark)); // DWMWA_USE_IMMERSIVE_DARK_MODE
    }
    FreeLibrary(dwm);
}

inline void EnableDarkScrollbar(HWND ctrl) {
    HMODULE ux = LoadLibraryA("uxtheme.dll");
    if (!ux) return;
    typedef HRESULT (WINAPI* PFN_SetTheme)(HWND, LPCWSTR, LPCWSTR);
    PFN_SetTheme fn = (PFN_SetTheme)GetProcAddress(ux, "SetWindowTheme");
    if (fn) fn(ctrl, L"DarkMode_Explorer", NULL);
    FreeLibrary(ux);
}

inline void FillRoundRect(HDC dc, RECT r, int rad, COLORREF fill, COLORREF border) {
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ oldBr = SelectObject(dc, br);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, rad, rad);
    SelectObject(dc, oldBr);
    SelectObject(dc, oldPen);
    DeleteObject(br);
    DeleteObject(pen);
}

inline void DrawDot(HDC dc, int cx, int cy, int rad, COLORREF col) {
    HBRUSH br = CreateSolidBrush(col);
    HPEN pen = CreatePen(PS_SOLID, 1, col);
    HGDIOBJ oldBr = SelectObject(dc, br);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    Ellipse(dc, cx - rad, cy - rad, cx + rad, cy + rad);
    SelectObject(dc, oldBr);
    SelectObject(dc, oldPen);
    DeleteObject(br);
    DeleteObject(pen);
}

inline void DrawTextClip(HDC dc, const char* txt, RECT r, COLORREF col, HFONT font, UINT fmt) {
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, col);
    HGDIOBJ old = SelectObject(dc, font);
    DrawTextA(dc, txt, -1, &r, fmt | DT_NOPREFIX);
    SelectObject(dc, old);
}

inline void DrawDivider(HDC dc, int x1, int x2, int y, COLORREF col) {
    HPEN pen = CreatePen(PS_SOLID, 1, col);
    HGDIOBJ old = SelectObject(dc, pen);
    MoveToEx(dc, x1, y, NULL);
    LineTo(dc, x2, y);
    SelectObject(dc, old);
    DeleteObject(pen);
}

// ---------------- UI Context ----------------

class Context {
public:
    Palette pal;
    HFONT fontTitle = NULL;
    HFONT fontBold  = NULL;
    HFONT fontNorm  = NULL;
    HFONT fontSmall = NULL;
    HFONT fontMono  = NULL;
    HBRUSH brBg     = NULL;
    HBRUSH brCard   = NULL;
    HBRUSH brInput  = NULL;

    void Init(HWND rootHwnd, bool darkTitleBar = true) {
        m_root = rootHwnd;
        if (darkTitleBar) EnableDarkTitleBar(rootHwnd);

        fontTitle = CreateFontA(-18, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
        fontBold  = CreateFontA(-13, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
        fontNorm  = CreateFontA(-13, 0, 0, 0, FW_NORMAL,   0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
        fontSmall = CreateFontA(-11, 0, 0, 0, FW_NORMAL,   0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
        fontMono  = CreateFontA(-12, 0, 0, 0, FW_NORMAL,   0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Consolas");

        brBg    = CreateSolidBrush(pal.bg);
        brCard  = CreateSolidBrush(pal.card);
        brInput = CreateSolidBrush(pal.inputBg);
    }

    void Shutdown() {
        if (fontTitle) { DeleteObject(fontTitle); fontTitle = NULL; }
        if (fontBold)  { DeleteObject(fontBold);  fontBold  = NULL; }
        if (fontNorm)  { DeleteObject(fontNorm);  fontNorm  = NULL; }
        if (fontSmall) { DeleteObject(fontSmall); fontSmall = NULL; }
        if (fontMono)  { DeleteObject(fontMono);  fontMono  = NULL; }
        if (brBg)      { DeleteObject(brBg);      brBg      = NULL; }
        if (brCard)    { DeleteObject(brCard);    brCard    = NULL; }
        if (brInput)   { DeleteObject(brInput);   brInput   = NULL; }
        m_controls.clear();
    }

    // ---- Control creation ----

    HWND CreateButton(HWND parent, int id, const char* text, int x, int y, int w, int h,
                      ControlKind kind = ControlKind::SecondaryButton, bool onWindowBg = false) {
        HWND c = CreateWindowExA(0, "BUTTON", text, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                 x, y, w, h, parent, (HMENU)(INT_PTR)id, GetModuleHandleA(0), 0);
        HookButton(c);
        ControlMeta m;
        m.hwnd = c;
        m.kind = kind;
        m.isHeaderBg = onWindowBg;
        m_controls.push_back(m);
        return c;
    }

    HWND CreateTab(HWND parent, int id, const char* text, int x, int y, int w, int h, bool active = false) {
        HWND c = CreateButton(parent, id, text, x, y, w, h, ControlKind::TabButton, true);
        SetChecked(c, active);
        return c;
    }

    HWND CreatePillToggle(HWND parent, int id, int x, int y, int w, int h,
                          const char* onTxt = "ON", const char* offTxt = "OFF", bool initial = true) {
        HWND c = CreateButton(parent, id, initial ? onTxt : offTxt, x, y, w, h, ControlKind::PillToggle, false);
        if (ControlMeta* m = FindMeta(c)) {
            m->checked = initial;
            m->activeText = onTxt ? onTxt : "ON";
            m->inactiveText = offTxt ? offTxt : "OFF";
        }
        return c;
    }

    HWND CreateSegmentedOption(HWND parent, int id, const char* text, int x, int y, int w, int h, bool selected = false) {
        HWND c = CreateButton(parent, id, text, x, y, w, h, ControlKind::SegmentedOption, false);
        SetChecked(c, selected);
        return c;
    }

    HWND CreateSwitchRow(HWND parent, int id, const char* title, const char* subtitle,
                         int x, int y, int w, int h, bool initial = false) {
        HWND c = CreateButton(parent, id, title, x, y, w, h, ControlKind::SwitchRow, false);
        if (ControlMeta* m = FindMeta(c)) {
            m->checked = initial;
            m->subtitle = subtitle ? subtitle : "";
        }
        return c;
    }

    HWND CreateInput(HWND parent, int id, int x, int y, int w, int h, DWORD extraStyle = 0) {
        HWND c = CreateWindowExA(0, "EDIT", "", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | extraStyle,
                                 x, y, w, h, parent, (HMENU)(INT_PTR)id, GetModuleHandleA(0), 0);
        SendMessageA(c, WM_SETFONT, (WPARAM)fontNorm, TRUE);
        SendMessageA(c, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(4, 4));
        HookEdit(c);
        ControlMeta m;
        m.hwnd = c;
        m.kind = ControlKind::DarkInput;
        m_controls.push_back(m);
        return c;
    }

    HWND CreateTextBox(HWND parent, int id, int x, int y, int w, int h,
                       bool monospace = true, const char* initialText = "") {
        HWND c = CreateWindowExA(0, "EDIT", initialText,
                                 WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
                                 x, y, w, h, parent, (HMENU)(INT_PTR)id, GetModuleHandleA(0), 0);
        SendMessageA(c, WM_SETFONT, (WPARAM)(monospace ? fontMono : fontNorm), TRUE);
        SendMessageA(c, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(8, 8));
        EnableDarkScrollbar(c);
        ControlMeta m;
        m.hwnd = c;
        m.kind = ControlKind::DarkTextBox;
        m_controls.push_back(m);
        return c;
    }

    // ---- State helpers ----

    void SetChecked(HWND c, bool on) {
        if (ControlMeta* m = FindMeta(c)) {
            if (m->checked != on) {
                m->checked = on;
                InvalidateRect(c, NULL, FALSE);
            }
        }
    }

    bool IsChecked(HWND c) const {
        const ControlMeta* m = FindMeta(c);
        return m ? m->checked : false;
    }

    // ---- Painting helpers (call inside double-buffered WM_PAINT) ----

    void DrawHeader(HDC dc, int width, const char* title, const char* subtitle) const {
        RECT bar = { 18, 16, 22, 40 };
        FillRoundRect(dc, bar, 2, pal.accent, pal.accent);
        RECT rT = { 30, 12, width - 20, 34 };
        DrawTextClip(dc, title, rT, pal.text, fontTitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        if (subtitle && subtitle[0]) {
            RECT rS = { 30, 33, width - 20, 48 };
            DrawTextClip(dc, subtitle, rS, pal.muted, fontSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        }
    }

    void DrawCard(HDC dc, RECT rect, const char* headerTitle = NULL) const {
        FillRoundRect(dc, rect, 10, pal.card, pal.cardBorder);
        if (headerTitle && headerTitle[0]) {
            RECT rH = { rect.left + 16, rect.top + 10, rect.right - 16, rect.top + 30 };
            DrawTextClip(dc, headerTitle, rH, pal.accent, fontBold, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        }
    }

    void DrawStatusItem(HDC dc, int x, int y, int w, COLORREF dotColor, const char* text) const {
        DrawDot(dc, x + 4, y + 10, 4, dotColor);
        RECT r = { x + 14, y, x + w, y + 20 };
        DrawTextClip(dc, text, r, pal.text, fontNorm, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }

    void DrawInputFrame(HDC dc, HWND parent, HWND editCtrl) const {
        if (!editCtrl || !IsWindowVisible(editCtrl)) return;
        RECT rc; GetWindowRect(editCtrl, &rc);
        MapWindowPoints(HWND_DESKTOP, parent, (LPPOINT)&rc, 2);
        InflateRect(&rc, 5, 3);
        bool focused = (GetFocus() == editCtrl);
        FillRoundRect(dc, rc, 6, pal.inputBg, focused ? pal.accent : pal.inputBdr);
    }

    void DrawBoxFrame(HDC dc, RECT boxRect) const {
        FillRoundRect(dc, boxRect, 6, pal.inputBg, pal.inputBdr);
    }

    // ---- Message handlers ----

    bool HandleDrawItem(const DRAWITEMSTRUCT* dis) const {
        const ControlMeta* m = FindMeta(dis->hwndItem);
        if (!m) return false;

        HDC dc = dis->hDC;
        RECT r = dis->rcItem;
        bool hov = (GetPropA(dis->hwndItem, "OBS_HOV") != NULL);
        bool disab = (dis->itemState & ODS_DISABLED) != 0;

        FillRect(dc, &r, m->isHeaderBg ? brBg : brCard);

        char cap[64] = "";
        GetWindowTextA(dis->hwndItem, cap, sizeof(cap));

        switch (m->kind) {
        case ControlKind::TabButton: {
            COLORREF fill = m->checked ? pal.accent : (hov ? pal.btnSecHov : pal.card);
            COLORREF bdr  = m->checked ? pal.accent : pal.cardBorder;
            COLORREF txt  = m->checked ? pal.darkText : (hov ? pal.text : pal.muted);
            FillRoundRect(dc, r, 8, fill, bdr);
            DrawTextClip(dc, cap, r, txt, m->checked ? fontBold : fontNorm, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            return true;
        }
        case ControlKind::PrimaryButton: {
            COLORREF fill = disab ? pal.btnSec : (hov ? pal.accentHov : pal.accent);
            COLORREF txt  = disab ? pal.muted  : pal.darkText;
            FillRoundRect(dc, r, 8, fill, fill);
            DrawTextClip(dc, cap, r, txt, fontBold, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            return true;
        }
        case ControlKind::SecondaryButton: {
            COLORREF fill = disab ? pal.inputBg : (hov ? pal.btnSecHov : pal.btnSec);
            COLORREF bdr  = (!disab && hov) ? pal.accent : pal.cardBorder;
            FillRoundRect(dc, r, 8, fill, bdr);
            DrawTextClip(dc, cap, r, disab ? pal.muted : pal.text, fontNorm, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            return true;
        }
        case ControlKind::SubtleButton: {
            COLORREF fill = hov ? pal.btnSecHov : pal.btnSec;
            FillRoundRect(dc, r, 7, fill, pal.cardBorder);
            DrawTextClip(dc, cap, r, hov ? pal.text : pal.muted, fontSmall, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            return true;
        }
        case ControlKind::PillToggle: {
            COLORREF fill = m->checked ? pal.accentDim : pal.inputBg;
            COLORREF bdr  = m->checked ? pal.accent    : pal.cardBorder;
            FillRoundRect(dc, r, 12, fill, bdr);
            int knobX = m->checked ? (r.right - 12) : (r.left + 12);
            DrawDot(dc, knobX, (r.top + r.bottom) / 2, 7, m->checked ? pal.accent : pal.grayDot);
            RECT tr = r;
            if (m->checked) { tr.right -= 20; tr.left += 6; } else { tr.left += 20; tr.right -= 6; }
            const char* lbl = m->checked ? m->activeText.c_str() : m->inactiveText.c_str();
            DrawTextClip(dc, lbl, tr, m->checked ? pal.accent : pal.muted, fontBold, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            return true;
        }
        case ControlKind::SegmentedOption: {
            COLORREF fill = m->checked ? pal.accentDim : (hov ? pal.btnSec : pal.inputBg);
            COLORREF bdr  = m->checked ? pal.accent    : pal.cardBorder;
            COLORREF txt  = m->checked ? pal.accent    : pal.muted;
            FillRoundRect(dc, r, 7, fill, bdr);
            DrawTextClip(dc, cap, r, txt, m->checked ? fontBold : fontNorm, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            return true;
        }
        case ControlKind::SwitchRow: {
            if (hov) FillRoundRect(dc, r, 6, pal.rowHover, pal.rowHover);
            RECT sw = { r.left + 4, r.top + 6, r.left + 38, r.bottom - 6 };
            FillRoundRect(dc, sw, 14, m->checked ? pal.accentDim : pal.inputBg, m->checked ? pal.accent : pal.inputBdr);
            DrawDot(dc, m->checked ? (sw.right - 9) : (sw.left + 9), (sw.top + sw.bottom) / 2, 5,
                    m->checked ? pal.accent : pal.grayDot);
            RECT tr = { r.left + 46, r.top + 1, r.right - 4, r.top + 16 };
            DrawTextClip(dc, cap, tr, m->checked ? pal.text : pal.muted, fontNorm, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            if (!m->subtitle.empty()) {
                RECT hr = { r.left + 46, r.top + 15, r.right - 4, r.bottom };
                DrawTextClip(dc, m->subtitle.c_str(), hr, pal.muted, fontSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            }
            return true;
        }
        default:
            return false;
        }
    }

    HBRUSH HandleCtlColor(HDC dc, HWND ctrl) const {
        const ControlMeta* m = FindMeta(ctrl);
        if (!m) return NULL;
        if (m->kind == ControlKind::DarkInput) {
            SetTextColor(dc, pal.text);
            SetBkColor(dc, pal.inputBg);
            return brInput;
        }
        if (m->kind == ControlKind::DarkTextBox) {
            SetTextColor(dc, pal.logText);
            SetBkColor(dc, pal.inputBg);
            return brInput;
        }
        return NULL;
    }

    template <typename PaintFn>
    void PaintDoubleBuffered(HWND hwnd, PaintFn fn) const {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT cr; GetClientRect(hwnd, &cr);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, cr.right, cr.bottom);
        HGDIOBJ old = SelectObject(mem, bmp);
        FillRect(mem, &cr, brBg);
        fn(mem, cr);
        BitBlt(dc, 0, 0, cr.right, cr.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
    }

private:
    HWND m_root = NULL;
    std::vector<ControlMeta> m_controls;

    ControlMeta* FindMeta(HWND c) {
        for (size_t i = 0; i < m_controls.size(); i++)
            if (m_controls[i].hwnd == c) return &m_controls[i];
        return NULL;
    }
    const ControlMeta* FindMeta(HWND c) const {
        for (size_t i = 0; i < m_controls.size(); i++)
            if (m_controls[i].hwnd == c) return &m_controls[i];
        return NULL;
    }

    static LRESULT CALLBACK BtnHoverProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        WNDPROC orig = (WNDPROC)GetPropA(hwnd, "OBS_ORIG");
        if (msg == WM_MOUSEMOVE) {
            if (!GetPropA(hwnd, "OBS_HOV")) {
                SetPropA(hwnd, "OBS_HOV", (HANDLE)1);
                TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, NULL, FALSE);
            }
        } else if (msg == WM_MOUSELEAVE) {
            if (GetPropA(hwnd, "OBS_HOV")) {
                RemovePropA(hwnd, "OBS_HOV");
                InvalidateRect(hwnd, NULL, FALSE);
            }
        } else if (msg == WM_ERASEBKGND) {
            return 1;
        } else if (msg == WM_NCDESTROY) {
            RemovePropA(hwnd, "OBS_HOV");
            RemovePropA(hwnd, "OBS_ORIG");
        }
        return orig ? CallWindowProcA(orig, hwnd, msg, wp, lp) : DefWindowProcA(hwnd, msg, wp, lp);
    }

    static LRESULT CALLBACK EditFocusProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        WNDPROC orig = (WNDPROC)GetPropA(hwnd, "OBS_ORIG");
        if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) {
            HWND parent = GetParent(hwnd);
            if (parent) {
                RECT rc; GetWindowRect(hwnd, &rc);
                MapWindowPoints(HWND_DESKTOP, parent, (LPPOINT)&rc, 2);
                InflateRect(&rc, 6, 4);
                InvalidateRect(parent, &rc, FALSE);
            }
        } else if (msg == WM_NCDESTROY) {
            RemovePropA(hwnd, "OBS_ORIG");
        }
        return orig ? CallWindowProcA(orig, hwnd, msg, wp, lp) : DefWindowProcA(hwnd, msg, wp, lp);
    }

    static void HookButton(HWND c) {
        WNDPROC orig = (WNDPROC)SetWindowLongPtrA(c, GWLP_WNDPROC, (LONG_PTR)BtnHoverProc);
        SetPropA(c, "OBS_ORIG", (HANDLE)orig);
    }

    static void HookEdit(HWND c) {
        WNDPROC orig = (WNDPROC)SetWindowLongPtrA(c, GWLP_WNDPROC, (LONG_PTR)EditFocusProc);
        SetPropA(c, "OBS_ORIG", (HANDLE)orig);
    }
};

} // namespace obsidian

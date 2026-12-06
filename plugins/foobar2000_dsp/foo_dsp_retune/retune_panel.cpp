/* ========================================
 *  foo_dsp_retune - the speed control, Windows
 *
 *  See retune_panel.h for what it does. Plain Win32 and GDI, like the rest of
 *  this tree's dialogs: no ATL, WTL or libPPUI.
 * ======================================== */

#include "stdafx.h"

#include "retune_panel.h"
#include "retune_core.h"
#include "retune_transport.h"

#include <uxtheme.h>

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

// The module this code is linked into, for RegisterClassExW and
// CreateWindowExW; see foo_dsp_paraeq/paraeq_editor.cpp.
extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace retune_panel {

namespace {

inline HINSTANCE thisModule() { return (HINSTANCE)&__ImageBase; }

const wchar_t * const kClassName = L"foo_dsp_retune_panel";
const UINT_PTR kTimerPush = 1;
const DWORD kPushIntervalMs = 25;
const int kIdButton = 100;
const int kIdTransport = 101;
const int kIdKeyDown = 102;
const int kIdKeyUp = 103;
const int kIdFromTags = 104;
const wchar_t * const kFromTagsText = L"Retune based on tags";
const wchar_t * const kFromTagsTip =
    L"Each new track starts at the speed in its RETUNE tag, for example "
    L"\"-3.95% to A=440 (key Ab to G)\". foo_rubato can fill the RETUNE "
    L"field. Changes under 1 % are left alone.";

bool g_classRegistered = false;

COLORREF blend(COLORREF a, COLORREF b, double t) {
    const int r = (int)(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t + 0.5);
    const int g = (int)(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t + 0.5);
    const int bl = (int)(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t + 0.5);
    return RGB(r, g, bl);
}

void fillRect(HDC dc, const RECT & r, COLORREF c) {
    SetBkColor(dc, c);
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &r, NULL, 0, NULL);
}

void frameRect(HDC dc, const RECT & r, COLORREF c) {
    RECT e;
    e = r; e.bottom = e.top + 1;    fillRect(dc, e, c);
    e = r; e.top = e.bottom - 1;    fillRect(dc, e, c);
    e = r; e.right = e.left + 1;    fillRect(dc, e, c);
    e = r; e.left = e.right - 1;    fillRect(dc, e, c);
}

SIZE textSize(HDC dc, const wchar_t * s) {
    SIZE sz = { 0, 0 };
    GetTextExtentPoint32W(dc, s, (int)wcslen(s), &sz);
    return sz;
}

void formatPercent(double v, wchar_t * out, size_t n) {
    if (fabs(v) < 0.005) _snwprintf_s(out, n, _TRUNCATE, L"0.00");
    else                 _snwprintf_s(out, n, _TRUNCATE, L"%+.2f", v);
}

void formatCents(double v, wchar_t * out, size_t n) {
    const double c = retune::centsOfPercent(v);
    if (fabs(c) < 0.05) _snwprintf_s(out, n, _TRUNCATE, L"0.0");
    else                _snwprintf_s(out, n, _TRUNCATE, L"%+.1f", c);
}

double clampValue(double v) {
    retune::Params p = retune::Params::defaults();
    p.percent = (float)v;
    p.sanitize();
    return p.percent;
}

bool shiftDown() { return (GetKeyState(VK_SHIFT) & 0x8000) != 0; }
bool ctrlDown()  { return (GetKeyState(VK_CONTROL) & 0x8000) != 0; }

const wchar_t * const kButtonText = L"Add to DSP chain";
const wchar_t * const kStopText = L"Stop";
const wchar_t * const kStartText = L"Start";

} // anonymous namespace

// ---------------------------------------------------------------------------
// Typed input
// ---------------------------------------------------------------------------

bool parseValue(const wchar_t * text, bool centsField, double & percentOut) {
    if (text == NULL) return false;
    char utf8[192];
    if (WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, (int)sizeof(utf8), NULL, NULL) <= 0)
        return false;
    return retune::parseValue(utf8, centsField, percentOut);
}

// ---------------------------------------------------------------------------
// Lifetime
// ---------------------------------------------------------------------------

Panel::Panel(Host & host) : m_host(host) {}

Panel::~Panel() {
    if (m_listening) retune_transport::removeListener(&Panel::transportChanged, this);
    m_listening = false;
    if (m_wnd) DestroyWindow(m_wnd);
    if (m_brBack) DeleteObject(m_brBack);
}

HWND Panel::create(HWND parent, const RECT & rc, int id, float percent) {
    if (!g_classRegistered) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize        = sizeof(wc);
        wc.style         = CS_DBLCLKS;
        wc.lpfnWndProc   = &Panel::wndProc;
        wc.hInstance     = thisModule();
        wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
        wc.lpszClassName = kClassName;
        g_classRegistered = (RegisterClassExW(&wc) != 0)
                         || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        if (!g_classRegistered) return NULL;
    }

    retune::Params p = retune::Params::defaults(); p.percent = percent; p.sanitize();
    m_value = p.percent;
    m_engaged = m_host.panelEngaged();

    {
        const HDC dc = GetDC(NULL);
        if (dc) {
            const int y = GetDeviceCaps(dc, LOGPIXELSY);
            if (y > 0) m_dpi = y;
            ReleaseDC(NULL, dc);
        }
    }

    // CONTROLPARENT so Tab in a dialog walks into the two fields.
    m_wnd = CreateWindowExW(WS_EX_CONTROLPARENT, kClassName, L"Retune",
                            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPCHILDREN,
                            rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                            parent, (HMENU)(INT_PTR)id, thisModule(), this);
    if (m_wnd == NULL) return NULL;

    const DWORD editStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_RIGHT | ES_AUTOHSCROLL;
    m_editPct   = CreateWindowExW(0, L"EDIT", L"", editStyle, 0, 0, 0, 0,
                                  m_wnd, NULL, thisModule(), NULL);
    m_editCents = CreateWindowExW(0, L"EDIT", L"", editStyle, 0, 0, 0, 0,
                                  m_wnd, NULL, thisModule(), NULL);
    m_button    = CreateWindowExW(0, L"BUTTON", kButtonText,
                                  WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 0, 0,
                                  m_wnd, (HMENU)(INT_PTR)kIdButton, thisModule(), NULL);
    if (m_host.panelTransport()) {
        m_transport = CreateWindowExW(0, L"BUTTON", kStopText,
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 0, 0,
                                      m_wnd, (HMENU)(INT_PTR)kIdTransport, thisModule(), NULL);
        retune_transport::addListener(&Panel::transportChanged, this);
        m_listening = true;
    }
    // Hidden until the host hands over a key.
    m_keyDown = CreateWindowExW(0, L"BUTTON", L"", WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
                                0, 0, 0, 0, m_wnd, (HMENU)(INT_PTR)kIdKeyDown, thisModule(), NULL);
    m_keyUp   = CreateWindowExW(0, L"BUTTON", L"", WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
                                0, 0, 0, 0, m_wnd, (HMENU)(INT_PTR)kIdKeyUp, thisModule(), NULL);
    if (m_host.panelOffersTags()) {
        m_fromTags = CreateWindowExW(0, L"BUTTON", kFromTagsText,
                                     WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_CHECKBOX, 0, 0, 0, 0,
                                     m_wnd, (HMENU)(INT_PTR)kIdFromTags, thisModule(), NULL);
        // Unthemed, so its text takes the panel's colour (WM_CTLCOLORSTATIC)
        // in a dark layout too; a themed one draws it black regardless.
        if (m_fromTags) SetWindowTheme(m_fromTags, L"", L"");
        // Its tooltip; owned by the panel, so it goes when the panel does.
        if (m_fromTags) {
            m_tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
                                    WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                                    CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                    m_wnd, NULL, thisModule(), NULL);
            if (m_tip) {
                TTTOOLINFOW ti = {};
                ti.cbSize   = TTTOOLINFOW_V2_SIZE;
                ti.uFlags   = TTF_IDISHWND | TTF_SUBCLASS;
                ti.hwnd     = m_wnd;
                ti.uId      = (UINT_PTR)m_fromTags;
                ti.lpszText = const_cast<wchar_t*>(kFromTagsTip);
                SendMessageW(m_tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
                SendMessageW(m_tip, TTM_SETMAXTIPWIDTH, 0, scale(320));
                SendMessageW(m_tip, TTM_SETDELAYTIME, TTDT_AUTOPOP, 20000);
            }
        }
    }
    if (m_editPct)   SetWindowSubclass(m_editPct,   &Panel::editProc, 1, (DWORD_PTR)this);
    if (m_editCents) SetWindowSubclass(m_editCents, &Panel::editProc, 2, (DWORD_PTR)this);
    if (m_editPct)   SendMessageW(m_editPct,   EM_SETLIMITTEXT, 24, 0);
    if (m_editCents) SendMessageW(m_editCents, EM_SETLIMITTEXT, 24, 0);

    theme();
    refreshEditMode();
    layout();
    updateFields(true);
    refreshTransport();
    refreshFromTags();
    return m_wnd;
}

// ---------------------------------------------------------------------------
// From outside
// ---------------------------------------------------------------------------

void Panel::setPercent(float percent) {
    if (m_dragging) return;
    const float v = (float)clampValue(percent);
    if (v == m_value) return;
    m_value = v;
    updateFields(false);
    if (m_wnd) InvalidateRect(m_wnd, NULL, FALSE);
}

void Panel::refreshTheme() {
    theme();
    layout();
    if (m_wnd) InvalidateRect(m_wnd, NULL, TRUE);
}

void Panel::refreshEngaged() {
    const bool now = m_host.panelEngaged();
    if (now == m_engaged) return;
    m_engaged = now;
    layout();
    refreshTransport();
    if (m_wnd) InvalidateRect(m_wnd, NULL, TRUE);
}

void Panel::transportChanged(void * ctx) {
    ((Panel *)ctx)->refreshTransport();
}

void Panel::refreshTransport() {
    if (m_transport == NULL) return;
    const bool stopping = retune_transport::stopping();
    const wchar_t * text = stopping ? kStartText : kStopText;
    wchar_t cur[16];
    GetWindowTextW(m_transport, cur, 16);
    if (wcscmp(cur, text) != 0) SetWindowTextW(m_transport, text);
    EnableWindow(m_transport, editable() && m_engaged && retune_transport::available());
}

void Panel::refreshFromTags() {
    if (m_fromTags == NULL) return;
    const WPARAM want = m_host.panelFromTags() ? BST_CHECKED : BST_UNCHECKED;
    if ((WPARAM)SendMessageW(m_fromTags, BM_GETCHECK, 0, 0) != want)
        SendMessageW(m_fromTags, BM_SETCHECK, want, 0);
}

void Panel::setKeySteps(bool have, const retune::KeyStep & down, const retune::KeyStep & up) {
    wchar_t textDown[32] = L"", textUp[32] = L"";
    if (have) {
        m_keyDownPct = (float)clampValue(down.percent);
        m_keyUpPct   = (float)clampValue(up.percent);
        _snwprintf_s(textDown, 32, _TRUNCATE, L"%hs%hs  %+.2f%%",
                     retune::keyName(down.root, down.minor), down.a435 ? "@435" : "",
                     (double)m_keyDownPct);
        _snwprintf_s(textUp, 32, _TRUNCATE, L"%hs%hs  %+.2f%%",
                     retune::keyName(up.root, up.minor), up.a435 ? "@435" : "",
                     (double)m_keyUpPct);
    }
    wchar_t cur[32];
    bool changed = (have != m_haveKeys);
    if (m_keyDown) {
        GetWindowTextW(m_keyDown, cur, 32);
        if (wcscmp(cur, textDown) != 0) { SetWindowTextW(m_keyDown, textDown); changed = true; }
    }
    if (m_keyUp) {
        GetWindowTextW(m_keyUp, cur, 32);
        if (wcscmp(cur, textUp) != 0) { SetWindowTextW(m_keyUp, textUp); changed = true; }
    }
    m_haveKeys = have;
    if (!changed) return;
    layout();
    refreshKeyButtons();
    if (m_wnd) InvalidateRect(m_wnd, NULL, TRUE);
}

void Panel::refreshKeyButtons() {
    const int show = m_haveKeys ? SW_SHOWNA : SW_HIDE;
    if (m_keyDown) { ShowWindow(m_keyDown, show); EnableWindow(m_keyDown, editable()); }
    if (m_keyUp)   { ShowWindow(m_keyUp, show);   EnableWindow(m_keyUp, editable()); }
}

void Panel::refreshEditMode() {
    const bool on = editable();
    if (m_editPct)   EnableWindow(m_editPct, on);
    if (m_editCents) EnableWindow(m_editCents, on);
    if (m_button)    EnableWindow(m_button, on);
    if (m_fromTags)  EnableWindow(m_fromTags, on);
    refreshKeyButtons();
    refreshTransport();
    if (m_wnd) InvalidateRect(m_wnd, NULL, TRUE);
}

void Panel::flushPush() {
    if (m_timer && m_wnd) KillTimer(m_wnd, kTimerPush);
    m_timer = false;
    if (!m_dirty) return;
    m_dirty = false;
    m_lastPush = GetTickCount();
    m_host.panelChanged(m_value);
}

void Panel::schedulePush() {
    const DWORD since = GetTickCount() - m_lastPush;
    if (since >= kPushIntervalMs) {
        flushPush();
    } else if (!m_timer) {
        m_timer = m_wnd && SetTimer(m_wnd, kTimerPush, kPushIntervalMs - since, NULL) != 0;
        if (!m_timer) flushPush();
    }
}

// ---------------------------------------------------------------------------
// Value
// ---------------------------------------------------------------------------

bool Panel::editable() const { return !m_host.panelLayoutEditMode(); }

void Panel::setValue(double v, bool push) {
    const float nv = (float)clampValue(v);
    if (nv == m_value) return;
    m_value = nv;
    updateFields(false);
    if (m_wnd) InvalidateRect(m_wnd, NULL, FALSE);
    if (push) { m_dirty = true; schedulePush(); }
}

void Panel::step(int dir, bool fine, bool cents, bool coarse) {
    double v = m_value;
    if (cents) {
        const double c = retune::centsOfPercent(v);
        const double nc = dir > 0 ? floor(c + 1e-6) + 1.0 : ceil(c - 1e-6) - 1.0;
        v = retune::percentOfCents(nc);
    } else {
        const double s = coarse ? 1.0 : (fine ? 0.01 : 0.1);
        const double k = v / s;
        const double nk = dir > 0 ? floor(k + 1e-6) + 1.0 : ceil(k - 1e-6) - 1.0;
        v = nk * s;
    }
    setValue(v, true);
}

void Panel::updateFields(bool force) {
    wchar_t buf[32], cur[32];
    const HWND focus = GetFocus();
    if (m_editPct && (force || focus != m_editPct)) {
        formatPercent(m_value, buf, 32);
        GetWindowTextW(m_editPct, cur, 32);
        if (wcscmp(buf, cur) != 0) SetWindowTextW(m_editPct, buf);
    }
    if (m_editCents && (force || focus != m_editCents)) {
        formatCents(m_value, buf, 32);
        GetWindowTextW(m_editCents, cur, 32);
        if (wcscmp(buf, cur) != 0) SetWindowTextW(m_editCents, buf);
    }
}

void Panel::commitField(HWND edit) {
    // Only what was typed. A field nobody has typed in holds whatever it last
    // showed, which goes stale while it has the focus - the arrow keys on the
    // control, a new track's reset - and is rounded besides; committing that
    // would put the old setting back.
    if (SendMessageW(edit, EM_GETMODIFY, 0, 0)) {
        SendMessageW(edit, EM_SETMODIFY, FALSE, 0);
        wchar_t text[64];
        GetWindowTextW(edit, text, 64);
        double v = 0.0;
        if (parseValue(text, edit == m_editCents, v)) {
            setValue(v, true);
            flushPush();
        }
    }
    // Either way the field shows the setting as it now stands: clamped,
    // rounded, or put back if what was typed was not a number.
    updateFields(true);
}

// ---------------------------------------------------------------------------
// Theme and geometry
// ---------------------------------------------------------------------------

int Panel::scale(int px) const { return MulDiv(px, m_dpi, 96); }

void Panel::theme() {
    if (!m_host.panelColor(kColorBackground, m_colBack)) m_colBack = GetSysColor(COLOR_WINDOW);
    if (!m_host.panelColor(kColorText, m_colText))       m_colText = GetSysColor(COLOR_WINDOWTEXT);
    if (!m_host.panelColor(kColorSelection, m_colSel))   m_colSel  = GetSysColor(COLOR_HIGHLIGHT);
    if (m_colSel == m_colBack) m_colSel = m_colText;
    m_colDim   = blend(m_colBack, m_colText, 0.50);
    m_colTrack = blend(m_colBack, m_colText, 0.22);

    if (m_brBack) DeleteObject(m_brBack);
    m_brBack = CreateSolidBrush(m_colBack);

    m_font = m_host.panelFont();
    if (m_font == NULL) m_font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    if (m_editPct)   SendMessageW(m_editPct,   WM_SETFONT, (WPARAM)m_font, TRUE);
    if (m_editCents) SendMessageW(m_editCents, WM_SETFONT, (WPARAM)m_font, TRUE);
    if (m_button)    SendMessageW(m_button,    WM_SETFONT, (WPARAM)m_font, TRUE);
    if (m_transport) SendMessageW(m_transport, WM_SETFONT, (WPARAM)m_font, TRUE);
    if (m_keyDown)   SendMessageW(m_keyDown,   WM_SETFONT, (WPARAM)m_font, TRUE);
    if (m_keyUp)     SendMessageW(m_keyUp,     WM_SETFONT, (WPARAM)m_font, TRUE);
    if (m_fromTags)  SendMessageW(m_fromTags,  WM_SETFONT, (WPARAM)m_font, TRUE);
}

// Moves a control without copying its old pixels to the new place; the
// panel repaints everything after a layout anyway.
static void place(HWND h, int x, int y, int w, int hgt) {
    SetWindowPos(h, NULL, x, y, w, hgt, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
}

void Panel::layout() {
    if (m_wnd == NULL) return;
    RECT client;
    GetClientRect(m_wnd, &client);
    const int W = client.right, H = client.bottom;

    SIZE szPct, szCents, szUP, szUC, szBtn, szStop, szStart, szKD, szKU, szKMax, szTags;
    int th = 14;
    {
        const HDC dc = GetDC(m_wnd);
        const HGDIOBJ old = SelectObject(dc, m_font);
        szPct   = textSize(dc, L"-20.00");
        szCents = textSize(dc, L"-386.3");
        szUP    = textSize(dc, L"%");
        szUC    = textSize(dc, L"cents");
        szBtn   = textSize(dc, kButtonText);
        szStop  = textSize(dc, kStopText);
        szStart = textSize(dc, kStartText);
        wchar_t t[32];
        t[0] = 0; if (m_keyDown) GetWindowTextW(m_keyDown, t, 32);
        szKD = textSize(dc, t);
        t[0] = 0; if (m_keyUp) GetWindowTextW(m_keyUp, t, 32);
        szKU = textSize(dc, t);
        szKMax = textSize(dc, L"G#m@435  +8.88%");
        szTags = textSize(dc, kFromTagsText);
        TEXTMETRICW tm;
        if (GetTextMetricsW(dc, &tm)) th = tm.tmHeight;
        SelectObject(dc, old);
        ReleaseDC(m_wnd, dc);
    }

    const int m = scale(8), gap = scale(4), sep = scale(12);
    const int boxH = th + scale(8);
    const int boxPctW = szPct.cx + scale(14), boxCentsW = szCents.cx + scale(14);
    const int blockW = boxPctW + gap + szUP.cx + sep + boxCentsW + gap + szUC.cx;
    const int btnW = m_engaged ? 0 : szBtn.cx + scale(20);
    const int btnH = boxH;
    const int tw = m_transport ? (szStop.cx > szStart.cx ? szStop.cx : szStart.cx) + scale(24) : 0;
    // The checkbox: its box, a gap, the label.
    const int chkW = m_fromTags ? scale(13) + scale(6) + szTags.cx + scale(2) : 0;
    // The key buttons sit in a row of their own under the two fields, the
    // slow-down left and the speed-up right, each at least half the fields'
    // width so the pair lines up with them.
    int kdW = 0, kuW = 0;
    if (m_haveKeys) {
        const int half = (blockW - gap) / 2;
        kdW = szKD.cx + scale(16); if (kdW < half) kdW = half;
        kuW = szKU.cx + scale(16); if (kuW < half) kuW = half;
    }
    const int keysW = m_haveKeys ? kdW + gap + kuW : 0;
    const int colW = keysW > blockW ? keysW : blockW;      // fields over keys
    // The checkbox has the second line to itself where there are no keys.
    const int colH = boxH + ((m_haveKeys || m_fromTags) ? gap + btnH : 0);
    m_thumbR = scale(7);

    // One row or stacked is decided on the widest key labels there can be
    // ("G#m@435  +8.88%"), not this track's, so the layout does not flip
    // from one track to the next; only the slider's length follows them.
    // Where keys are offered at all - the main window's control - since a
    // dialog never gets them.
    int colWMax = blockW;
    if (m_transport) {
        int kMaxW = szKMax.cx + scale(16);
        const int half = (blockW - gap) / 2;
        if (kMaxW < half) kMaxW = half;
        if (2 * kMaxW + gap > colWMax) colWMax = 2 * kMaxW + gap;
    }
    if (colW > colWMax) colWMax = colW;
    int rowNeed = colWMax + (btnW ? btnW + sep : 0) + (tw ? tw + sep : 0) + sep + scale(60);
    // The checkbox goes on the second line, left of the keys.
    if (chkW && colWMax + sep + chkW > rowNeed) rowNeed = colWMax + sep + chkW;
    const bool oneRow = (W - 2 * m >= rowNeed) || (H < colH + 2 * m_thumbR + 3 * m);

    int blockX, blockY, btnX = 0, btnY = 0, trackL, trackR, trackCy, tX, tY, kdX, kuX, kY;
    int cX = 0, cY = 0;
    if (oneRow) {
        // [Stop]  slider  [Add to DSP chain]  [field] %  [field] cents
        //                                     [Gm -3.72%] [G#m +2.01%]
        // or, with the checkbox, everything but it on the fields' line:
        // [Stop]  slider  [Add to DSP chain]  [field] %  [field] cents
        // [x] Retune based on tags            [Gm -3.72%] [G#m +2.01%]
        const int cy0 = H / 2;
        const int colX = W - m - colW;
        const int colY = cy0 - colH / 2;
        const int cy = m_fromTags ? colY + boxH / 2 : cy0;
        blockX = W - m - blockW;
        blockY = colY;
        kY = colY + boxH + gap;
        kuX = W - m - kuW;
        kdX = kuX - gap - kdW;
        btnX = colX - sep - btnW;
        btnY = cy - btnH / 2;
        tX = m;
        tY = btnY;
        cX = m;
        cY = kY;
        trackL = tw ? m + tw + sep : m;
        trackR = (btnW ? btnX : colX) - sep;
        trackCy = cy;
    } else {
        // [field] %  [field] cents      [Add to DSP chain] [Stop]
        // [Gm -3.72%] [G#m +2.01%]        [x] Retune based on tags
        //                    slider
        // kept together as one block, centred in the height there is.
        const int blockH = colH + sep + 2 * m_thumbR;
        int y0 = (H - blockH) / 2;
        if (y0 < m) y0 = m;
        blockX = m;
        blockY = y0;
        tX = W - m - tw;
        tY = y0;
        btnX = tX - (tw ? gap : 0) - btnW;
        btnY = y0;
        kY = y0 + boxH + gap;
        kdX = m;
        kuX = kdX + kdW + gap;
        cX = W - m - chkW;
        if (m_haveKeys && cX < kuX + kuW + sep) cX = kuX + kuW + sep;
        cY = kY;
        trackL = m;
        trackR = W - m;
        trackCy = y0 + colH + sep + m_thumbR;
    }

    m_track.left   = trackL + m_thumbR;
    m_track.right  = trackR - m_thumbR;
    if (m_track.right <= m_track.left) m_track.right = m_track.left + 1;
    m_track.top    = trackCy - m_thumbR;
    m_track.bottom = trackCy + m_thumbR;

    SetRect(&m_pctBox, blockX, blockY, blockX + boxPctW, blockY + boxH);
    m_pctUnit.x = m_pctBox.right + gap;
    m_pctUnit.y = blockY + (boxH - th) / 2;
    const int cx = m_pctUnit.x + szUP.cx + sep;
    SetRect(&m_centsBox, cx, blockY, cx + boxCentsW, blockY + boxH);
    m_centsUnit.x = m_centsBox.right + gap;
    m_centsUnit.y = m_pctUnit.y;

    const int inX = scale(5), inY = (boxH - th) / 2;
    if (m_editPct)
        place(m_editPct, m_pctBox.left + inX, m_pctBox.top + inY,
                   boxPctW - 2 * inX, th);
    if (m_editCents)
        place(m_editCents, m_centsBox.left + inX, m_centsBox.top + inY,
                   boxCentsW - 2 * inX, th);
    if (m_transport) place(m_transport, tX, tY, tw, btnH);
    if (m_keyDown && kdW) place(m_keyDown, kdX, kY, kdW, btnH);
    if (m_keyUp && kuW)   place(m_keyUp, kuX, kY, kuW, btnH);
    if (m_fromTags)       place(m_fromTags, cX, cY, chkW, btnH);
    if (m_button) {
        if (btnW) {
            place(m_button, btnX, btnY, btnW, btnH);
            ShowWindow(m_button, SW_SHOWNA);
        } else {
            ShowWindow(m_button, SW_HIDE);
        }
    }
    // Repaint the lot: a switch between one row and stacked moves every
    // control, and leftovers of the old places stayed on screen otherwise.
    RedrawWindow(m_wnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

int Panel::valueToX(double v) const {
    const double t = (v - retune::kMinPercent) / (retune::kMaxPercent - retune::kMinPercent);
    return m_track.left + (int)floor(t * (m_track.right - m_track.left) + 0.5);
}

double Panel::unitsPerPixel() const {
    const int w = m_track.right - m_track.left;
    return (retune::kMaxPercent - retune::kMinPercent) / (w > 0 ? w : 1);
}

bool Panel::onThumb(POINT pt) const {
    const int cx = valueToX(m_value);
    const int cy = (m_track.top + m_track.bottom) / 2;
    const int r = m_thumbR + scale(2);
    return abs(pt.x - cx) <= r && abs(pt.y - cy) <= r;
}

void Panel::paint(HDC target, const RECT & client) {
    const int W = client.right, H = client.bottom;
    if (W <= 0 || H <= 0) return;

    const HDC dc = CreateCompatibleDC(target);
    const HBITMAP bmp = CreateCompatibleBitmap(target, W, H);
    const HGDIOBJ oldBmp = SelectObject(dc, bmp);
    const HGDIOBJ oldFont = SelectObject(dc, m_font);

    fillRect(dc, client, m_colBack);

    const bool live = m_engaged;
    const COLORREF ink  = live ? m_colText : m_colDim;
    const COLORREF fill = live ? m_colSel : blend(m_colBack, m_colSel, 0.45);
    const HWND focus = GetFocus();

    // Field frames and units.
    frameRect(dc, m_pctBox,   focus == m_editPct   ? m_colSel : blend(m_colBack, m_colText, 0.35));
    frameRect(dc, m_centsBox, focus == m_editCents ? m_colSel : blend(m_colBack, m_colText, 0.35));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, m_colDim);
    TextOutW(dc, m_pctUnit.x, m_pctUnit.y, L"%", 1);
    TextOutW(dc, m_centsUnit.x, m_centsUnit.y, L"cents", 5);

    // Track.
    const int cy = (m_track.top + m_track.bottom) / 2;
    const int t = scale(3) > 2 ? scale(3) : 2;
    RECT line = { m_track.left, cy - t / 2, m_track.right, cy - t / 2 + t };
    fillRect(dc, line, m_colTrack);

    for (int p = (int)retune::kMinPercent; p <= (int)retune::kMaxPercent; p += 5) {
        const int x = valueToX(p);
        const int len = (p == 0) ? scale(7) : scale(4);
        RECT tick = { x, cy + t, x + 1, cy + t + len };
        if (p == 0) tick.top = cy - t - len;
        fillRect(dc, tick, p == 0 ? m_colDim : m_colTrack);
    }

    const int x0 = valueToX(0.0), xv = valueToX(m_value);
    if (xv != x0) {
        RECT f = { x0 < xv ? x0 : xv, line.top, x0 < xv ? xv : x0, line.bottom };
        fillRect(dc, f, fill);
    }

    // Thumb, ringed in the selection colour while it has the keyboard.
    {
        const int r = m_thumbR;
        const bool ring = (focus == m_wnd) && editable();
        const HPEN pen = CreatePen(PS_SOLID, ring ? scale(2) : 1, ring ? m_colSel : m_colBack);
        const HBRUSH br = CreateSolidBrush(m_dragging ? fill : ink);
        const HGDIOBJ op = SelectObject(dc, pen);
        const HGDIOBJ ob = SelectObject(dc, br);
        Ellipse(dc, xv - r, cy - r, xv + r + 1, cy + r + 1);
        SelectObject(dc, op);
        SelectObject(dc, ob);
        DeleteObject(pen);
        DeleteObject(br);
    }

    BitBlt(target, 0, 0, W, H, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldFont);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

// ---------------------------------------------------------------------------
// Context menu
// ---------------------------------------------------------------------------

void Panel::contextMenu(POINT screen) {
    enum { kReset = 1, kAdd, kRemove, kSemiUp, kSemiDown, kStopFirst = 100, kStartFirst = 200 };
    static const float stopTimes[]  = { 1.0f, 2.0f, 3.0f, 4.0f, 6.0f, 8.0f };
    static const float startTimes[] = { 0.25f, 0.5f, 0.7f, 1.0f, 2.0f, 4.0f };
    const int nStop = (int)(sizeof(stopTimes) / sizeof(stopTimes[0]));
    const int nStart = (int)(sizeof(startTimes) / sizeof(startTimes[0]));
    float curStop = 3.0f, curStart = 0.7f;
    m_host.panelRampTimes(curStop, curStart);
    const HMENU menu = CreatePopupMenu();
    if (menu == NULL) return;
    AppendMenuW(menu, MF_STRING, kReset, L"Reset to 0 %\tHome");
    AppendMenuW(menu, MF_STRING, kSemiUp,   L"Up a semitone (+100 cents)");
    AppendMenuW(menu, MF_STRING, kSemiDown, L"Down a semitone (-100 cents)");
    if (m_transport) {
        const HMENU stopMenu = CreatePopupMenu();
        const HMENU startMenu = CreatePopupMenu();
        wchar_t label[32];
        for (int i = 0; i < nStop && stopMenu; ++i) {
            _snwprintf_s(label, 32, _TRUNCATE, L"%g s", stopTimes[i]);
            AppendMenuW(stopMenu, MF_STRING | (fabs(curStop - stopTimes[i]) < 1e-3 ? MF_CHECKED : 0),
                        kStopFirst + i, label);
        }
        for (int i = 0; i < nStart && startMenu; ++i) {
            _snwprintf_s(label, 32, _TRUNCATE, L"%g s", startTimes[i]);
            AppendMenuW(startMenu, MF_STRING | (fabs(curStart - startTimes[i]) < 1e-3 ? MF_CHECKED : 0),
                        kStartFirst + i, label);
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
        if (stopMenu)  AppendMenuW(menu, MF_POPUP, (UINT_PTR)stopMenu,  L"Stop time");
        if (startMenu) AppendMenuW(menu, MF_POPUP, (UINT_PTR)startMenu, L"Start time");
    }
    if (!m_engaged) {
        AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
        AppendMenuW(menu, MF_STRING, kAdd, kButtonText);
    } else if (m_host.panelCanRemove()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
        AppendMenuW(menu, MF_STRING, kRemove, L"Remove from DSP chain");
    }
    const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                   screen.x, screen.y, 0, m_wnd, NULL);
    DestroyMenu(menu);

    switch (cmd) {
    case kReset: setValue(0.0, true); flushPush(); break;
    case kSemiUp:
    case kSemiDown: {
        const double c = retune::centsOfPercent(m_value) + (cmd == kSemiUp ? 100.0 : -100.0);
        setValue(retune::percentOfCents(c), true);
        flushPush();
        break;
    }
    case kAdd:    flushPush(); m_host.panelEngage(); refreshEngaged(); break;
    case kRemove: flushPush(); m_host.panelRemove(); refreshEngaged(); break;
    default:
        if (cmd >= kStopFirst && cmd < kStopFirst + nStop) {
            flushPush();
            m_host.panelSetRampTimes(stopTimes[cmd - kStopFirst], curStart);
        } else if (cmd >= kStartFirst && cmd < kStartFirst + nStart) {
            flushPush();
            m_host.panelSetRampTimes(curStop, startTimes[cmd - kStartFirst]);
        }
        break;
    }
    updateFields(true);
}

// ---------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------

LRESULT CALLBACK Panel::wndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    Panel * self = (Panel *)GetWindowLongPtrW(wnd, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        const CREATESTRUCTW * cs = (const CREATESTRUCTW *)lp;
        self = (Panel *)cs->lpCreateParams;
        SetWindowLongPtrW(wnd, GWLP_USERDATA, (LONG_PTR)self);
        if (self) self->m_wnd = wnd;
    }
    if (self == NULL) return DefWindowProcW(wnd, msg, wp, lp);
    const LRESULT r = self->handle(msg, wp, lp);
    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(wnd, GWLP_USERDATA, 0);
        self->m_wnd = NULL;
        self->m_editPct = self->m_editCents = self->m_button = NULL;
        self->m_transport = self->m_keyDown = self->m_keyUp = self->m_fromTags = self->m_tip = NULL;
    }
    return r;
}

LRESULT Panel::handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE:
        layout();
        InvalidateRect(m_wnd, NULL, FALSE);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        const HDC dc = BeginPaint(m_wnd, &ps);
        if (dc) {
            RECT client;
            GetClientRect(m_wnd, &client);
            paint(dc, client);
            EndPaint(m_wnd, &ps);
        }
        return 0;
    }

    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC: {
        const HDC dc = (HDC)wp;
        SetTextColor(dc, (m_engaged && editable()) ? m_colText : m_colDim);
        SetBkColor(dc, m_colBack);
        return (LRESULT)m_brBack;
    }

    case WM_CTLCOLORBTN:
        SetBkColor((HDC)wp, m_colBack);
        return (LRESULT)m_brBack;

    case WM_COMMAND:
        if (LOWORD(wp) == kIdTransport && HIWORD(wp) == BN_CLICKED) {
            flushPush();
            retune_transport::toggle();
            refreshTransport();
            SetFocus(m_wnd);
            return 0;
        }
        if ((LOWORD(wp) == kIdKeyDown || LOWORD(wp) == kIdKeyUp) && HIWORD(wp) == BN_CLICKED) {
            if (m_haveKeys && editable()) {
                setValue(LOWORD(wp) == kIdKeyUp ? m_keyUpPct : m_keyDownPct, true);
                flushPush();
                updateFields(true);
            }
            SetFocus(m_wnd);
            return 0;
        }
        if (LOWORD(wp) == kIdFromTags && HIWORD(wp) == BN_CLICKED) {
            if (editable()) {
                flushPush();
                m_host.panelSetFromTags(!m_host.panelFromTags());
                refreshFromTags();
                updateFields(true);
                InvalidateRect(m_wnd, NULL, FALSE);
            }
            SetFocus(m_wnd);
            return 0;
        }
        if (LOWORD(wp) == kIdButton && HIWORD(wp) == BN_CLICKED) {
            flushPush();
            m_host.panelEngage();
            refreshEngaged();
            SetFocus(m_wnd);
            return 0;
        }
        break;

    case WM_TIMER:
        if (wp == kTimerPush) { m_timer = false; KillTimer(m_wnd, kTimerPush); flushPush(); return 0; }
        break;

    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;

    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        InvalidateRect(m_wnd, NULL, FALSE);
        return 0;

    case WM_LBUTTONDOWN: {
        if (!editable()) break;
        SetFocus(m_wnd);
        const POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        const int slop = scale(6);
        const bool inTrack = pt.y >= m_track.top - slop && pt.y <= m_track.bottom + slop
                          && pt.x >= m_track.left - m_thumbR - slop
                          && pt.x <= m_track.right + m_thumbR + slop;
        if (!inTrack) return 0;
        if (ctrlDown()) { setValue(0.0, true); flushPush(); return 0; }
        if (!onThumb(pt)) {
            double v = retune::kMinPercent + (pt.x - m_track.left) * unitsPerPixel();
            v = clampValue(v);
            m_raw = v;
            if (fabs(v) < scale(4) * unitsPerPixel()) v = 0.0;
            setValue(floor(v * 100.0 + 0.5) / 100.0, true);
        } else {
            m_raw = m_value;
        }
        m_dragging = true;
        m_lastX = pt.x;
        SetCapture(m_wnd);
        InvalidateRect(m_wnd, NULL, FALSE);
        return 0;
    }

    case WM_LBUTTONDBLCLK: {
        if (!editable()) break;
        const POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (pt.y >= m_track.top - scale(6) && pt.y <= m_track.bottom + scale(6)) {
            setValue(0.0, true);
            flushPush();
        }
        return 0;
    }

    case WM_MOUSEMOVE:
        if (m_dragging) {
            const int x = GET_X_LPARAM(lp);
            const bool fine = shiftDown();
            m_raw += (x - m_lastX) * unitsPerPixel() * (fine ? 0.1 : 1.0);
            m_raw = clampValue(m_raw);
            m_lastX = x;
            double v = m_raw;
            if (!fine && fabs(v) < scale(4) * unitsPerPixel()) v = 0.0;
            setValue(floor(v * 100.0 + 0.5) / 100.0, true);
            return 0;
        }
        break;

    case WM_LBUTTONUP:
        if (m_dragging) ReleaseCapture();
        return 0;

    case WM_CAPTURECHANGED:
        if (m_dragging) {
            m_dragging = false;
            flushPush();
            InvalidateRect(m_wnd, NULL, FALSE);
        }
        return 0;

    case WM_MOUSEWHEEL: {
        if (!editable()) break;
        static int s_accum = 0;
        s_accum += GET_WHEEL_DELTA_WPARAM(wp);
        while (s_accum >= WHEEL_DELTA)  { step(+1, shiftDown(), ctrlDown(), false); s_accum -= WHEEL_DELTA; }
        while (s_accum <= -WHEEL_DELTA) { step(-1, shiftDown(), ctrlDown(), false); s_accum += WHEEL_DELTA; }
        return 0;
    }

    case WM_CONTEXTMENU: {
        if (!editable()) break;     // the layout editor's own menu, via the parent
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (pt.x == -1 && pt.y == -1) {
            pt.x = valueToX(m_value);
            pt.y = m_track.bottom;
            ClientToScreen(m_wnd, &pt);
        }
        contextMenu(pt);
        return 0;
    }

    case WM_KEYDOWN: {
        if (!editable()) break;
        switch (wp) {
        case VK_LEFT:  case VK_DOWN: step(-1, shiftDown(), ctrlDown(), false); return 0;
        case VK_RIGHT: case VK_UP:   step(+1, shiftDown(), ctrlDown(), false); return 0;
        case VK_PRIOR: step(+1, false, false, true); return 0;
        case VK_NEXT:  step(-1, false, false, true); return 0;
        case VK_HOME:  setValue(0.0, true); flushPush(); return 0;
        default: break;
        }
        break;
    }

    case WM_KEYUP:
        flushPush();
        break;

    case WM_DESTROY:
        if (m_listening) retune_transport::removeListener(&Panel::transportChanged, this);
        m_listening = false;
        if (m_timer) KillTimer(m_wnd, kTimerPush);
        m_timer = false;
        flushPush();
        break;

    default:
        break;
    }
    return DefWindowProcW(m_wnd, msg, wp, lp);
}

LRESULT CALLBACK Panel::editProc(HWND edit, UINT msg, WPARAM wp, LPARAM lp,
                                 UINT_PTR id, DWORD_PTR ref) {
    Panel * self = (Panel *)ref;
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(edit, &Panel::editProc, id);
        return DefSubclassProc(edit, msg, wp, lp);
    }
    bool handled = false;
    const LRESULT r = self->handleEdit(edit, msg, wp, lp, handled);
    return handled ? r : DefSubclassProc(edit, msg, wp, lp);
}

LRESULT Panel::handleEdit(HWND edit, UINT msg, WPARAM wp, LPARAM lp, bool & handled) {
    const bool centsField = (edit == m_editCents);
    switch (msg) {
    case WM_GETDLGCODE: {
        // Enter, Escape and the up and down arrows are the field's, not the
        // dialog's: Enter must not press OK, nor Escape Cancel.
        const MSG * m = (const MSG *)lp;
        if (m && m->message == WM_KEYDOWN
            && (m->wParam == VK_RETURN || m->wParam == VK_ESCAPE
                || m->wParam == VK_UP || m->wParam == VK_DOWN))
        {
            handled = true;
            return DLGC_WANTALLKEYS | DefSubclassProc(edit, msg, wp, lp);
        }
        break;
    }

    case WM_KEYDOWN:
        switch (wp) {
        case VK_RETURN:
            commitField(edit);
            SendMessageW(edit, EM_SETSEL, 0, -1);
            handled = true;
            return 0;
        case VK_ESCAPE:
            updateFields(true);
            SendMessageW(edit, EM_SETSEL, 0, -1);
            handled = true;
            return 0;
        case VK_UP:
        case VK_DOWN: {
            commitField(edit);
            const int dir = (wp == VK_UP) ? +1 : -1;
            if (centsField && !shiftDown()) {
                step(dir, false, true, false);
            } else if (centsField) {
                // A tenth of a cent, which is what the field shows.
                const double c = floor(retune::centsOfPercent(m_value) * 10.0 + 0.5) / 10.0
                               + dir * 0.1;
                setValue(retune::percentOfCents(c), true);
            } else {
                step(dir, shiftDown(), ctrlDown(), false);
            }
            updateFields(true);
            SendMessageW(edit, EM_SETSEL, 0, -1);
            handled = true;
            return 0;
        }
        default: break;
        }
        break;

    case WM_CHAR:
        if (wp == VK_RETURN || wp == VK_ESCAPE) { handled = true; return 0; }
        break;

    case WM_KEYUP:
        flushPush();
        break;

    case WM_SETFOCUS: {
        const LRESULT r = DefSubclassProc(edit, msg, wp, lp);
        SendMessageW(edit, EM_SETSEL, 0, -1);
        InvalidateRect(m_wnd, NULL, FALSE);
        handled = true;
        return r;
    }

    case WM_KILLFOCUS: {
        const LRESULT r = DefSubclassProc(edit, msg, wp, lp);
        commitField(edit);
        InvalidateRect(m_wnd, NULL, FALSE);
        handled = true;
        return r;
    }

    default:
        break;
    }
    return 0;
}

} // namespace retune_panel

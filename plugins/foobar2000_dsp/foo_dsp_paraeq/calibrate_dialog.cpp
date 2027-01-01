/* ========================================
 *  foo_dsp_paraeq - room calibration window
 *
 *  Opened from the editor's Calibrate button: modal over the configuration
 *  dialog, and from the panel a window of its own, so that foobar2000 can be
 *  used while it measures. For as long as it
 *  is open the equaliser's output tap is open and a worker thread keeps the
 *  last 20 to 30 s of it (foobar2000's buffer plus 8 s, see historyFor()); Start opens the chosen microphone on the same
 *  thread and every two seconds of microphone signal is looked for in that
 *  history and, when found, added to the measurement. See paraeq_calibrate.h
 *  for the measurement itself.
 *
 *  The window polls the worker five times a second for a snapshot rather than
 *  being posted to, so the worker never waits on the UI and closing the
 *  window never races a message in flight.
 * ======================================== */

#include "stdafx.h"

#include "calibrate_worker.h"
#include "paraeq_core.h"
#include "paraeq_preset.h"
#include "resource.h"

#include <memory>
#include <string>
#include <vector>

using namespace paraeq_calib;

namespace {

const UINT_PTR kTimer = 1;

struct cal_state {
    double                 bufferSec = 0.0;
    paraeq_calibrate_apply apply = nullptr;
    void *                 ctx = nullptr;
    bool                   modal = true;    //!< else it owns itself
    std::unique_ptr<Worker> worker;
    std::vector<Device> devices;    //!< what the microphone list holds
    womic_capture::Search search;
    bool pickPhone = false;     //!< select the phone the search finds
    Worker::Snapshot snap;
    unsigned drawnSerial = ~0u;
    bool running = false;
    std::vector<std::wstring> choices;   //!< what the options list holds
};

//! The one window there is, modal or not: two would share one tap and each
//! get half of the output.
HWND g_open = nullptr;

void close_window(HWND dlg, const cal_state * st)
{
    if (st == nullptr || st->modal) EndDialog(dlg, IDCANCEL);
    else DestroyWindow(dlg);
}

std::wstring format(const wchar_t * fmt, ...)
{
    wchar_t buf[512];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    return buf;
}

std::wstring hz(double f)
{
    return f >= 1000.0 ? format(L"%.2f kHz", f / 1000.0) : format(L"%.0f Hz", f);
}

void fill_devices(HWND dlg, cal_state * st)
{
    const HWND combo = GetDlgItem(dlg, IDC_CAL_DEVICE);
    std::string defaultId;
    listDevices(st->devices, defaultId);

    const std::string remembered = remembered_device();
    int sel = -1, def = -1;
    for (size_t i = 0; i < st->devices.size(); ++i) {
        SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)wide(st->devices[i].name).c_str());
        if (st->devices[i].id == remembered) sel = (int)i;
        if (st->devices[i].id == defaultId) def = (int)i;
    }
    if (sel < 0) sel = def;
    if (sel < 0 && !st->devices.empty()) sel = 0;
    SendMessageW(combo, CB_SETCURSEL, (WPARAM)sel, 0);
    EnableWindow(GetDlgItem(dlg, IDC_CAL_START), !st->devices.empty());
}

void find_phone(HWND dlg, cal_state * st, const std::string & address)
{
    st->pickPhone = true;
    st->search.start(address);
    SetDlgItemTextW(dlg, IDC_CAL_FIND_STATUS, L"Searching the network...");
    EnableWindow(GetDlgItem(dlg, IDC_CAL_FIND), FALSE);
}

//! The address box, once a search has not found a phone in the first few
//! seconds. It then stays, so that
//! what was typed is not lost.
void show_address(HWND dlg)
{
    RECT r = { 158, 57, 267, 73 };      // dialog units; two lines
    MapDialogRect(dlg, &r);
    SetWindowPos(GetDlgItem(dlg, IDC_CAL_FIND_STATUS), nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(GetDlgItem(dlg, IDC_CAL_ADDRESS), SW_SHOW);
}

//! Puts the phones a search found in the microphone list, in place of those
//! of an earlier one.
void list_phones(HWND dlg, cal_state * st, const std::vector<std::string> & found)
{
    const HWND combo = GetDlgItem(dlg, IDC_CAL_DEVICE);
    const int old = (int)SendMessageW(combo, CB_GETCURSEL, 0, 0);
    std::string selected;
    if (old >= 0 && old < (int)st->devices.size()) selected = st->devices[(size_t)old].id;

    for (size_t i = st->devices.size(); i-- > 0;) {
        // The one in use stays: the phone may not answer a second caller.
        if (!is_phone(st->devices[i].id) || (st->running && st->devices[i].id == selected)) continue;
        st->devices.erase(st->devices.begin() + i);
        SendMessageW(combo, CB_DELETESTRING, (WPARAM)i, 0);
    }
    int first = -1;
    for (const std::string & address : found) {
        const Device d = { kPhoneId + address, "WO Mic phone (" + address + ")" };
        if (st->running && d.id == selected) continue;
        if (first < 0) first = (int)st->devices.size();
        st->devices.push_back(d);
        SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)wide(d.name).c_str());
    }

    int sel = st->devices.empty() ? -1 : 0;
    for (size_t i = 0; i < st->devices.size(); ++i)
        if (st->devices[i].id == selected) sel = (int)i;
    if (st->pickPhone && !st->running && first >= 0) sel = first;
    SendMessageW(combo, CB_SETCURSEL, (WPARAM)sel, 0);

    if (found.empty()) show_address(dlg);
    SetDlgItemTextW(dlg, IDC_CAL_FIND_STATUS,
                    found.empty() ? L"Not found. Start the app, or type its address." :
                    found.size() == 1 ? L"Found." : L"Found several: see the list.");
    EnableWindow(GetDlgItem(dlg, IDC_CAL_FIND), TRUE);
    EnableWindow(GetDlgItem(dlg, IDC_CAL_START), st->running || !st->devices.empty());
}

void set_running(HWND dlg, cal_state * st, bool on)
{
    st->running = on;
    SetDlgItemTextW(dlg, IDC_CAL_START, on ? L"&Stop" : L"&Start");
    EnableWindow(GetDlgItem(dlg, IDC_CAL_DEVICE), !on);
}

void update_text(HWND dlg, cal_state * st)
{
    const Worker::Snapshot & s = st->snap;
    const Result & r = s.result;
    std::wstring status;

    if (s.historySec < 0.5)
        status = L"No output from Parametric EQ yet - start playback with it in the active DSP chain.";
    else
        status = format(L"Output: %.0f s kept, %u Hz", s.historySec, s.outRate);
    if (st->bufferSec > 0.0) status += format(L"%sfoobar2000 buffer %.1f s.", s.historySec < 0.5 ? L" " : L"; ", st->bufferSec);
    else if (s.historySec >= 0.5) status += L".";

    if (!s.error.empty()) {
        status += L"\r\n" + wide(s.error);
    } else if (s.capturing) {
        status += format(L" Microphone: %.0f Hz, %u ch", s.micRate, s.micChannels);
        if (r.blocks > 0) status += format(L", %.0f dBFS%s.", r.micDb, r.micClipped ? L" - CLIPPING, turn it down" : L"");
        else status += L".";
        // First whether the microphone is lined up with the output at all;
        // nothing else means anything until it is.
        if (r.lockedLagSec >= 0.0)
            status += format(L"\r\nAligned: delay %.2f s, %d recent blocks agree.", r.lockedLagSec, r.agreeing);
        else if (r.matched > 0)
            status += L"\r\nAligning: a match, waiting for more to agree.";
        else if (r.blocks >= 8)
            status += L"\r\nNOT ALIGNED: the microphone does not hear this output. Is foobar2000 the one "
                      L"playing, through Parametric EQ, and loud enough at the microphone?";
        else if (r.blocks > 0)
            status += L"\r\nAligning: listening for the output in the microphone...";
        status += format(L"\r\nMeasured: %d of %d blocks (%.0f s)", r.matched, r.blocks,
                         r.matched * (double)paraeq_calib::kBlock / paraeq_calib::kRate);
        if (r.lagSec < 0.0 && r.blocks > 0 && r.lockedLagSec >= 0.0)
            status += L"; the last one was not - music too quiet, talking, or a pause?";
        else status += L".";
    } else if (r.blocks > 0) {
        status += format(L"\r\nStopped. Measured %d of %d blocks.", r.matched, r.blocks);
    }
    SetDlgItemTextW(dlg, IDC_CAL_STATUS, status.c_str());

    std::wstring result;
    if (r.ready() && r.sure) {
        const Peak & p = r.option[0];
        result = format(L"Suggested Reverb cut: %s, Q %.1f, %.1f dB - the room's main bump, %.1f dB tall.",
                        hz(p.frequency).c_str(), p.q, p.gainDb, p.heightDb);
        if (r.peaks > 1) {
            result += L"\r\nSmaller bumps:";
            for (int i = 1; i < r.peaks; ++i)
                result += format(L"%s %s +%.1f dB", i > 1 ? L"," : L"", hz(r.peak[i].frequency).c_str(), r.peak[i].heightDb);
        }
    } else if (r.ready()) {
        result = format(L"Not sure which bump is the room's main one: %d candidates, tallest first. "
                        L"Try each by ear - pick one, Apply, listen.", r.options);
    } else if (r.matched >= paraeq_calib::kMinBlocks && r.unsteady) {
        result = L"There may be a bump, but its height is not certain enough yet. Keep walking, or play louder.";
    } else if (r.matched >= paraeq_calib::kMinBlocks) {
        result = L"No bump between 200 Hz and 3 kHz stands out: this room needs no Reverb cut.";
    } else if (s.capturing) {
        const int need = (int)((paraeq_calib::kMinBlocks - r.matched) * (double)paraeq_calib::kBlock / paraeq_calib::kRate + 0.5);
        result = format(L"Keep walking: about %d s more of matched music before a suggestion.", need);
    }
    // How well it repeats, and whether more walking would change it.
    if (r.ready() && r.sure) {
        result += format(L"\r\nAnother walk should give the same within %.0f Hz and %.1f dB.",
                         paraeq_calib::repeatHz(r.option[0]), paraeq_calib::repeatDb(r.option[0]));
        if (s.capturing) result += r.settled() ? L" You can stop." : L" Keep walking to settle it.";
    }
    SetDlgItemTextW(dlg, IDC_CAL_RESULT, result.c_str());

    // The options list. Refilled only when it changes, keeping the user's
    // pick by position, so a choice is not lost every time a block lands.
    std::vector<std::wstring> items;
    if (r.ready())
        for (int i = 0; i < r.options; ++i)
            items.push_back(format(L"%d: %s, Q %.1f, %.1f dB", i + 1, hz(r.option[i].frequency).c_str(),
                                   r.option[i].q, r.option[i].gainDb));
    const HWND combo = GetDlgItem(dlg, IDC_CAL_CHOICE);
    if (items != st->choices) {
        int sel = (int)SendMessageW(combo, CB_GETCURSEL, 0, 0);
        SendMessageW(combo, CB_RESETCONTENT, 0, 0);
        for (size_t i = 0; i < items.size(); ++i) SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)items[i].c_str());
        if (sel < 0 || sel >= (int)items.size()) sel = 0;
        if (!items.empty()) SendMessageW(combo, CB_SETCURSEL, (WPARAM)sel, 0);
        st->choices.swap(items);
        InvalidateRect(GetDlgItem(dlg, IDC_CAL_PLOT), nullptr, FALSE);
    }
    EnableWindow(combo, r.ready());
    EnableWindow(GetDlgItem(dlg, IDC_CAL_APPLY), r.ready());
}

//! The option the list has selected, or null.
const Peak * chosen(HWND dlg, const cal_state * st)
{
    const Result & r = st->snap.result;
    if (!r.ready()) return nullptr;
    int sel = (int)SendDlgItemMessageW(dlg, IDC_CAL_CHOICE, CB_GETCURSEL, 0, 0);
    if (sel < 0 || sel >= r.options) sel = 0;
    return &r.option[sel];
}

// ---------------------------------------------------------------------------
// The plot
// ---------------------------------------------------------------------------

const double kPlotLoHz = paraeq_calib::kGridLoHz;
const double kPlotHiHz = paraeq_calib::kGridHiHz;
const double kPlotDb = 15.0;

void draw_plot(HWND dlg, const DRAWITEMSTRUCT * di, cal_state * st, HFONT font)
{
    const RECT & full = di->rcItem;
    const int w = full.right - full.left, h = full.bottom - full.top;
    if (w <= 0 || h <= 0) return;

    HDC dc = CreateCompatibleDC(di->hDC);
    HBITMAP bmp = CreateCompatibleBitmap(di->hDC, w, h);
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    HGDIOBJ oldFont = SelectObject(dc, font);

    const COLORREF bg = GetSysColor(COLOR_WINDOW);
    const COLORREF fg = GetSysColor(COLOR_WINDOWTEXT);
    const COLORREF grid = RGB((GetRValue(bg) * 3 + GetRValue(fg)) / 4,
                              (GetGValue(bg) * 3 + GetGValue(fg)) / 4,
                              (GetBValue(bg) * 3 + GetBValue(fg)) / 4);
    HBRUSH bgBrush = CreateSolidBrush(bg);
    RECT all = { 0, 0, w, h };
    FillRect(dc, &all, bgBrush);
    DeleteObject(bgBrush);
    SetBkMode(dc, TRANSPARENT);

    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    const int padL = tm.tmAveCharWidth * 5, padB = tm.tmHeight + 2, padT = 4, padR = 6;
    const RECT pr = { padL, padT, w - padR, h - padB };
    const int pw = pr.right - pr.left, ph = pr.bottom - pr.top;

    auto xOf = [&](double f) {
        return pr.left + (int)(pw * log(f / kPlotLoHz) / log(kPlotHiHz / kPlotLoHz) + 0.5);
    };
    auto yOf = [&](double db) {
        db = std::max(-kPlotDb, std::min(kPlotDb, db));
        return pr.top + (int)(ph * (kPlotDb - db) / (2.0 * kPlotDb) + 0.5);
    };

    // The band's range, shaded.
    {
        // A tenth of a blue over the background, which reads in light and
        // dark system colours alike.
        const COLORREF shade = RGB((GetRValue(bg) * 9 + 70) / 10,
                                   (GetGValue(bg) * 9 + 130) / 10,
                                   (GetBValue(bg) * 9 + 220) / 10);
        HBRUSH b = CreateSolidBrush(shade);
        RECT band = { xOf(paraeq_calib::kSearchLoHz), pr.top, xOf(paraeq_calib::kSearchHiHz), pr.bottom };
        FillRect(dc, &band, b);
        DeleteObject(b);
    }

    HPEN gridPen = CreatePen(PS_SOLID, 1, grid);
    HGDIOBJ oldPen = SelectObject(dc, gridPen);
    SetTextColor(dc, fg);
    const double ticks[] = { 100, 200, 300, 500, 1000, 2000, 3000 };
    for (double f : ticks) {
        const int x = xOf(f);
        MoveToEx(dc, x, pr.top, nullptr);
        LineTo(dc, x, pr.bottom);
        const wchar_t * label = f >= 1000 ? (f == 1000 ? L"1k" : f == 2000 ? L"2k" : L"3k")
                                          : (f == 100 ? L"100" : f == 200 ? L"200" : f == 300 ? L"300" : L"500");
        RECT tr = { x - 20, pr.bottom + 1, x + 20, h };
        DrawTextW(dc, label, -1, &tr, DT_CENTER | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    }
    for (int db = -10; db <= 10; db += 5) {
        const int y = yOf(db);
        MoveToEx(dc, pr.left, y, nullptr);
        LineTo(dc, pr.right, y);
        wchar_t t[16];
        wsprintfW(t, db > 0 ? L"+%d" : L"%d", db);
        RECT tr = { 0, y - tm.tmHeight / 2, pr.left - 3, y + tm.tmHeight };
        DrawTextW(dc, t, -1, &tr, DT_RIGHT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    }

    const Result & r = st->snap.result;
    const size_t n = r.frequency.size();
    if (n > 1) {
        auto curve = [&](COLORREF c, int width, const double * extra, const std::vector<double> & v) {
            HPEN pen = CreatePen(PS_SOLID, width, c);
            HGDIOBJ op = SelectObject(dc, pen);
            for (size_t i = 0; i < n; ++i) {
                const double db = v[i] + (extra ? extra[i] : 0.0);
                const int x = xOf(r.frequency[i]), y = yOf(db);
                if (i == 0) MoveToEx(dc, x, y, nullptr); else LineTo(dc, x, y);
            }
            SelectObject(dc, op);
            DeleteObject(pen);
        };

        curve(RGB(150, 150, 150), 1, nullptr, r.trendDb);
        if (const Peak * sel = chosen(dlg, st)) {
            // What the room would sound like with the selected option applied.
            const double fs = 48000.0;
            const paraeq::Biquad b = paraeq::design(paraeq::kPeaking, sel->frequency, sel->q, sel->gainDb, fs);
            std::vector<double> bell(n);
            for (size_t i = 0; i < n; ++i) bell[i] = paraeq::magnitudeDb(b, r.frequency[i], fs);
            curve(RGB(40, 160, 70), 1, bell.data(), r.responseDb);

            // Every option marked, the selected one solid.
            for (int k = 0; k < r.options; ++k) {
                const bool on = &r.option[k] == sel;
                HPEN mark = CreatePen(on ? PS_SOLID : PS_DOT, 1, RGB(200, 40, 40));
                HGDIOBJ op = SelectObject(dc, mark);
                const int x = xOf(r.option[k].frequency);
                MoveToEx(dc, x, pr.top, nullptr);
                LineTo(dc, x, pr.bottom);
                SelectObject(dc, op);
                DeleteObject(mark);
                wchar_t t[4];
                wsprintfW(t, L"%d", k + 1);
                RECT tr = { x + 2, pr.bottom - tm.tmHeight - 2, x + 30, pr.bottom };
                SetTextColor(dc, RGB(200, 40, 40));
                DrawTextW(dc, t, -1, &tr, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
            }
        }
        curve(RGB(30, 90, 200), 2, nullptr, r.responseDb);
    } else {
        // A line either side of the grid's 0 dB, which would strike one out.
        const int mid = (pr.top + pr.bottom) / 2;
        RECT above = { pr.left, mid - 3 - tm.tmHeight, pr.right, mid - 3 };
        RECT below = { pr.left, mid + 4, pr.right, mid + 4 + tm.tmHeight };
        SetTextColor(dc, grid);
        DrawTextW(dc, L"The room's response appears here", -1, &above, DT_CENTER | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
        DrawTextW(dc, L"after a few seconds of matched music.", -1, &below, DT_CENTER | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    }

    // Legend.
    {
        SetTextColor(dc, fg);
        const wchar_t * text = L"blue: room   grey: trend   green: with the cut";
        RECT tr = { pr.left + 4, pr.top + 2, pr.right - 4, pr.top + tm.tmHeight + 2 };
        DrawTextW(dc, text, -1, &tr, DT_RIGHT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    }

    HBRUSH frame = CreateSolidBrush(grid);
    RECT fr = pr;
    FrameRect(dc, &fr, frame);
    DeleteObject(frame);

    BitBlt(di->hDC, full.left, full.top, w, h, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldPen);
    DeleteObject(gridPen);
    SelectObject(dc, oldFont);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

// ---------------------------------------------------------------------------

INT_PTR CALLBACK cal_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    cal_state * st = (cal_state *)GetWindowLongPtr(dlg, GWLP_USERDATA);

    switch (msg) {
    case WM_INITDIALOG:
        st = (cal_state *)lp;
        SetWindowLongPtr(dlg, GWLP_USERDATA, (LONG_PTR)st);
        g_open = dlg;
        if (!st->modal) {
            modeless_dialog_manager::ptr api;
            if (modeless_dialog_manager::tryGet(api)) api->add(dlg);
        }
        st->bufferSec = output_buffer_sec();
        st->worker.reset(new Worker(st->bufferSec));
        CheckDlgButton(dlg, IDC_CAL_NOISE, remembered_ignore_noise() ? BST_CHECKED : BST_UNCHECKED);
        st->worker->setIgnoreNoise(remembered_ignore_noise());
        fill_devices(dlg, st);
        SendDlgItemMessageW(dlg, IDC_CAL_ADDRESS, EM_SETLIMITTEXT, 15, 0);
        // Unasked only for somebody who uses a phone.
        {
            const std::string last = remembered_device();
            if (is_phone(last)) find_phone(dlg, st, phone_address(last));
            else SetDlgItemTextW(dlg, IDC_CAL_FIND_STATUS, L"Start the app, then press Find phone.");
        }
        update_text(dlg, st);
        SetTimer(dlg, kTimer, 200, nullptr);
        return TRUE;

    case WM_TIMER:
        if (st && wp == kTimer && st->worker) {
            {
                std::vector<std::string> found;
                if (st->search.take(found)) {
                    list_phones(dlg, st, found);
                } else if (st->search.takeSlow()) {
                    // It goes on behind the box, for a phone that is asleep;
                    // Find phone then starts over, with what was typed.
                    show_address(dlg);
                    SetDlgItemTextW(dlg, IDC_CAL_FIND_STATUS, L"Not found yet, still looking. Or type its address.");
                    EnableWindow(GetDlgItem(dlg, IDC_CAL_FIND), TRUE);
                }
            }
            st->worker->snapshot(st->snap);
            if (st->running && !st->snap.capturing && !st->snap.error.empty()) set_running(dlg, st, false);
            update_text(dlg, st);
            if (st->snap.serial != st->drawnSerial) {
                st->drawnSerial = st->snap.serial;
                InvalidateRect(GetDlgItem(dlg, IDC_CAL_PLOT), nullptr, FALSE);
            }
            return TRUE;
        }
        break;

    case WM_DRAWITEM:
        if (st && wp == IDC_CAL_PLOT) {
            draw_plot(dlg, (const DRAWITEMSTRUCT *)lp, st, (HFONT)SendMessage(dlg, WM_GETFONT, 0, 0));
            return TRUE;
        }
        break;

    case WM_COMMAND:
        if (st == nullptr) break;
        switch (LOWORD(wp)) {
        case IDC_CAL_NOISE:
            if (HIWORD(wp) == BN_CLICKED) {
                const bool on = IsDlgButtonChecked(dlg, IDC_CAL_NOISE) == BST_CHECKED;
                remember_ignore_noise(on);
                st->worker->setIgnoreNoise(on);
                return TRUE;
            }
            break;

        case IDC_CAL_START:
            if (HIWORD(wp) == BN_CLICKED) {
                if (st->running) {
                    st->worker->stop();
                    set_running(dlg, st, false);
                } else {
                    const int sel = (int)SendDlgItemMessageW(dlg, IDC_CAL_DEVICE, CB_GETCURSEL, 0, 0);
                    if (sel < 0 || sel >= (int)st->devices.size()) return TRUE;
                    st->pickPhone = false;      // starting one is a choice too
                    remember_device(st->devices[(size_t)sel].id);
                    st->worker->start(st->devices[(size_t)sel].id);
                    set_running(dlg, st, true);
                }
                return TRUE;
            }
            break;
        case IDC_CAL_FIND:
            if (HIWORD(wp) == BN_CLICKED) {
                wchar_t text[32] = {};
                GetDlgItemTextW(dlg, IDC_CAL_ADDRESS, text, _countof(text));
                const std::string address = utf8(text);
                if (!address.empty() && !womic_capture::isAddress(address))
                    SetDlgItemTextW(dlg, IDC_CAL_FIND_STATUS, L"Type it like 192.168.1.20.");
                else
                    find_phone(dlg, st, address);
                return TRUE;
            }
            break;
        case IDC_CAL_ADDRESS:
            // Enter in the box is Find phone; anywhere else it is Start.
            if (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS) {
                SendMessageW(dlg, DM_SETDEFID, HIWORD(wp) == EN_SETFOCUS ? IDC_CAL_FIND : IDC_CAL_START, 0);
                return TRUE;
            }
            break;
        case IDC_CAL_DEVICE:
            // A choice made during the search is not overruled by it.
            if (HIWORD(wp) == CBN_SELCHANGE) { st->pickPhone = false; return TRUE; }
            break;
        case IDC_CAL_APPLY:
            if (HIWORD(wp) == BN_CLICKED) {
                if (const Peak * p = chosen(dlg, st)) st->apply(st->ctx, p->frequency, p->q, p->gainDb);
                return TRUE;
            }
            break;
        case IDC_CAL_CHOICE:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                InvalidateRect(GetDlgItem(dlg, IDC_CAL_PLOT), nullptr, FALSE);
                return TRUE;
            }
            break;
        case IDCANCEL:
            if (HIWORD(wp) == BN_CLICKED) { close_window(dlg, st); return TRUE; }
            break;
        }
        break;

    case WM_CLOSE:
        close_window(dlg, st);
        return TRUE;

    // Also when foobar2000 exits with the window open.
    case WM_DESTROY:
        if (st) {
            KillTimer(dlg, kTimer);
            st->worker.reset();     // joins the thread and closes the tap
            SetWindowLongPtr(dlg, GWLP_USERDATA, 0);
            g_open = nullptr;
            if (!st->modal) {
                modeless_dialog_manager::ptr api;
                if (modeless_dialog_manager::tryGet(api)) api->remove(dlg);
                delete st;
            }
        }
        return FALSE;
    }
    return FALSE;
}

} // anonymous namespace


void paraeq_calibrate_popup(HWND parent, paraeq_calibrate_apply apply, void * ctx, bool modal)
{
    if (g_open != nullptr) {
        SetForegroundWindow(g_open);
        return;
    }

    // The UI thread normally has COM already; this only makes sure of it for
    // the device list.
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    std::unique_ptr<cal_state> st(new cal_state);
    st->apply = apply;
    st->ctx = ctx;
    st->modal = modal;
    if (modal) {
        DialogBoxParam(core_api::get_my_instance(), MAKEINTRESOURCE(IDD_PARAEQ_CALIBRATE),
                       parent, cal_proc, (LPARAM)st.get());
    } else {
        const HWND wnd = CreateDialogParam(core_api::get_my_instance(), MAKEINTRESOURCE(IDD_PARAEQ_CALIBRATE),
                                           parent, cal_proc, (LPARAM)st.get());
        if (wnd != nullptr) {
            st.release();       // WM_DESTROY deletes it
            ShowWindow(wnd, SW_SHOW);
        }
    }

    if (SUCCEEDED(co)) CoUninitialize();
}

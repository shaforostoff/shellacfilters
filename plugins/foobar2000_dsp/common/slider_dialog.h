/* ========================================
 *  slider_dialog.h - the Windows configuration dialog of Declick and Dehum
 *
 *  A row per parameter - label, trackbar, readout - then checkboxes, Defaults,
 *  OK and Cancel. The component supplies a struct D of constants, all of them
 *  known to the compiler, which is what keeps this no larger than a dialog
 *  written out for one component:
 *
 *      using Params = ...;
 *      enum { kDialog = ..., kDefaults = ... };        // control ids
 *      static constexpr slider<Params> sliders[] = ...;
 *      static constexpr check<Params>  checks[] = ...;
 *      static Params parse(const dsp_preset &, bool * bypass);
 *      static void   make(const Params &, dsp_preset &, bool bypass);
 *
 *  The macOS counterpart is mac/slider_panel.h.
 *
 *  Plain Win32: no ATL, no WTL, no libPPUI, so the component builds from
 *  nothing but the foobar2000 SDK archive.
 *
 *  dsp_menu_window.h runs the same dialog from the View menu, not modal.
 *
 *  Include after stdafx.h, in one file of the component.
 * ======================================== */

#ifndef FOO_DSP_COMMON_SLIDER_DIALOG_H
#define FOO_DSP_COMMON_SLIDER_DIALOG_H

#include <stdio.h>
#include <string.h>

namespace slider_dialog {

//! One row, for the field `real` or, if that is NULL, `whole`. The trackbar
//! works in integer steps 0..steps and maps onto the parameter linearly from
//! `lo` to `hi`, or, with `octaves`, doubles from `lo` at every step.
//!
//! `offText` marks a slider whose bottom position means off or automatic
//! rather than `lo`: the parameter is 0 there, and the remaining steps cover
//! `lo` to `hi`. NULL if the row has no such position. `help` is the hover text.
//!
//! The row is greyed while the checkbox `needsId` is clear; 0 for never. Last,
//! so rows that leave it out get 0.
template <class Params>
struct slider {
    float Params::* real;
    int   Params::* whole;
    short           sliderId;
    short           labelId;
    short           valueId;
    short           steps;
    double          lo, hi;
    short           decimals;   // for the readout
    bool            octaves;
    const wchar_t * suffix;
    const wchar_t * offText;
    const wchar_t * help;
    short           needsId;
};

//! A checkbox, for `field`; NULL is the preset's bypass. Greyed while the
//! checkbox `needsId` is clear; 0 for never.
template <class Params>
struct check {
    bool Params::*  field;
    short           id;
    short           needsId;
    const wchar_t * help;
};

namespace detail {

template <class Params>
struct state {
    dsp_preset_edit_callback * callback;
    Params                     params;
    bool                       bypass;

    double get(const slider<Params> & r) const {
        return r.real ? (double)(params.*r.real) : (double)(params.*r.whole);
    }
    void set(const slider<Params> & r, double v) {
        if (r.real) params.*r.real = (float)v;
        else params.*r.whole = (int)(v + 0.5);
    }
    bool & flag(const check<Params> & c) { return c.field ? params.*c.field : bypass; }
};

template <class Params>
double pos_to_value(const slider<Params> & r, int pos) {
    if (r.octaves) return r.lo * (1 << pos);
    const int off = r.offText ? 1 : 0;
    if (pos < off) return 0.0;
    return r.lo + (r.hi - r.lo) * ((double)(pos - off) / (double)(r.steps - off));
}

template <class Params>
int value_to_pos(const slider<Params> & r, double v) {
    if (r.octaves) {
        int pos = 0;
        while (pos < r.steps && r.lo * (1 << pos) < v) ++pos;
        return pos;
    }
    const int off = r.offText ? 1 : 0;
    if (off && v <= 0.0) return 0;
    return off + (int)((v - r.lo) / (r.hi - r.lo) * (double)(r.steps - off) + 0.5);
}

template <class Params>
void refresh_label(HWND dlg, const slider<Params> & r, double v) {
    wchar_t text[48];
    if (r.offText && v <= 0.0) _snwprintf_s(text, _countof(text), _TRUNCATE, L"%s", r.offText);
    else _snwprintf_s(text, _countof(text), _TRUNCATE, L"%.*f%s", r.decimals, v, r.suffix);
    SetDlgItemTextW(dlg, r.valueId, text);
}

template <class D>
void refresh_enabled(HWND dlg) {
    for (const auto & r : D::sliders) {
        if (!r.needsId) continue;
        const BOOL on = IsDlgButtonChecked(dlg, r.needsId) == BST_CHECKED;
        EnableWindow(GetDlgItem(dlg, r.labelId), on);
        EnableWindow(GetDlgItem(dlg, r.sliderId), on);
        EnableWindow(GetDlgItem(dlg, r.valueId), on);
    }
    for (const auto & c : D::checks)
        if (c.needsId)
            EnableWindow(GetDlgItem(dlg, c.id), IsDlgButtonChecked(dlg, c.needsId) == BST_CHECKED);
}

template <class D>
void push_preset(const state<typename D::Params> * st) {
    dsp_preset_impl preset;
    D::make(st->params, preset, st->bypass);
    st->callback->on_preset_changed(preset);
}

template <class D>
void load_controls(HWND dlg, state<typename D::Params> * st) {
    for (const auto & r : D::sliders) {
        const double v = st->get(r);
        SendDlgItemMessage(dlg, r.sliderId, TBM_SETPOS, TRUE, (LPARAM)value_to_pos(r, v));
        refresh_label(dlg, r, v);
    }
    for (const auto & c : D::checks)
        CheckDlgButton(dlg, c.id, st->flag(c) ? BST_CHECKED : BST_UNCHECKED);
    refresh_enabled<D>(dlg);
}

//! TTF_SUBCLASS has the tooltip pick the mouse messages up itself: a modal
//! DialogBoxParam loop has nowhere to hang a TTM_RELAYEVENT forwarder.
inline void add_tooltip(HWND tips, HWND dlg, int id, const wchar_t * text) {
    const HWND control = GetDlgItem(dlg, id);
    if (control == NULL) return;

    TTTOOLINFOW ti;
    memset(&ti, 0, sizeof(ti));
    ti.cbSize   = TTTOOLINFOW_V2_SIZE;  // accepted by both comctl32 v5 and v6
    ti.uFlags   = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd     = dlg;
    ti.uId      = (UINT_PTR)control;
    ti.lpszText = (LPWSTR)text;
    SendMessage(tips, TTM_ADDTOOLW, 0, (LPARAM)&ti);
}

//! One tooltip control owned by the dialog, with the label, the slider and the
//! readout of a row all registered against that row's text, so the hint comes
//! up wherever on the row the pointer lands.
template <class D>
void create_tooltips(HWND dlg) {
    const HWND tips = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
                                      WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                                      CW_USEDEFAULT, CW_USEDEFAULT,
                                      CW_USEDEFAULT, CW_USEDEFAULT,
                                      dlg, NULL, core_api::get_my_instance(), NULL);
    if (tips == NULL) return;

    // Without a maximum width a tooltip is laid out on a single line, and these
    // run to several sentences. The pop-up timeout goes up to match: the
    // default takes the longest of them away before it can be read.
    SendMessage(tips, TTM_SETMAXTIPWIDTH, 0, 360);
    SendMessage(tips, TTM_SETDELAYTIME, TTDT_AUTOPOP, MAKELPARAM(30000, 0));

    for (const auto & r : D::sliders) {
        add_tooltip(tips, dlg, r.labelId, r.help);
        add_tooltip(tips, dlg, r.sliderId, r.help);
        add_tooltip(tips, dlg, r.valueId, r.help);
    }
    for (const auto & c : D::checks) add_tooltip(tips, dlg, c.id, c.help);
}

template <class D>
bool clicked(HWND dlg, state<typename D::Params> * st, int id) {
    if (id == IDOK || id == IDCANCEL) {
        EndDialog(dlg, id);
        return true;
    }
    if (id == D::kDefaults) {
        st->params = D::Params::defaults();
        st->bypass = false;
        load_controls<D>(dlg, st);
        push_preset<D>(st);
        return true;
    }
    for (const auto & c : D::checks) {
        if (c.id != id) continue;
        st->flag(c) = IsDlgButtonChecked(dlg, id) == BST_CHECKED;
        refresh_enabled<D>(dlg);
        push_preset<D>(st);
        return true;
    }
    return false;
}

template <class D>
INT_PTR CALLBACK proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    typedef state<typename D::Params> S;
    S * st = (S *)GetWindowLongPtr(dlg, GWLP_USERDATA);

    switch (msg) {
    case WM_INITDIALOG:
        st = (S *)lp;
        SetWindowLongPtr(dlg, GWLP_USERDATA, (LONG_PTR)st);
        for (const auto & r : D::sliders) {
            SendDlgItemMessage(dlg, r.sliderId, TBM_SETRANGE, FALSE, MAKELPARAM(0, r.steps));
            SendDlgItemMessage(dlg, r.sliderId, TBM_SETPAGESIZE, 0,
                               (LPARAM)(r.steps > 20 ? r.steps / 20 : 1));
            SendDlgItemMessage(dlg, r.sliderId, TBM_SETLINESIZE, 0, 1);
        }
        load_controls<D>(dlg, st);
        create_tooltips<D>(dlg);
        return TRUE;

    case WM_HSCROLL: {
        if (st == NULL || lp == 0) break;
        const int id = GetDlgCtrlID((HWND)lp);
        for (const auto & r : D::sliders) {
            if (r.sliderId != id) continue;
            const double old = st->get(r);
            st->set(r, pos_to_value(r, (int)SendMessage((HWND)lp, TBM_GETPOS, 0, 0)));
            if (st->get(r) != old) {
                refresh_label(dlg, r, st->get(r));
                push_preset<D>(st);
            }
            break;
        }
        return TRUE;
    }

    case WM_COMMAND:
        if (st != NULL && HIWORD(wp) == BN_CLICKED && clicked<D>(dlg, st, LOWORD(wp))) return TRUE;
        break;

    case WM_CLOSE:
        EndDialog(dlg, IDCANCEL);
        return TRUE;
    }
    return FALSE;
}

} // namespace detail

inline void init_controls() {
    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_BAR_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);
}

//! Runs the dialog, modal. Every change goes to `callback` as it is made;
//! anything but OK puts `data` back. Main thread only.
template <class D>
void run(const dsp_preset & data, HWND parent, dsp_preset_edit_callback & callback) {
    init_controls();

    detail::state<typename D::Params> st;
    st.callback = &callback;
    st.bypass = false;
    st.params = D::parse(data, &st.bypass);

    const INT_PTR result = DialogBoxParam(core_api::get_my_instance(), MAKEINTRESOURCE(D::kDialog),
                                          parent, detail::proc<D>, (LPARAM)&st);
    if (result != IDOK) callback.on_preset_changed(data);
}

} // namespace slider_dialog

#endif // FOO_DSP_COMMON_SLIDER_DIALOG_H

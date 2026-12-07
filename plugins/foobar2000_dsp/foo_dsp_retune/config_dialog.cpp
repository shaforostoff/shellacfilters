/* ========================================
 *  foo_dsp_retune - configuration dialog
 *
 *  What Preferences -> DSP -> Configure opens: the speed control from
 *  retune_panel over a placeholder, with its "Retune based on tags"
 *  checkbox, a line of help, and Defaults, OK and Cancel. The UI element in ui_element.cpp is the same control with a
 *  different host.
 * ======================================== */

#include "stdafx.h"

#include "retune_panel.h"
#include "retune_preset.h"
#include "resource.h"

#include <memory>

using retune::Params;

namespace {

class dialog_host : public retune_panel::Host {
public:
    dialog_host(dsp_preset_edit_callback & callback, HWND dlg, const Params & initial)
        : m_callback(callback), m_dlg(dlg), m_params(initial) {}

    void panelChanged(float percent) override {
        // The stop and start times ride along unchanged; the panel has no
        // say over them here.
        m_params.percent = percent;
        push();
    }

    //! Here the checkbox is only the setting: the speed stays where it is,
    //! and the next track starts at its tag's.
    bool panelOffersTags() override { return true; }
    bool panelFromTags() override { return m_params.fromTags; }
    void panelSetFromTags(bool on) override {
        m_params.fromTags = on;
        push();
    }

    //! Defaults: 0 % and the checkbox clear; the ramp times stay.
    void defaults() {
        m_params.percent = Params::defaults().percent;
        m_params.fromTags = Params::defaults().fromTags;
        push();
    }

    //! The dialog's font; colours are left to the system, as a modal dialog's
    //! are.
    HFONT panelFont() override {
        return (HFONT)SendMessage(m_dlg, WM_GETFONT, 0, 0);
    }

private:
    void push() {
        dsp_preset_impl preset;
        retune_preset::make(m_params, preset);
        m_callback.on_preset_changed(preset);
    }

    dsp_preset_edit_callback & m_callback;
    HWND                       m_dlg;
    Params                     m_params;
};

struct dialog_state {
    dsp_preset_edit_callback *          callback;
    Params                              params;
    std::unique_ptr<dialog_host>        host;
    std::unique_ptr<retune_panel::Panel> panel;
};

bool build_panel(HWND dlg, dialog_state * st) {
    const HWND placeholder = GetDlgItem(dlg, IDC_SLIDER_PLACEHOLDER);
    if (placeholder == NULL) return false;

    RECT rc;
    GetWindowRect(placeholder, &rc);
    MapWindowPoints(NULL, dlg, (POINT *)&rc, 2);
    ShowWindow(placeholder, SW_HIDE);

    st->host.reset(new dialog_host(*st->callback, dlg, st->params));
    st->panel.reset(new retune_panel::Panel(*st->host));
    if (st->panel->create(dlg, rc, IDC_SLIDER, st->params.percent) == NULL) {
        st->panel.reset();
        st->host.reset();
        return false;
    }
    // Ahead of the help text in the tab order, right after the placeholder.
    SetWindowPos(st->panel->wnd(), placeholder, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return true;
}

INT_PTR CALLBACK dialog_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    dialog_state * st = (dialog_state *)GetWindowLongPtr(dlg, GWLP_USERDATA);

    switch (msg) {
    case WM_INITDIALOG:
        st = (dialog_state *)lp;
        SetWindowLongPtr(dlg, GWLP_USERDATA, (LONG_PTR)st);
        if (build_panel(dlg, st) && st->panel->wnd() != NULL) {
            SetFocus(st->panel->wnd());
            return FALSE;
        }
        return TRUE;

    case WM_COMMAND:
        if (st == NULL) break;
        switch (LOWORD(wp)) {
        case IDC_DEFAULTS:
            if (HIWORD(wp) == BN_CLICKED && st->panel) {
                st->panel->setPercent(Params::defaults().percent);
                st->host->defaults();
                st->panel->refreshFromTags();
                SetFocus(st->panel->wnd());
                return TRUE;
            }
            break;
        case IDOK:
            if (HIWORD(wp) == BN_CLICKED) {
                // A value still being typed counts: leaving the field commits it.
                if (st->panel) { SetFocus(GetDlgItem(dlg, IDOK)); st->panel->flushPush(); }
                EndDialog(dlg, IDOK);
                return TRUE;
            }
            break;
        case IDCANCEL:
            if (HIWORD(wp) == BN_CLICKED) { EndDialog(dlg, IDCANCEL); return TRUE; }
            break;
        }
        break;

    case WM_CLOSE:
        EndDialog(dlg, IDCANCEL);
        return TRUE;

    case WM_DESTROY:
        if (st != NULL) { st->panel.reset(); st->host.reset(); }
        return FALSE;
    }
    return FALSE;
}

} // anonymous namespace

void retune_config_popup(const dsp_preset & data, HWND parent,
                         dsp_preset_edit_callback & callback)
{
    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    dialog_state st;
    st.callback = &callback;
    st.params = retune_preset::parse(data);

    const INT_PTR result = DialogBoxParam(core_api::get_my_instance(),
                                          MAKEINTRESOURCE(IDD_RETUNE),
                                          parent, dialog_proc, (LPARAM)&st);
    if (result != IDOK) callback.on_preset_changed(data);
}

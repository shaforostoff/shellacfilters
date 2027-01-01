/* ========================================
 *  dsp_menu_window.h - View > DSP opens the slider dialog on the live chain
 *
 *  The dialog of slider_dialog.h, not modal, so the record can be changed while
 *  it is up. It edits the DSP chain directly, as ParaEQ's and Retune's elements
 *  do. Besides what slider_dialog.h asks for, D supplies
 *
 *      static GUID guid();                  // of the DSP
 *      static GUID commandGuid();           // of the menu command
 *      static const char * name();
 *      static const char * description();
 *
 *  and the component declares Command<D> and ChainWatch<D> factories.
 *
 *  Windows only. Include after stdafx.h. Main thread only, which is where menu
 *  commands, dialogs and dsp_config_callback all live.
 * ======================================== */

#ifndef FOO_DSP_COMMON_DSP_MENU_WINDOW_H
#define FOO_DSP_COMMON_DSP_MENU_WINDOW_H

#include "dsp_chain.h"
#include "slider_dialog.h"

namespace dsp_menu_window {

template <class D>
class Window : private dsp_preset_edit_callback {
public:
    //! Opens the window, or brings the one that is open to the front.
    static void show() {
        if (s_open != NULL) {
            SetForegroundWindow(s_open->m_wnd);
            return;
        }
        slider_dialog::init_controls();
        s_open = new Window;
        const HWND wnd = CreateDialogParam(core_api::get_my_instance(), MAKEINTRESOURCE(D::kDialog),
                                           core_api::get_main_window(), proc,
                                           (LPARAM)&s_open->m_state);
        if (wnd != NULL) {
            ShowWindow(wnd, SW_SHOW);
        } else {
            delete s_open;
            s_open = NULL;
        }
    }

    //! Reads what arrived rather than asking dsp_config_manager again: the
    //! callback is not a place to touch the DSP settings.
    static void chainChanged(const dsp_chain_config & chain) {
        Window * const w = s_open;
        if (w == NULL) return;
        for (t_size i = 0; i < chain.get_count(); ++i) {
            const dsp_preset & item = chain.get_item(i);
            if (item.get_owner() != D::guid()) continue;
            dsp_preset_impl shown;
            D::make(w->m_state.params, shown, w->m_state.bypass);
            if (shown == item) return;      // this window's own edit
            // Somebody else's: show it, and have Cancel go back to it.
            w->m_before = item;
            w->m_wasInChain = true;
            w->m_state.params = D::parse(item, &w->m_state.bypass);
            slider_dialog::detail::load_controls<D>(w->m_wnd, &w->m_state);
            return;
        }
        w->m_wasInChain = false;            // taken out; Cancel leaves it out
    }

private:
    Window() {
        m_wasInChain = dsp_chain::query(D::guid(), m_before);
        if (!m_wasInChain) D::make(D::Params::defaults(), m_before, false);
        m_state.callback = this;
        m_state.bypass = false;
        m_state.params = D::parse(m_before, &m_state.bypass);
    }

    //! Declick and Dehum go ahead of whatever shapes the sound: the repair
    //! wants the transfer as it is on the disc.
    void on_preset_changed(const dsp_preset & preset) override {
        dsp_chain::write(preset, true, dsp_config_manager::default_insert_first);
    }

    void close(bool keep) {
        if (keep) slider_dialog::detail::push_preset<D>(&m_state);  // in case nothing was moved
        else if (m_wasInChain) dsp_chain::write(m_before, false);
        else dsp_chain::remove(D::guid());
        DestroyWindow(m_wnd);
    }

    static INT_PTR CALLBACK proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_INITDIALOG: {
            s_open->m_wnd = dlg;
            modeless_dialog_manager::ptr api;
            if (modeless_dialog_manager::tryGet(api)) api->add(dlg);
            break;
        }
        // Before the shared procedure, whose EndDialog is for a modal one.
        case WM_COMMAND:
            if (s_open == NULL || HIWORD(wp) != BN_CLICKED) break;
            if (LOWORD(wp) != IDOK && LOWORD(wp) != IDCANCEL) break;
            s_open->close(LOWORD(wp) == IDOK);
            return TRUE;
        case WM_CLOSE:
            if (s_open != NULL) s_open->close(false);
            return TRUE;
        // Also when foobar2000 exits with the window open: the edits stay.
        case WM_DESTROY: {
            modeless_dialog_manager::ptr api;
            if (modeless_dialog_manager::tryGet(api)) api->remove(dlg);
            SetWindowLongPtr(dlg, GWLP_USERDATA, 0);
            delete s_open;
            s_open = NULL;
            return TRUE;
        }
        }
        return slider_dialog::detail::proc<D>(dlg, msg, wp, lp);
    }

    slider_dialog::detail::state<typename D::Params> m_state;
    dsp_preset_impl m_before;       //!< what Cancel puts back
    bool            m_wasInChain;
    HWND            m_wnd = NULL;
    static Window * s_open;
};

template <class D>
Window<D> * Window<D>::s_open = NULL;

template <class D>
class Command : public mainmenu_commands {
public:
    t_uint32 get_command_count() override { return 1; }
    GUID get_command(t_uint32) override { return D::commandGuid(); }
    void get_name(t_uint32, pfc::string_base & out) override { out = D::name(); }
    bool get_description(t_uint32, pfc::string_base & out) override {
        out = D::description();
        return true;
    }
    GUID get_parent() override { return mainmenu_groups::view_dsp; }
    void execute(t_uint32, ctx_t) override { Window<D>::show(); }
};

template <class D>
class ChainWatch : public dsp_config_callback {
public:
    void on_core_settings_change(const dsp_chain_config & chain) override {
        Window<D>::chainChanged(chain);
    }
};

} // namespace dsp_menu_window

#endif // FOO_DSP_COMMON_DSP_MENU_WINDOW_H

/* ========================================
 *  dsp_element.h - a Default UI element that edits a DSP in the live chain
 *
 *  What ParaEQ's and Retune's elements have in common; see the top of
 *  foo_dsp_paraeq/ui_element.cpp for the design. A component derives its
 *  instance from Instance<Self, Params> and declares Element<Self> and
 *  ChainWatch<Self> factories. Self supplies
 *
 *      static GUID  elementGuid();         // of the element in a saved layout
 *      static const Info & info();
 *      static GUID  dspGuid();
 *      static Params parsePreset(const dsp_preset &);
 *      void initialize_window(HWND parent);
 *      void onChainChanged(const Params &, bool engaged);
 *      void onNotify(bool theme);          // else the layout edit mode changed
 *
 *  Windows only. Include after stdafx.h. Main thread only, which is where
 *  ui_element_instance, dsp_config_callback and play_callback all live, so
 *  the list of live elements has no lock.
 * ======================================== */

#ifndef FOO_DSP_COMMON_DSP_ELEMENT_H
#define FOO_DSP_COMMON_DSP_ELEMENT_H

namespace dsp_element {

struct Info {
    const char * name;
    const char * description;
    int          minWidth, minHeight;       //!< at 96 dpi
    int          popupWidth, popupHeight;
};

template <class Self, class Params>
class Instance : public ui_element_instance {
public:
    explicit Instance(ui_element_instance_callback_ptr cb) : m_callback(cb) {}

    typedef Params params_type;

    //! Tells every live element.
    template <class Fn>
    static void each(Fn fn) {
        for (Instance * e = s_live; e != NULL; e = e->m_next) fn(*static_cast<Self *>(e));
    }

    static bool anyLive() { return s_live != NULL; }

    static bool bump() {
        if (s_live == NULL) return false;
        const HWND wnd = static_cast<Self *>(s_live)->Self::get_wnd();
        if (wnd != NULL) SetFocus(wnd);
        return true;
    }

    // -- ui_element_instance -------------------------------------------------

    //! Nothing to store: the element holds no setting of its own.
    void set_configuration(ui_element_config::ptr) override {}
    ui_element_config::ptr get_configuration() override {
        return ui_element_config::g_create_empty(Self::elementGuid());
    }

    GUID get_guid() override { return Self::elementGuid(); }
    GUID get_subclass() override { return ui_element_subclass_dsp; }

    ui_element_min_max_info get_min_max_info() override {
        const HDC dc = GetDC(NULL);
        const int dpi = dc != NULL ? GetDeviceCaps(dc, LOGPIXELSY) : 96;
        if (dc != NULL) ReleaseDC(NULL, dc);
        ui_element_min_max_info info;
        info.m_min_width  = (t_uint32)MulDiv(Self::info().minWidth, dpi, 96);
        info.m_min_height = (t_uint32)MulDiv(Self::info().minHeight, dpi, 96);
        return info;
    }

    void notify(const GUID & what, t_size, const void *, t_size) override {
        const bool theme = what == ui_element_notify_colors_changed
                        || what == ui_element_notify_font_changed;
        if (theme || what == ui_element_notify_edit_mode_changed)
            static_cast<Self *>(this)->onNotify(theme);
    }

protected:
    //! Once the window exists: from here on the element is told of changes.
    void nowLive() {
        m_next = s_live;
        s_live = this;
    }

    //! First thing in Self's destructor: its window can still write a pending
    //! edit to the chain as it goes, and must not hear of it.
    void noLongerLive() {
        for (Instance ** p = &s_live; *p != NULL; p = &(*p)->m_next) {
            if (*p == this) { *p = m_next; break; }
        }
    }

    //! The control names the three colours it wants in its own enum, which has
    //! the same three names in both; the SDK's GUIDs stay on this side.
    template <class Color>
    bool queryColor(Color what, COLORREF & out) {
        if (!m_callback.is_valid()) return false;
        const GUID & which = what == Color::kColorText      ? ui_color_text
                           : what == Color::kColorSelection ? ui_color_selection
                                                            : ui_color_background;
        t_ui_color col = 0;
        if (!m_callback->query_color(which, col)) return false;
        out = (COLORREF)col;
        return true;
    }

    HFONT queryFont() {
        return m_callback.is_valid() ? (HFONT)m_callback->query_font_ex(ui_font_default) : NULL;
    }

    bool layoutEditMode() {
        return m_callback.is_valid() && m_callback->is_edit_mode_enabled();
    }

    Params m_params = Params::defaults();
    bool   m_engaged = false;      //!< the DSP is in the chain

private:
    ui_element_instance_callback_ptr m_callback;
    Instance *                       m_next = NULL;
    static Instance *                s_live;    //!< the newest, linked by m_next
};

template <class Self, class Params>
Instance<Self, Params> * Instance<Self, Params>::s_live = NULL;

template <class T>
class Element : public ui_element_v2 {
public:
    GUID get_guid() override { return T::elementGuid(); }
    GUID get_subclass() override { return ui_element_subclass_dsp; }
    void get_name(pfc::string_base & out) override { out = T::info().name; }
    bool get_description(pfc::string_base & out) override {
        out = T::info().description;
        return true;
    }

    //! The window is made after the constructor, because a service_impl_t is
    //! not fully built until its constructor has returned.
    ui_element_instance_ptr instantiate(fb2k::hwnd_t parent, ui_element_config::ptr,
                                        ui_element_instance_callback_ptr cb) override {
        service_ptr_t<T> item = new service_impl_t<T>(cb);
        item->initialize_window(parent);
        return item;
    }

    ui_element_config::ptr get_default_configuration() override {
        return ui_element_config::g_create_empty(T::elementGuid());
    }

    //! Not a container.
    ui_element_children_enumerator_ptr enumerate_children(ui_element_config::ptr) override {
        return NULL;
    }

    //! A menu command in View, and bump() to bring an existing panel forward
    //! rather than opening a second window onto the same DSP.
    t_uint32 get_flags() override { return KFlagHavePopupCommand | KFlagSupportsBump; }
    bool bump() override { return T::bump(); }

    bool get_popup_specs(ui_size & defSize, pfc::string_base & title) override {
        defSize.cx = T::info().popupWidth;
        defSize.cy = T::info().popupHeight;
        title = T::info().name;
        return true;
    }
};

//! Keeps every panel level with the chain, whoever changed it.
template <class T>
class ChainWatch : public dsp_config_callback {
public:
    //! Read straight out of what arrived rather than asking dsp_config_manager
    //! again: the callback is explicitly not a place to touch the DSP settings.
    void on_core_settings_change(const dsp_chain_config & chain) override {
        if (!T::anyLive()) return;
        typename T::params_type p = T::params_type::defaults();
        bool engaged = false;
        for (t_size i = 0; i < chain.get_count() && !engaged; ++i) {
            const dsp_preset & item = chain.get_item(i);
            if (item.get_owner() != T::dspGuid()) continue;
            p = T::parsePreset(item);
            engaged = true;
        }
        T::each([&](T & e) { e.onChainChanged(p, engaged); });
    }
};

} // namespace dsp_element

#endif // FOO_DSP_COMMON_DSP_ELEMENT_H

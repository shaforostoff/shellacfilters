/* ========================================
 *  foo_dsp_retune - the Default UI element
 *
 *  The speed control in the main window: Enable layout editing mode, Add new
 *  UI element -> DSP -> Retune. It is ParaEQ's element in miniature and makes
 *  the same three decisions, for the same reasons (see the top of
 *  foo_dsp_paraeq/ui_element.cpp):
 *
 *  1. It holds no setting of its own. It reads and writes the live DSP chain,
 *     so two copies show one speed and agree with the Preferences dialog.
 *  2. Copies stay level through the chain: a dsp_config_callback tells each
 *     of them whenever it changes, whoever changed it.
 *  3. When Retune is not in the chain the control is drawn dimmed with a
 *     button that puts it there; a move made meanwhile is kept for that.
 *
 *  The playing track's KEY and TUNING, as foo_rubato writes them, become the
 *  two buttons onto the nearest key below and above (retune::keySteps). The
 *  key is read from KEY first, then the container's key slot (INITIALKEY, or
 *  INITIAL KEY - an mp3's TKEY). Both must be there; otherwise no buttons.
 *  The keys are at A=440, or at A=435 where the recording year (ORIGINALDATE
 *  first, then DATE) makes that the likelier, by foo_rubato's own era table.
 *
 *  Each new track starts at 0 %: the speed is put back when one begins. With
 *  "Retune based on tags" ticked it starts at the speed in its RETUNE tag
 *  instead, as foo_rubato writes it ("-3.95% to A=440 (key Ab to G)"), unless
 *  that is under 1 % either way. Ticking it applies the playing track's tag
 *  at once.
 * ======================================== */

#include "stdafx.h"

#include "retune_panel.h"
#include "retune_preset.h"

#include <vector>

using retune::Params;

namespace {

class retune_element_instance;

//! Identity of the element in a saved layout; not the DSP's.
GUID element_guid() {
    // {E3CF6372-2587-41D4-B82D-0B14DFBFF046}
    static const GUID g =
        { 0xe3cf6372, 0x2587, 0x41d4, { 0xb8, 0x2d, 0x0b, 0x14, 0xdf, 0xbf, 0xf0, 0x46 } };
    return g;
}

//! Every live element. Main thread only.
std::vector<retune_element_instance *> g_live;

//! The settings onto the nearest key either way for a track, from its tags.
bool key_steps_of(const metadb_handle_ptr & track, retune::KeyStep & down, retune::KeyStep & up) {
    if (!track.is_valid()) return false;
    metadb_info_container::ptr info;
    if (!track->get_info_ref(info) || !info.is_valid()) return false;
    const file_info & fi = info->info();

    double tuning = 0.0;
    if (!retune::parseTuning(fi.meta_get("TUNING", 0), tuning)) return false;

    // The year says which A the keys are at, as foo_rubato decides it: the
    // original date first, being when the side was cut, not reissued.
    int year = 0;
    static const char * const dateFields[] =
        { "ORIGINALDATE", "ORIGINAL DATE", "ORIGINALYEAR", "DATE", "YEAR" };
    for (const char * field : dateFields) {
        year = retune::yearOfTag(fi.meta_get(field, 0));
        if (year) break;
    }
    const bool a435 = retune::eraA435(tuning, year);

    static const char * const keyFields[] = { "KEY", "INITIALKEY", "INITIAL KEY" };
    for (const char * field : keyFields) {
        int root = 0;
        bool minor = false;
        if (retune::parseKey(fi.meta_get(field, 0), root, minor))
            return retune::keySteps(root, minor, tuning, up, down, a435);
    }
    return false;
}

//! The track playing now (or paused), if any.
metadb_handle_ptr now_playing() {
    metadb_handle_ptr track;
    if (!playback_control::get()->get_now_playing(track)) track.release();
    return track;
}

class retune_element_instance : public ui_element_instance,
                                public retune_panel::Host {
public:
    retune_element_instance(ui_element_config::ptr, ui_element_instance_callback_ptr cb)
        : m_callback(cb), m_panel(*this)
    {
        m_engaged = retune_preset::core_read(m_params);
    }

    void initialize_window(HWND parent) {
        RECT rc = { 0, 0, 0, 0 };
        m_panel.create(parent, rc, 0, m_params.percent);
        g_live.push_back(this);
        onTrack(now_playing());
    }

    ~retune_element_instance() {
        for (size_t i = 0; i < g_live.size(); ++i) {
            if (g_live[i] == this) { g_live.erase(g_live.begin() + i); break; }
        }
    }

    // -- ui_element_instance -------------------------------------------------

    fb2k::hwnd_t get_wnd() override { return m_panel.wnd(); }

    void set_configuration(ui_element_config::ptr) override {}
    ui_element_config::ptr get_configuration() override {
        return ui_element_config::g_create_empty(get_guid());
    }

    GUID get_guid() override { return element_guid(); }
    GUID get_subclass() override { return ui_element_subclass_dsp; }

    ui_element_min_max_info get_min_max_info() override {
        int dpi = 96;
        const HDC dc = GetDC(NULL);
        if (dc) {
            const int y = GetDeviceCaps(dc, LOGPIXELSY);
            if (y > 0) dpi = y;
            ReleaseDC(NULL, dc);
        }
        ui_element_min_max_info info;
        info.m_min_width  = (t_uint32)MulDiv(200, dpi, 96);
        // Room for the fields with the key buttons under them.
        info.m_min_height = (t_uint32)MulDiv(58,  dpi, 96);
        return info;
    }

    void notify(const GUID & what, t_size, const void *, t_size) override {
        if (what == ui_element_notify_colors_changed ||
            what == ui_element_notify_font_changed)
        {
            m_panel.refreshTheme();
        } else if (what == ui_element_notify_edit_mode_changed) {
            m_panel.refreshEditMode();
        }
    }

    // -- retune_panel::Host --------------------------------------------------

    void panelChanged(float percent) override {
        m_params.percent = percent;
        m_params.sanitize();
        // Not inserted: a move on a Retune that is out of the chain is kept
        // for when the button puts it back.
        retune_preset::core_write(m_params, false);
    }

    bool panelEngaged() override { return m_engaged; }

    void panelEngage() override {
        m_params.percent = m_panel.percent();
        retune_preset::core_write(m_params, true);
        m_engaged = true;
    }

    bool panelCanRemove() override { return true; }

    void panelRemove() override {
        retune_preset::core_remove();
        m_engaged = false;
    }

    bool panelColor(retune_panel::Color what, COLORREF & out) override {
        if (!m_callback.is_valid()) return false;
        GUID which;
        switch (what) {
            case retune_panel::kColorBackground: which = ui_color_background; break;
            case retune_panel::kColorText:       which = ui_color_text;       break;
            case retune_panel::kColorSelection:  which = ui_color_selection;  break;
            default: return false;
        }
        t_ui_color col = 0;
        if (!m_callback->query_color(which, col)) return false;
        out = (COLORREF)col;
        return true;
    }

    HFONT panelFont() override {
        if (!m_callback.is_valid()) return NULL;
        return (HFONT)m_callback->query_font_ex(ui_font_default);
    }

    bool panelLayoutEditMode() override {
        return m_callback.is_valid() && m_callback->is_edit_mode_enabled();
    }

    bool panelTransport() override { return true; }

    bool panelOffersTags() override { return true; }
    bool panelFromTags() override { return m_params.fromTags; }

    //! On: the playing track goes to its tag's speed now, as a new one would.
    //! Off: the speed stays where it is, and the next track starts at 0 %.
    void panelSetFromTags(bool on) override {
        m_params.percent = m_panel.percent();
        m_params.fromTags = on;
        if (on) m_params.percent = retune_preset::startPercent(now_playing(), true);
        m_params.sanitize();
        m_panel.setPercent(m_params.percent);
        retune_preset::core_write(m_params, false);
    }

    void panelRampTimes(float & stopSeconds, float & startSeconds) override {
        stopSeconds = m_params.stopSeconds;
        startSeconds = m_params.startSeconds;
    }

    //! Into the chain like any other move, and kept for later when Retune is
    //! not in it.
    void panelSetRampTimes(float stopSeconds, float startSeconds) override {
        m_params.percent = m_panel.percent();
        m_params.stopSeconds = stopSeconds;
        m_params.startSeconds = startSeconds;
        m_params.sanitize();
        retune_preset::core_write(m_params, false);
    }

    // -- told from outside ---------------------------------------------------

    void onChainChanged(const Params & p, bool engaged) {
        m_engaged = engaged;
        if (engaged) {
            m_params = p;
            m_panel.setPercent(p.percent);
        }
        m_panel.refreshEngaged();
        m_panel.refreshFromTags();
    }

    //! A new track playing, its tags edited, or playback stopped (null).
    void onTrack(const metadb_handle_ptr & track) {
        retune::KeyStep down, up;
        const bool have = key_steps_of(track, down, up);
        m_panel.setKeySteps(have, down, up);
    }

    void bumpFocus() {
        if (m_panel.wnd()) SetFocus(m_panel.wnd());
    }

private:
    ui_element_instance_callback_ptr m_callback;
    retune_panel::Panel              m_panel;
    Params                           m_params = Params::defaults();
    bool                             m_engaged = false;
};

class retune_element : public ui_element_v2 {
public:
    GUID get_guid() override { return element_guid(); }
    GUID get_subclass() override { return ui_element_subclass_dsp; }
    void get_name(pfc::string_base & out) override { out = "Retune"; }

    bool get_description(pfc::string_base & out) override {
        out = "Speed control for the Retune DSP: speed and pitch together, as a "
              "turntable running fast or slow, in per cent and cents. Edits the DSP "
              "chain directly, so it shows and changes the same setting as "
              "Preferences / Playback / DSP Manager.";
        return true;
    }

    ui_element_instance_ptr instantiate(fb2k::hwnd_t parent,
                                        ui_element_config::ptr cfg,
                                        ui_element_instance_callback_ptr cb) override
    {
        service_ptr_t<retune_element_instance> item =
            new service_impl_t<retune_element_instance>(cfg, cb);
        item->initialize_window(parent);
        return item;
    }

    ui_element_config::ptr get_default_configuration() override {
        return ui_element_config::g_create_empty(get_guid());
    }

    ui_element_children_enumerator_ptr enumerate_children(ui_element_config::ptr) override {
        return NULL;
    }

    t_uint32 get_flags() override { return KFlagHavePopupCommand | KFlagSupportsBump; }

    bool bump() override {
        if (g_live.empty()) return false;
        g_live.back()->bumpFocus();
        return true;
    }

    bool get_popup_specs(ui_size & defSize, pfc::string_base & title) override {
        defSize.cx = 420;
        defSize.cy = 72;
        title = "Retune";
        return true;
    }
};

static service_factory_single_t<retune_element> g_retune_element_factory;

class retune_chain_watch : public dsp_config_callback {
public:
    void on_core_settings_change(const dsp_chain_config & chain) override {
        if (g_live.empty()) return;
        Params p = Params::defaults();
        bool engaged = false;
        for (t_size i = 0; i < chain.get_count(); ++i) {
            if (chain.get_item(i).get_owner() == retune_preset::guid()) {
                p = retune_preset::parse(chain.get_item(i));
                engaged = true;
                break;
            }
        }
        std::vector<retune_element_instance *> live = g_live;
        for (size_t i = 0; i < live.size(); ++i) live[i]->onChainChanged(p, engaged);
    }
};

static service_factory_single_t<retune_chain_watch> g_retune_chain_watch_factory;

//! The track whose key the buttons are for: each new one, tags edited while
//! it plays, and none once playback stops for good.
class retune_key_watch : public play_callback_static {
public:
    unsigned get_flags() override {
        return flag_on_playback_starting | flag_on_playback_new_track | flag_on_playback_stop
             | flag_on_playback_edited;
    }

    //! Playback started anew: its first track is a new one, even the last
    //! track played again.
    void on_playback_starting(play_control::t_track_command, bool) override {
        retune_preset::setLastTrack(metadb_handle_ptr());
    }

    void on_playback_new_track(metadb_handle_ptr track) override {
        retune_preset::setLastTrack(track);
        start_speed(track);
        tell(track);
    }
    void on_playback_edited(metadb_handle_ptr track) override { tell(track); }
    void on_playback_stop(play_control::t_stop_reason reason) override {
        // Another track starting is followed by its new_track; keep the
        // buttons meanwhile rather than flicker them.
        if (reason != play_control::stop_reason_starting_another) tell(metadb_handle_ptr());
    }

    void on_playback_seek(double) override {}
    void on_playback_pause(bool) override {}
    void on_playback_dynamic_info(const file_info &) override {}
    void on_playback_dynamic_info_track(const file_info &) override {}
    void on_playback_time(double) override {}
    void on_volume_change(float) override {}

private:
    //! Each track starts at its own speed - 0 %, or its RETUNE tag's with
    //! Retune based on tags on: a setting made for the last one's key is not
    //! this one's. The DSP has started it there already; this is the setting
    //! catching up. Only the speed; the ramp times stay, and a Retune out of
    //! the chain stays out.
    static void start_speed(const metadb_handle_ptr & track) {
        Params p;
        if (!retune_preset::core_read(p)) return;
        const float want = retune_preset::startPercent(track, p.fromTags);
        if (p.percent == want) return;
        p.percent = want;
        retune_preset::core_write(p, false);
    }

    static void tell(const metadb_handle_ptr & track) {
        std::vector<retune_element_instance *> live = g_live;
        for (size_t i = 0; i < live.size(); ++i) live[i]->onTrack(track);
    }
};

static play_callback_static_factory_t<retune_key_watch> g_retune_key_watch_factory;

} // anonymous namespace

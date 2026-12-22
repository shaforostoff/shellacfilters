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

#include "dsp_element.h"

using retune::Params;

namespace {

//! The track playing now (or paused), if any.
metadb_handle_ptr now_playing() {
    metadb_handle_ptr track;
    if (!playback_control::get()->get_now_playing(track)) track.release();
    return track;
}

class retune_element_instance : public dsp_element::Instance<retune_element_instance, Params>,
                                public retune_panel::Host {
public:
    explicit retune_element_instance(ui_element_instance_callback_ptr cb)
        : Instance(cb), m_panel(*this)
    {
        m_engaged = retune_preset::core_read(m_params);
    }

    ~retune_element_instance() { noLongerLive(); }

    //! Identity of the element in a saved layout; not the DSP's.
    static GUID elementGuid() {
        // {E3CF6372-2587-41D4-B82D-0B14DFBFF046}
        static const GUID g =
            { 0xe3cf6372, 0x2587, 0x41d4, { 0xb8, 0x2d, 0x0b, 0x14, 0xdf, 0xbf, 0xf0, 0x46 } };
        return g;
    }

    //! The minimum height has room for the fields with the key buttons under
    //! them.
    static const dsp_element::Info & info() {
        static const dsp_element::Info i = {
            "Retune",
            "Speed control for the Retune DSP: speed and pitch together, as a "
            "turntable running fast or slow, in per cent and cents. Edits the DSP "
            "chain directly, so it shows and changes the same setting as "
            "Preferences / Playback / DSP Manager.",
            200, 58, 420, 72
        };
        return i;
    }

    static GUID dspGuid() { return retune_preset::guid(); }
    static Params parsePreset(const dsp_preset & p) { return retune_preset::parse(p); }

    void initialize_window(HWND parent) {
        RECT rc = { 0, 0, 0, 0 };
        m_panel.create(parent, rc, 0, m_params.percent);
        nowLive();
        onTrack(now_playing());
    }

    fb2k::hwnd_t get_wnd() override { return m_panel.wnd(); }

    void onNotify(bool theme) {
        if (theme) m_panel.refreshTheme();
        else       m_panel.refreshEditMode();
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
        return queryColor(what, out);
    }
    HFONT panelFont() override { return queryFont(); }
    bool panelLayoutEditMode() override { return layoutEditMode(); }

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
        const bool have = retune_preset::keySteps(track, down, up);
        m_panel.setKeySteps(have, down, up);
    }

private:
    retune_panel::Panel m_panel;
};

static service_factory_single_t<dsp_element::Element<retune_element_instance> >
    g_retune_element_factory;
static service_factory_single_t<dsp_element::ChainWatch<retune_element_instance> >
    g_retune_chain_watch_factory;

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
    //! catching up.
    static void start_speed(const metadb_handle_ptr & track) {
        retune_preset::applyStartSpeed(track);
    }

    static void tell(const metadb_handle_ptr & track) {
        retune_element_instance::each([&](retune_element_instance & e) { e.onTrack(track); });
    }
};

static play_callback_static_factory_t<retune_key_watch> g_retune_key_watch_factory;

} // anonymous namespace

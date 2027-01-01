/* ========================================
 *  foo_dsp_paraeq - the Default UI element
 *
 *  What "Enable layout editing mode" offers under Add new UI element -> DSP,
 *  and what the View menu opens as a window of its own. Same editor as the
 *  modal dialog; what differs is where a move goes and where one comes from.
 *
 *  The dialog edits a dsp_preset that foobar2000 hands it and hands back. This
 *  edits the live DSP chain, and that turns three questions into design:
 *
 *  1. Where the settings live. Not here: the element holds no configuration of
 *     its own, and get_configuration() returns an empty block. The equaliser is
 *     a property of the playback chain rather than of a panel, so two copies of
 *     this element in one layout show one equaliser, and a layout saved and
 *     restored comes back pointed at whatever the chain holds then. A per-panel
 *     copy of the settings would be a second source of truth for something
 *     there is only one of.
 *
 *  2. How the copies stay level. Through the chain itself, not through each
 *     other: every instance registers with the watcher below, which is a
 *     dsp_config_callback, so a change made in one panel, in the Preferences
 *     dialog, or by any other component reaches all of them the same way and
 *     by the same route. The editor ignores what arrives mid-drag - see
 *     Editor::setParams.
 *
 *  3. What to do when the equaliser is not in the chain. Draw it anyway, dimmed,
 *     with the settings the chain last held and a button to put it back. An
 *     element that showed nothing until the DSP was enabled somewhere else
 *     would be a panel that is blank exactly when a user is looking for the
 *     thing to press.
 * ======================================== */

#include "stdafx.h"

#include "paraeq_editor.h"
#include "paraeq_preset.h"

#include "dsp_element.h"

using paraeq::Params;

namespace {

double g_sampleRate = 44100.0;   //!< what the curve is drawn for; see below

//! The rate the equaliser is most likely running at. Only the top of the plot
//! can tell 44.1 from 48 - the shelves are placed by the bilinear transform,
//! which warps most near Nyquist - but the hiss shelf is exactly what lives up
//! there, so it is worth being right about.
double rate_of(const metadb_handle_ptr & track) {
    if (track.is_valid()) {
        metadb_info_container::ptr info;
        if (track->get_info_ref(info) && info.is_valid()) {
            const t_int64 sr = info->info().info_get_int("samplerate");
            if (sr > 8000 && sr < 10000000) return (double)sr;
        }
    }
    return 44100.0;
}

// ---------------------------------------------------------------------------
// The element instance
// ---------------------------------------------------------------------------

class paraeq_element_instance : public dsp_element::Instance<paraeq_element_instance, Params>,
                                public paraeq_editor::Host {
public:
    explicit paraeq_element_instance(ui_element_instance_callback_ptr cb)
        : Instance(cb), m_editor(*this)
    {
        m_engaged = paraeq_preset::core_read(m_params);
    }

    ~paraeq_element_instance() { noLongerLive(); }

    //! Identity of the element in a saved layout. Distinct from the DSP's own
    //! GUID: one names a panel, the other names a link in the playback chain,
    //! and a layout referring to the DSP by its DSP identity would be a category
    //! error.
    static GUID elementGuid() {
        // {9833DE78-90A8-4700-8BCD-033E32FAB171}
        static const GUID g =
            { 0x9833de78, 0x90a8, 0x4700, { 0x8b, 0xcd, 0x03, 0x3e, 0x32, 0xfa, 0xb1, 0x71 } };
        return g;
    }

    //! Below the minimum size the curve stops being readable rather than merely
    //! small, and the layout editor should refuse the drag instead of producing
    //! a panel with nothing in it. There is no maximum: a full-height equaliser
    //! is a reasonable thing to want.
    static const dsp_element::Info & info() {
        static const dsp_element::Info i = {
            "Parametric EQ",
            "Curve editor for the Parametric EQ DSP: high-pass, low shelf, "
            "two peaking bands, high shelf and output trim. Edits the DSP "
            "chain directly, so it shows and changes the same settings as "
            "Preferences / Playback / DSP Manager.",
            200, 90, 460, 300
        };
        return i;
    }

    static GUID dspGuid() { return paraeq_preset::guid(); }
    static Params parsePreset(const dsp_preset & p) { return paraeq_preset::parse(p); }

    void initialize_window(HWND parent) {
        // Zero sized: the host positions the window the moment it has it, and
        // giving it a size here would only make it flash at that one.
        RECT rc = { 0, 0, 0, 0 };
        m_editor.create(parent, rc, 0, m_params);
        m_editor.setSampleRate(g_sampleRate);
        nowLive();
    }

    fb2k::hwnd_t get_wnd() override { return m_editor.wnd(); }

    void onNotify(bool theme) {
        if (theme) m_editor.refreshTheme();
        // The editor stops taking input in edit mode, and says so by
        // redrawing without the focus ring.
        else if (m_editor.wnd()) InvalidateRect(m_editor.wnd(), NULL, FALSE);
    }

    // -- paraeq_editor::Host -------------------------------------------------

    void editorParamsChanged(const Params & p) override {
        m_params = p;
        // insertIfAbsent false: moving a control on a disengaged equaliser sets
        // it up for later rather than silently switching it into the chain. The
        // footer button is the one thing that does that, and it says so.
        paraeq_preset::core_write(p, false);
    }

    bool editorEngaged() override { return m_engaged; }

    void editorEngage() override {
        paraeq_preset::core_write(m_params, true);
        m_engaged = true;
    }

    bool editorColor(paraeq_editor::Color what, COLORREF & out) override {
        return queryColor(what, out);
    }
    HFONT editorFont() override { return queryFont(); }
    bool editorLayoutEditMode() override { return layoutEditMode(); }

    bool editorCanCalibrate() override { return true; }

    void editorCalibrate() override {
        paraeq_calibrate_popup(core_api::get_main_window(), &paraeq_element_instance::applyCalibration, NULL, false);
    }

    //! The suggestion onto the Reverb cut band, everything else left where it
    //! was, and written to the chain at once so it is heard while the window
    //! is still open. The window may outlive the panel it was opened from, so
    //! this goes to the chain, and the panels hear of it from there. Like any
    //! other move, it does not put a disengaged equaliser into the chain: the
    //! panels then keep it for when they do.
    static void applyCalibration(void *, double frequency, double q, double gainDb) {
        Params live;
        if (paraeq_preset::core_read(live)) {
            paraeq_preset::core_write(paraeq_preset::withReverbCut(live, frequency, q, gainDb), false);
            return;
        }
        each([&](paraeq_element_instance & e) {
            e.m_params = paraeq_preset::withReverbCut(e.m_editor.params(), frequency, q, gainDb);
            e.m_editor.setParams(e.m_params);
        });
    }

    // -- told from outside ---------------------------------------------------

    //! A chain without the equaliser has no settings to offer, so a panel keeps
    //! the ones it has: they are what "Add to DSP chain" puts back.
    void onChainChanged(const Params & p, bool engaged) {
        m_engaged = engaged;
        if (engaged) {
            m_params = p;
            m_editor.setParams(p);
        }
        m_editor.refreshEngaged();
    }

    void onSampleRate(double rate) { m_editor.setSampleRate(rate); }

private:
    paraeq_editor::Editor m_editor;
};

static service_factory_single_t<dsp_element::Element<paraeq_element_instance> >
    g_paraeq_element_factory;
static service_factory_single_t<dsp_element::ChainWatch<paraeq_element_instance> >
    g_paraeq_chain_watch_factory;

// ---------------------------------------------------------------------------
// Keeping the curve honest about the sample rate
// ---------------------------------------------------------------------------

class paraeq_rate_watch : public play_callback_static {
public:
    unsigned get_flags() override {
        return flag_on_playback_new_track | flag_on_playback_stop;
    }

    void on_playback_new_track(metadb_handle_ptr track) override {
        set_rate(rate_of(track));
    }

    void on_playback_stop(play_control::t_stop_reason) override {
        set_rate(44100.0);
    }

    void on_playback_starting(play_control::t_track_command, bool) override {}
    void on_playback_seek(double) override {}
    void on_playback_pause(bool) override {}
    void on_playback_edited(metadb_handle_ptr) override {}
    void on_playback_dynamic_info(const file_info &) override {}
    void on_playback_dynamic_info_track(const file_info &) override {}
    void on_playback_time(double) override {}
    void on_volume_change(float) override {}

private:
    static void set_rate(double rate) {
        if (rate == g_sampleRate) return;
        g_sampleRate = rate;
        paraeq_element_instance::each([&](paraeq_element_instance & e) { e.onSampleRate(rate); });
    }
};

static play_callback_static_factory_t<paraeq_rate_watch> g_paraeq_rate_watch_factory;

} // anonymous namespace

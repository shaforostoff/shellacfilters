/* ========================================
 *  foo_dsp_dehum - configuration dialog
 *
 *  The constants; the dialog itself is common/slider_dialog.h, and the macOS view
 *  in config_view_mac.mm has the same tables for the Cocoa panel.
 * ======================================== */

#include "stdafx.h"

#include "dehum_preset.h"
#include "resource.h"

#include "dsp_menu_window.h"
#include "slider_dialog.h"

namespace {

// Two of the parameters have an off position rather than a range that reaches
// zero: Frequency is automatic at 0 and pinned from 10 Hz up, Rumble is off at 0
// and a corner frequency from 10 Hz up.
//
// The help is shared word for word with the AU's parameter tooltips; it is
// condensed from the rationale in dehum_core.h, which has the measurements
// behind it.


constexpr const wchar_t * k_bypass_help =
    L"Passes the audio through untouched, for comparing against the cleaned audio. The "
    L"hum it has found is kept, so it is cancelled again as soon as this is unticked. "
    L"Saved with the preset.";

constexpr const wchar_t * k_delta_help =
    L"Outputs what the notches take out - the input minus the output - instead of the "
    L"cleaned audio. For testing: it should be hum and nothing else. Rumble is left out "
    L"of it, because what a high-pass removes carries the whole spectrum as phase shift "
    L"and sounds like the music. Saved with the preset; untick it when done.";


struct Dialog {
    using Params = dehum::Params;
    enum { kDialog = IDD_DEHUM, kDefaults = IDC_DEFAULTS };

    static constexpr slider_dialog::slider<Params> sliders[] = {
        { &Params::sensitivity, NULL,
          IDC_SLIDER_SENSITIVITY, IDC_LABEL_SENSITIVITY, IDC_VALUE_SENSITIVITY, 1000,  0.0,   1.0, 3, false, L"",    NULL,
          L"How far a spectral peak must stand above its surroundings before it counts as a tone. "
          L"The default maps to a 16 dB prominence threshold, which the reference hum clears on 87% "
          L"of analysis hops while hum-free material manages at most 10%. Past about 0.7, clean "
          L"material starts qualifying." },

        { &Params::bandwidth, NULL,
          IDC_SLIDER_BANDWIDTH,   IDC_LABEL_BANDWIDTH,   IDC_VALUE_BANDWIDTH,    490,  0.1,   5.0, 2, false, L" Hz", NULL,
          L"Half width of each notch. 1 Hz costs nothing musically - a partial 5 Hz away loses "
          L"0.15 dB - and is wide enough to absorb the detector's own error before the frequency "
          L"tracker converges on the line." },

        { &Params::searchTo, NULL,
          IDC_SLIDER_SEARCHTO,    IDC_LABEL_SEARCHTO,    IDC_VALUE_SEARCHTO,     460, 40.0, 500.0, 0, false, L" Hz", NULL,
          L"Top of the range searched for hum automatically. Hum lives low; searching higher finds "
          L"sustained musical notes instead - during calibration a bandoneon E4 at 329 Hz was "
          L"detected as hum and duly cancelled." },

        { NULL, &Params::harmonics,
          IDC_SLIDER_HARMONICS,   IDC_LABEL_HARMONICS,   IDC_VALUE_HARMONICS,      7,  1.0,   8.0, 0, false, L"",    NULL,
          L"Multiples of each detected line to cancel as well. Mains buzz has them; the "
          L"off-frequency drones on speed-corrected disc transfers usually do not, and the extra "
          L"notches land squarely in the musical register." },

        { &Params::frequency, NULL,
          IDC_SLIDER_FREQUENCY,   IDC_LABEL_FREQUENCY,   IDC_VALUE_FREQUENCY,   4901, 10.0, 500.0, 1, false, L" Hz", L"auto",
          L"auto detects the line by itself, which needs a few seconds of steady evidence before it "
          L"engages. Set a frequency to pin the notch there instead, when you already know what you "
          L"are removing." },

        { &Params::rumbleHz, NULL,
          IDC_SLIDER_RUMBLE,      IDC_LABEL_RUMBLE,      IDC_VALUE_RUMBLE,       191, 10.0, 200.0, 0, false, L" Hz", L"off",
          L"High-pass corner for broadband turntable rumble - a separate defect that happens to "
          L"share the band with hum. Set it to off to leave the low end alone. Higher removes more "
          L"rumble, and more of the bass along with it." },
    };

    static constexpr slider_dialog::check<Params> checks[] = {
        { NULL,               IDC_BYPASS, 0, k_bypass_help },
        { &Params::delta,     IDC_DELTA,  0, k_delta_help },
    };

    static Params parse(const dsp_preset & in, bool * bypass) {
        return dehum_preset::parse(in, bypass);
    }
    static void make(const Params & p, dsp_preset & out, bool bypass) {
        dehum_preset::make(p, out, bypass);
    }

    // For the View > DSP command.
    static GUID guid() { return dehum_preset::guid(); }
    static GUID commandGuid() {
        // {4C42282E-D595-4F5E-A822-60558464478D}
        return { 0x4c42282e, 0xd595, 0x4f5e, { 0xa8, 0x22, 0x60, 0x55, 0x84, 0x64, 0x47, 0x8d } };
    }
    static const char * name() { return "Dehum"; }
    static const char * description() {
        return "Opens the Dehum settings of the playback DSP chain.";
    }
};

FB2K_SERVICE_FACTORY(dsp_menu_window::Command<Dialog>);
FB2K_SERVICE_FACTORY(dsp_menu_window::ChainWatch<Dialog>);

} // anonymous namespace

void dehum_config_popup(const dsp_preset & data, HWND parent,
                        dsp_preset_edit_callback & callback) {
    slider_dialog::run<Dialog>(data, parent, callback);
}

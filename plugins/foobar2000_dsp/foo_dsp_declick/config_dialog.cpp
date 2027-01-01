/* ========================================
 *  foo_dsp_declick - configuration dialog
 *
 *  The constants; the dialog itself is common/slider_dialog.h, and the macOS view
 *  in config_view_mac.mm has the same tables for the Cocoa panel.
 * ======================================== */

#include "stdafx.h"

#include "declick_preset.h"
#include "resource.h"

#include "dsp_menu_window.h"
#include "slider_dialog.h"

namespace {

// Only the controls Params::restrictToControls() keeps are here: the stages
// after the AR repair were tuned with the rest at their defaults.
//
// The help is shared word for word with the macOS view; it is condensed from
// the rationale in declick_core.h, which has the measurements behind it.


constexpr const wchar_t * k_bypass_help =
    L"Passes the audio through untouched, for comparing against the repair. Whatever is "
    L"already in the pipeline plays out first, so nothing is skipped or repeated. Saved "
    L"with the preset.";

constexpr const wchar_t * k_decrackle_help =
    L"On, the default: besides repairing the clicks the detector flags, it takes the "
    L"carpet of crackle under and around them - the click-shape fit, the crackle body, "
    L"top-band and mid stages, the flank repair and the crackle floor. On some records "
    L"those take a little of the music with it. Off, only the flagged clicks are "
    L"repaired and the music around them is left as it is; more crackle stays. Off "
    L"uses less CPU.";

constexpr const wchar_t * k_deeptop_help =
    L"Cleans the band above 4.5 kHz harder, as Declick did up to 1.1.3: more of the fine "
    L"crackle goes, and more of the air - cymbals, bright strings, sibilants - with it. "
    L"Off, the default, sounds more open. Needs Decrackle on.";

constexpr const wchar_t * k_delta_help =
    L"Outputs what the repair takes out - the input minus the output - instead of the "
    L"repaired audio. For testing: it should be crackle and clicks and nothing else, and "
    L"any music heard in it is being damaged. Saved with the preset; untick it when done.";


struct Dialog {
    using Params = declick::Params;
    enum { kDialog = IDD_DECLICK, kDefaults = IDC_DEFAULTS };

    static constexpr slider_dialog::slider<Params> sliders[] = {
        { &Params::sensitivity, NULL,
          IDC_SLIDER_SENSITIVITY, IDC_LABEL_SENSITIVITY, IDC_VALUE_SENSITIVITY, 1000,  0.0,  1.0, 3, false, L"", NULL,
          L"How readily a sample is called a click. The default, 0.9, puts the trigger at 2.85 sigma "
          L"above the local noise estimate. Detections near the trigger are only partly repaired - "
          L"they are as likely noise or music as clicks - and full repair is kept for clear ones. "
          L"Past the default, music starts being flagged as damage faster than crackle is found. On "
          L"clean records 0.7-0.8 takes less still." },

        { NULL, &Params::order,
          IDC_SLIDER_ORDER,       IDC_LABEL_ORDER,       IDC_VALUE_ORDER,          2, 64.0, 256.0, 0, true,  L"", NULL,
          L"Taps in the autoregressive model that predicts what the waveform should have been. 128 is "
          L"the balance. 256 models the music better and changes clean records least, but misses more "
          L"of the short clicks on heavily crackled transfers. 64 costs about 0.6x the CPU of 128 and "
          L"gives up surprisingly little - the one to pick on a slow machine; 256 costs about 2.4x." },

        { NULL, &Params::hissCut,
          IDC_SLIDER_HISS,        IDC_LABEL_HISS,        IDC_VALUE_HISS,           9,  1.0,  9.0, 0, false, L" dB", L"off",
          L"How far the smooth hiss between the notes is turned down, from about 1.5 kHz up. For "
          L"records whose hiss stays once the clicks are out: try 4 to 6 dB. The notes "
          L"themselves are left alone, but the faintest ones lose a little with the hiss, and at "
          L"the higher settings what hiss is left may be heard to breathe. Off by default. Needs "
          L"Decrackle on.", IDC_DECRACKLE },
    };

    static constexpr slider_dialog::check<Params> checks[] = {
        { NULL,               IDC_BYPASS,    0,             k_bypass_help },
        { &Params::decrackle, IDC_DECRACKLE, 0,             k_decrackle_help },
        // Acts on stages that Decrackle off turns off.
        { &Params::deepTop,   IDC_DEEPTOP,   IDC_DECRACKLE, k_deeptop_help },
        { &Params::delta,     IDC_DELTA,     0,             k_delta_help },
    };

    static Params parse(const dsp_preset & in, bool * bypass) {
        return declick_preset::parse(in, bypass);
    }
    static void make(const Params & p, dsp_preset & out, bool bypass) {
        declick_preset::make(p, out, bypass);
    }

    // For the View > DSP command.
    static GUID guid() { return declick_preset::guid(); }
    static GUID commandGuid() {
        // {FD43AD62-7DA5-4BE8-B532-27187BF3E159}
        return { 0xfd43ad62, 0x7da5, 0x4be8, { 0xb5, 0x32, 0x27, 0x18, 0x7b, 0xf3, 0xe1, 0x59 } };
    }
    static const char * name() { return "Declick"; }
    static const char * description() {
        return "Opens the Declick settings of the playback DSP chain.";
    }
};

FB2K_SERVICE_FACTORY(dsp_menu_window::Command<Dialog>);
FB2K_SERVICE_FACTORY(dsp_menu_window::ChainWatch<Dialog>);

} // anonymous namespace

void declick_config_popup(const dsp_preset & data, HWND parent,
                          dsp_preset_edit_callback & callback) {
    slider_dialog::run<Dialog>(data, parent, callback);
}

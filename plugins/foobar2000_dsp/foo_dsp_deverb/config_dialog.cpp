/* ========================================
 *  foo_dsp_deverb - configuration dialog
 *
 *  The constants; the dialog itself is common/slider_dialog.h.
 * ======================================== */

#include "stdafx.h"

#include "deverb_preset.h"
#include "resource.h"

#include "dsp_menu_window.h"
#include "slider_dialog.h"

namespace {

struct Dialog {
    using Params = deverb::Params;
    enum { kDialog = IDD_DEVERB, kDefaults = IDC_DEFAULTS };

    static constexpr slider_dialog::slider<Params> sliders[] = {
        { &Params::strength, NULL,
          IDC_SLIDER_STRENGTH, IDC_LABEL_STRENGTH, IDC_VALUE_STRENGTH, 1000, 0.0, 1.0, 3, false, L"", NULL,
          L"How much of the reverb tail is taken off. 0.500 takes off the tail as measured on the "
          L"record. More than that also costs some of the music. 0 leaves the tail alone." },

        { &Params::maxCut, NULL,
          IDC_SLIDER_MAXCUT,   IDC_LABEL_MAXCUT,   IDC_VALUE_MAXCUT,     30, 0.0, 30.0, 0, false, L" dB", NULL,
          L"The furthest any part of the sound is turned down. Lower it if the gaps sound "
          L"unnaturally empty; raise it if reverb is still heard in them." },
    };

    static constexpr slider_dialog::check<Params> checks[] = {
        { &Params::slight,    IDC_SLIGHT, 0,
          L"Acts on slight or short reverb as well. Off, only a track with a strong, long tail is "
          L"touched. Some dry records read as slightly reverberated, and lose a little with this on." },
        { &Params::echo,      IDC_ECHO,   0,
          L"Subtracts a distinct echo - one that repeats the sound after a fixed delay - where one "
          L"is found on the record. The music under it is left whole." },
        { NULL,               IDC_BYPASS, 0,
          L"Passes the audio through untouched, for comparing. Saved with the preset." },
        { &Params::delta,     IDC_DELTA,  0,
          L"Outputs what is removed instead of what is left. It should sound like reverb: a wash "
          L"with no clear voice or attacks in it. Saved with the preset; untick it when done." },
    };

    static Params parse(const dsp_preset & in, bool * bypass) {
        return deverb_preset::parse(in, bypass);
    }
    static void make(const Params & p, dsp_preset & out, bool bypass) {
        deverb_preset::make(p, out, bypass);
    }

    // For the View > DSP command.
    static GUID guid() { return deverb_preset::guid(); }
    static GUID commandGuid() {
        // {C1F3B7A4-52E8-4D0B-8A96-E47D1B0C6F25}
        return { 0xc1f3b7a4, 0x52e8, 0x4d0b, { 0x8a, 0x96, 0xe4, 0x7d, 0x1b, 0x0c, 0x6f, 0x25 } };
    }
    static const char * name() { return "Deverb"; }
    static const char * description() {
        return "Opens the Deverb settings of the playback DSP chain.";
    }
};

FB2K_SERVICE_FACTORY(dsp_menu_window::Command<Dialog>);
FB2K_SERVICE_FACTORY(dsp_menu_window::ChainWatch<Dialog>);

} // anonymous namespace

void deverb_config_popup(const dsp_preset & data, HWND parent,
                         dsp_preset_edit_callback & callback) {
    slider_dialog::run<Dialog>(data, parent, callback);
}

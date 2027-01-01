/* ========================================
 *  foo_dsp_paraeq - preset (de)serialisation and dialog entry point
 *
 *  Include after stdafx.h; assumes the foobar2000 SDK is visible.
 * ======================================== */

#ifndef FOO_DSP_PARAEQ_PRESET_H
#define FOO_DSP_PARAEQ_PRESET_H

#include "paraeq_core.h"

namespace paraeq_preset {

//! Identity of this DSP in the stored chain configuration. Never change it:
//! it is what a saved DSP chain names, and what the UI element looks the
//! equaliser up by.
GUID guid();

enum { version = 1 };

void make(const paraeq::Params & params, dsp_preset & out);

//! Never throws: anything unreadable falls back to the defaults.
paraeq::Params parse(const dsp_preset & in);

//! The equaliser's settings as the DSP chain currently holds them, and whether
//! it is in the chain at all. Both halves are what the UI element needs to draw
//! itself, and it needs them together - a curve is a different picture when
//! nothing is running it.
//!
//! Main thread only, as everything on dsp_config_manager is.
bool core_read(paraeq::Params & out);

//! Writes the settings back into the DSP chain, adding the equaliser to it if
//! it is not there yet. `insertIfAbsent` false leaves an absent equaliser
//! absent, which is what a redraw wants and what an edit does not.
//!
//! Main thread only. Cheap when nothing changed: the SDK helper compares before
//! it writes, so a drag that lands on the same value costs a chain copy and no
//! notification.
void core_write(const paraeq::Params & params, bool insertIfAbsent);

//! Takes the equaliser out of the DSP chain entirely.
void core_remove();

//! `p` with the room calibration's suggestion on the Reverb cut band and
//! everything else left where it was.
inline paraeq::Params withReverbCut(paraeq::Params p, double frequency, double q, double gainDb) {
    p.lmfFrequency = (float)frequency;
    p.lmfQ         = (float)q;
    p.lmfGain      = (float)gainDb;
    p.sanitize();
    return p;
}

} // namespace paraeq_preset

#ifdef _WIN32
//! Blocking modal configuration dialog. Main thread only.
void paraeq_config_popup(const dsp_preset & data, HWND parent,
                         dsp_preset_edit_callback & callback);

//! Room calibration for the Reverb cut band. `apply` is called with the
//! suggested frequency, Q and gain when the user takes them. Modal, it blocks
//! until closed; otherwise it returns at once, and `apply` and `ctx` have to
//! last as long as `parent`. There is one window: opening it again brings it to
//! the front. calibrate_dialog.cpp. Main thread only.
typedef void (*paraeq_calibrate_apply)(void * ctx, double frequency, double q, double gainDb);
void paraeq_calibrate_popup(HWND parent, paraeq_calibrate_apply apply, void * ctx, bool modal);
#else
//! The macOS configuration view: a wrapped NSViewController holding the curve
//! editor, for foobar2000 to put in a window of its own. config_view_mac.mm.
service_ptr paraeq_config_view(dsp_preset_edit_callback_v2::ptr callback);

//! The rate the equaliser is most likely running at - the playing track's, or
//! 44.1 kHz when nothing is playing - so the curve is drawn for it.
//! ui_element_mac.mm keeps it. Main thread only.
double paraeq_mac_sample_rate();
#endif

#endif // FOO_DSP_PARAEQ_PRESET_H

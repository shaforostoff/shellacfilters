/* ========================================
 *  foo_dsp_deverb - preset (de)serialisation and dialog entry point
 *
 *  Include after stdafx.h; assumes the foobar2000 SDK is visible.
 * ======================================== */

#ifndef FOO_DSP_DEVERB_PRESET_H
#define FOO_DSP_DEVERB_PRESET_H

#include "deverb_core.h"

namespace deverb_preset {

//! Identity of this DSP in the stored chain configuration. Never change it.
GUID guid();

enum { version = 1 };

//! `bypass` is foobar2000's own, not a core parameter.
void make(const deverb::Params & params, dsp_preset & out, bool bypass = false);

//! Never throws: anything unreadable falls back to the defaults (bypass off).
deverb::Params parse(const dsp_preset & in, bool * bypass = NULL);

} // namespace deverb_preset

//! Blocking modal configuration dialog. Main thread only.
void deverb_config_popup(const dsp_preset & data, HWND parent,
                         dsp_preset_edit_callback & callback);

#endif // FOO_DSP_DEVERB_PRESET_H

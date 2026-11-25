/* ========================================
 *  foo_dsp_retune - preset (de)serialisation and dialog entry points
 *
 *  Include after stdafx.h; assumes the foobar2000 SDK is visible.
 * ======================================== */

#ifndef FOO_DSP_RETUNE_PRESET_H
#define FOO_DSP_RETUNE_PRESET_H

#include "retune_core.h"

namespace retune_preset {

//! Identity of this DSP in the stored chain configuration. Never change it.
GUID guid();

//! 2 added the stop and start times; a version 1 preset reads with the
//! default times.
enum { version = 2 };

void make(const retune::Params & params, dsp_preset & out);

//! Never throws: anything unreadable falls back to the defaults.
retune::Params parse(const dsp_preset & in);

//! The setting as the DSP chain holds it, and whether Retune is in the chain
//! at all. Main thread only.
bool core_read(retune::Params & out);

//! Writes the setting into the chain; `insertIfAbsent` false leaves an absent
//! Retune absent. Main thread only.
void core_write(const retune::Params & params, bool insertIfAbsent);

//! Takes Retune out of the chain.
void core_remove();

} // namespace retune_preset

#ifdef _WIN32
//! Blocking modal configuration dialog. Main thread only.
void retune_config_popup(const dsp_preset & data, HWND parent,
                         dsp_preset_edit_callback & callback);
#else
//! The macOS configuration view. retune_mac.mm.
service_ptr retune_config_view(dsp_preset_edit_callback_v2::ptr callback);
#endif

#endif // FOO_DSP_RETUNE_PRESET_H

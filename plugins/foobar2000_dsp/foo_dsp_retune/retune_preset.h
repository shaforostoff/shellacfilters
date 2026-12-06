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
//! default times. 3 is the same layout once the ramps became curves and the
//! stop's default went from 1 s to 3: a version 2 stop time is the old default
//! as often as not, so it reads as the new one, keeping only the start time.
//! 4 added Retune based on tags, off in anything older.
enum { version = 4 };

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

//! The speed `track` starts at: its RETUNE tag's where `fromTags` is on and
//! the tag asks for 1 % or more (retune::tagPercent), else 0. Any thread.
float startPercent(const metadb_handle_ptr & track, bool fromTags);

//! The track the speed was last set for, by the DSP reaching it or the main
//! window hearing it: a DSP put in the chain part way through that track
//! keeps the setting rather than starting it afresh. Null once playback is
//! started anew, so the first track then counts as a new one. Any thread.
metadb_handle_ptr lastTrack();
void setLastTrack(const metadb_handle_ptr & track);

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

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

//! The track the speed was last set for, by the main window hearing it
//! (on_playback_new_track, which also sets the speed): a DSP put in the chain
//! part way through that track keeps the setting rather than starting it
//! afresh. Null once playback is started anew, so the first track then counts
//! as a new one. Read from any thread; set on the main thread only, so the
//! playback thread never takes its lock - and a DSP made between a track
//! reaching the chain and its being heard treats it as new, as the DSP that
//! reached it did, rather than keeping the last track's speed.
metadb_handle_ptr lastTrack();
void setLastTrack(const metadb_handle_ptr & track);

//! The settings onto the nearest key below and above for `track`, from its
//! KEY (or INITIALKEY) and TUNING tags, the keys at A=435 where the recording
//! year makes that the likelier. False where either tag is missing. Main
//! thread or any; reads the track's info only.
bool keySteps(const metadb_handle_ptr & track, retune::KeyStep & down, retune::KeyStep & up);

//! A new track began: the chain's setting catches up with the speed the DSP
//! started it at - 0 %, or its RETUNE tag's with Retune based on tags on.
//! Only the speed; a Retune out of the chain stays out. Main thread only.
void applyStartSpeed(const metadb_handle_ptr & track);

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

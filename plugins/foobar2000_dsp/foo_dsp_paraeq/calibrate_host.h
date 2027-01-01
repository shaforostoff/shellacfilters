/* ========================================
 *  foo_dsp_paraeq - what the calibration window needs of its host, for
 *  foobar2000
 *
 *  The Audio Unit compiles the same window against a file of this name of its
 *  own (MacAU/ParaEQ), so this one is not mirrored by sync_cores.
 * ======================================== */

#ifndef FOO_DSP_PARAEQ_CALIBRATE_HOST_H
#define FOO_DSP_PARAEQ_CALIBRATE_HOST_H

#include "stdafx.h"

#include <string>

namespace paraeq_calib {

//! Who the texts are about, in UTF-8.
inline std::string host_name() { return "foobar2000"; }

//! Where the equaliser has to be for its output to arrive.
static const char kWhereToInsert[] = "in the active DSP chain";

//! The microphone last used, so that it is preselected next time. A phone
//! found on the network is kPhoneId and its address, and is looked for again
//! when the window opens. Each platform keeps its own configuration.
static const GUID guid_cfg_device = { 0x7c3e9a51, 0x2d84, 0x4f6b, { 0x9b, 0x1e, 0x5a, 0x0c, 0x8d, 0x47, 0xe2, 0xf3 } };
static cfg_string cfg_device(guid_cfg_device, "");

inline std::string remembered_device() { return cfg_device.get().c_str(); }
inline void remember_device(const std::string & id) { cfg_device = id.c_str(); }

//! foobar2000's configured output buffer, in seconds; 0 if it cannot say.
//! That is the most the DSP chain runs ahead of what is heard, not how far
//! ahead it is now - after a seek or at the start of playback it is less -
//! so it sizes the history and is shown, and the search still covers all of it.
inline double output_buffer_sec()
{
    try {
        const double b = output_manager::get()->getCoreConfig().m_buffer_length;
        return (b > 0.0 && b < 60.0) ? b : 0.0;
    } catch (...) {
        return 0.0;
    }
}

} // namespace paraeq_calib

#endif // FOO_DSP_PARAEQ_CALIBRATE_HOST_H

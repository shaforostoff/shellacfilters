/* ========================================
 *  ParaEQ Audio Unit - what the calibration window needs of its host
 *
 *  The window, its worker and the captures are foo_dsp_paraeq's, mirrored here
 *  by sync_cores; this file and womic_decoder_au.cpp are the Audio Unit's own.
 *  Objective-C++: only calibrate_window_mac.mm and ParaEQView.mm get here.
 * ======================================== */

#ifndef PARAEQ_AU_CALIBRATE_HOST_H
#define PARAEQ_AU_CALIBRATE_HOST_H

#import <Cocoa/Cocoa.h>

#include <string>

// Objective-C classes share one namespace across everything a process has
// loaded, and foobar2000 may have the component and this unit at once.
#define FooDspParaEQCalibrateHost   ShellacFiltersParaEQCalibrateHost
#define FooDspParaEQCalibrateWindow ShellacFiltersParaEQCalibrateWindow
#define FooDspParaEQCalibratePlot   ShellacFiltersParaEQCalibratePlot

namespace paraeq_calib {

//! Who the texts are about, in UTF-8: permissions are the application's, not
//! the plug-in's.
inline std::string host_name()
{
    NSString * s = [[NSRunningApplication currentApplication] localizedName];
    if (s.length == 0) s = [[NSProcessInfo processInfo] processName];
    return s.length > 0 ? std::string(s.UTF8String) : std::string("the host");
}

static const char kWhereToInsert[] = "on the track or output that is playing";

//! The microphone last used, in a domain of the plug-in's own, so that every
//! host preselects the same one.
inline NSUserDefaults * calibrate_defaults()
{
    static NSUserDefaults * d = [[NSUserDefaults alloc] initWithSuiteName:@"com.shellacfilters.ParaEQ.calibrate"];
    return d;
}

inline std::string remembered_device()
{
    NSString * s = [calibrate_defaults() stringForKey:@"device"];
    return s ? std::string(s.UTF8String) : std::string();
}

inline void remember_device(const std::string & id)
{
    [calibrate_defaults() setObject:@(id.c_str()) forKey:@"device"];
}

//! Whether the noise in the room is left out, see Analyzer::setSeparate().
inline bool remembered_ignore_noise() { return [calibrate_defaults() boolForKey:@"ignoreNoise"]; }
inline void remember_ignore_noise(bool on) { [calibrate_defaults() setBool:on forKey:@"ignoreNoise"]; }

//! A host does not say, and it is a render or a few rather than foobar2000's
//! seconds: the shortest history, and any delay may match.
inline double output_buffer_sec() { return 0.0; }

} // namespace paraeq_calib

#endif // PARAEQ_AU_CALIBRATE_HOST_H

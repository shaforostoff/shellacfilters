/* ========================================
 *  foo_dsp_deverb - component declaration
 * ======================================== */

#include "stdafx.h"
#include "version.h"

DECLARE_COMPONENT_VERSION(
    "Deverb",
    FOO_DSP_DEVERB_VERSION_STRING,
    "Deverb - takes added reverberation off transfers of old records.\n"
    "\n"
    "Reads the whole track as it starts and measures the reverb on it: how loud\n"
    "its tail is in each band, and whether there is a distinct echo. The tail is\n"
    "then turned down where it is heard, in the gaps and under decaying notes,\n"
    "and the echo is subtracted. A record with neither is passed through as it\n"
    "is.\n"
    "\n"
    "Controls:\n"
    "  Strength    - how much of the tail is taken off.\n"
    "  Max cut     - the furthest any part of the sound is turned down.\n"
    "  Slight reverb too - act on faint reverb as well. Off, only a track with a\n"
    "                strong, long tail is touched.\n"
    "  Cancel echo - subtract a distinct echo, where one is found.\n"
    "  Bypass      - passes the audio through untouched.\n"
    "  Delta       - outputs only what is removed, for testing.\n"
    "\n"
    "Put it ahead of any DSP that changes speed or sample rate. Streams cannot be\n"
    "read ahead and pass through untouched. What was found on each track is\n"
    "printed in the console.\n"
);

VALIDATE_COMPONENT_FILENAME("foo_dsp_deverb.dll");

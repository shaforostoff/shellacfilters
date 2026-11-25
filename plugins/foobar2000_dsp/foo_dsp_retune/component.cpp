/* ========================================
 *  foo_dsp_retune - component declaration
 * ======================================== */

#include "stdafx.h"
#include "version.h"

DECLARE_COMPONENT_VERSION(
    "Retune",
    FOO_DSP_RETUNE_VERSION_STRING,
    "Retune - speed and pitch together, as a turntable running fast or slow.\n"
    "\n"
    "For records cut or transferred at the wrong speed: a 78 made at 80 rpm and\n"
    "played at 78 is 2.6 % slow and 44 cents flat, and this puts it back. The\n"
    "control reads both, in per cent of speed and in cents of pitch, from -20 %\n"
    "to +20 % (-386 to +316 cents). There is no time stretching: a faster record\n"
    "is a higher one, as on a turntable.\n"
    "\n"
    "The resampler is a Kaiser-windowed sinc, 48 taps at unity, with its cutoff\n"
    "brought down above unity so a faster setting cannot alias. Moving the\n"
    "control glides the speed over about 40 ms rather than stepping it, so\n"
    "nothing clicks. At 0 % the audio passes through bit for bit.\n"
    "\n"
    "Drag the slider, or with it focused use left and right for 0.1 %, shift\n"
    "for 0.01 %, ctrl for one cent, page up and down for 1 %; the mouse wheel\n"
    "steps the same way. Double-click, or press Home, for 0 %.\n"
    "\n"
    "In the main window the control has a Stop button: the record coasts to a\n"
    "standstill over the stop time (3 s), as a platter does with the power off,\n"
    "pitch and level falling with it, and playback pauses once that has been\n"
    "heard. Press it again, or play, and it spins back up from where it stopped;\n"
    "press it during the stop and it turns round. Stopped or paused, it starts\n"
    "playback spinning up from a standstill. The stop and start times are in the\n"
    "right-click menu.\n"
    "The stop does not flush foobar2000's output buffer, so it is heard that long\n"
    "after the press. Undoing it does, with a buffer over 300 ms: it seeks to the\n"
    "music being heard and spins up from there, with a short dip mid-stop. A short\n"
    "buffer (Preferences / Output) makes everything feel immediate without that.\n"
    "\n"
    "Or keep the long buffer and pick a Retune output device in Preferences /\n"
    "Output: \"Retune > \" in front of any real device. It applies the speed after\n"
    "the buffer instead of before it, so the control and the stop are heard in\n"
    "about 100 ms, with no seek. Retune in the DSP chain still holds the setting\n"
    "and passes the audio through untouched while it is in use.\n"
    "\n"
    "It is also a Default UI element. Turn on View / Layout / Enable layout\n"
    "editing mode, right-click a panel and add Retune from the DSP group; it\n"
    "edits the DSP chain directly, so it and the Preferences dialog always show\n"
    "the same setting. On macOS, add a line reading retune to View / Layout /\n"
    "Edit Layout.\n"
    "\n"
    "Latency: none at 0 %; under a millisecond otherwise.\n"
);

VALIDATE_COMPONENT_FILENAME("foo_dsp_retune.dll");

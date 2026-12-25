/* ========================================
 *  foo_dsp_declick - component declaration
 * ======================================== */

#include "stdafx.h"
#include "version.h"

DECLARE_COMPONENT_VERSION(
    "Declick",
    FOO_DSP_DECLICK_VERSION_STRING,
    "Declick - removes clicks and crackle from shellac and vinyl transfers.\n"
    "\n"
    "Detects clicks as spikes in an autoregressive prediction residual, then\n"
    "replaces the damaged samples with the least-squares interpolation implied\n"
    "by the model and the surrounding good audio. It reconstructs the waveform\n"
    "rather than smoothing over the damage, and unlike detectors that key on\n"
    "stereo differences it works on mono transfers.\n"
    "\n"
    "Controls:\n"
    "  Sensitivity - the one to reach for. Raise it until the crackle goes,\n"
    "                then back off as soon as the music starts to dull.\n"
    "  Model order - 64, 128 or 256. 128 is the balance; 64 for a slow\n"
    "                machine; 256 changes clean records least but misses\n"
    "                more short clicks on heavy crackle.\n"
    "  Decrackle   - on by default: takes the crackle around the clicks too.\n"
    "                Off repairs only the flagged clicks; more crackle stays.\n"
    "  Deep top-band cleaning - off by default. On cleans above 4.5 kHz\n"
    "                harder, as up to 1.1.3, and takes more air with it.\n"
    "  Hiss cut    - off by default, to 9 dB. Turns down the smooth hiss\n"
    "                between the notes; try 4 to 6 on hissy records.\n"
    "  Bypass      - passes the audio through untouched.\n"
    "  Delta       - outputs only what the repair removes, for testing.\n"
    "\n"
    "This DSP is not zero latency; the delay is reported to foobar2000 so\n"
    "visualisations stay in sync.\n"
    "\n"
    "Warm start: after a track change or a seek it holds the first seven\n"
    "seconds and learns the record's surface from them before playing them,\n"
    "a short stall. Advanced Preferences > Playback > Declick turns it off.\n"
);

VALIDATE_COMPONENT_FILENAME("foo_dsp_declick.dll");

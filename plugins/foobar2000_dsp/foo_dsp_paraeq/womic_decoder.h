/* ========================================
 *  foo_dsp_paraeq - the Opus decoder for womic_capture.h: foobar2000's own
 * ======================================== */

#ifndef FOO_DSP_PARAEQ_WOMIC_DECODER_H
#define FOO_DSP_PARAEQ_WOMIC_DECODER_H

#include "womic_capture.h"

//! A new decoder, or an empty function with the reason in `error`.
womic_capture::Capture::Decode womic_decoder(std::wstring & error);

#endif // FOO_DSP_PARAEQ_WOMIC_DECODER_H

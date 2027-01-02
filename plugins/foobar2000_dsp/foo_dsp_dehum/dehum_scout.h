/* ========================================
 *  foo_dsp_dehum - track scout
 *
 *  Dehum's detector needs several seconds of steady evidence before it will
 *  commit to a line, and on the transfers this component exists for that is not
 *  a few seconds but the better part of a minute: see the note on acquisition
 *  at the top of dehum_core.h. A line the prominence route can see arrives at
 *  about 9 s, one that only the coherence route can reach at 43 s. All of that
 *  is time the record plays with the hum still in it.
 *
 *  A file player does not have to spend it. The whole file is on disk, so the
 *  opening of it can be read on a worker thread while the first seconds play,
 *  and what that finds handed to Channel::adopt() - which starts the lines
 *  confirmed and leaves the detector running, so it still tracks them, still
 *  drops them if the evidence is not really there, and can still find others.
 *
 *  Deliberately per track: each record carries its own hum, so every track
 *  change asks for a fresh scan, and a result is only ever handed to the
 *  track it was asked for. Nothing is ever carried from one track to the next.
 *
 *  The thread and the hand-over are common/track_scout.h.
 * ======================================== */

#ifndef FOO_DSP_DEHUM_SCOUT_H
#define FOO_DSP_DEHUM_SCOUT_H

#include "dehum_core.h"

#include "track_scout.h"

namespace dehum_scout {

//! How much of the opening of a file the worker reads. Not generous: the
//! coherence route accumulates its ratio over kCohWindowSec, so the lines that
//! most need scouting are exactly the ones that need most of this window. Costs
//! roughly a second and a half of one core.
extern const double kSecondsToRead;

class Job {
public:
    //! As the live DSP has them, minus the pinned frequency: the caller asks only
    //! when the frequency is on automatic, since a frequency the user pinned by
    //! hand outranks anything found by searching (and adopt() would refuse it
    //! anyway).
    typedef dehum::Params Params;

    //! What dehum settled on; count is 0 if that is nothing, or there was nothing
    //! to read.
    struct Answer {
        int               count = 0;
        dehum::LineReport lines[dehum::kMaxLines];
    };

    static void threadStart();
    void run(const char * path, uint32_t subsong, const Params & params,
             const track_scout::Ticket & ticket, Answer & out);
};

typedef track_scout::Scout<Job> Scout;

} // namespace dehum_scout

#endif // FOO_DSP_DEHUM_SCOUT_H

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
 *  One thread does the reading for the whole component. It is made at start-up
 *  (initquit::on_init), not at a track change: making a thread on the playback
 *  thread takes the Windows loader lock, and whoever holds that holds playback.
 *  A track change only copies the path into a mailbox and sets an event - no
 *  allocation, no lock, no thread.
 * ======================================== */

#ifndef FOO_DSP_DEHUM_SCOUT_H
#define FOO_DSP_DEHUM_SCOUT_H

#include "dehum_core.h"

#include <memory>

namespace dehum_scout {

//! How much of the opening of a file the worker reads. Not generous: the
//! coherence route accumulates its ratio over kCohWindowSec, so the lines that
//! most need scouting are exactly the ones that need most of this window. Costs
//! roughly a second and a half of one core.
extern const double kSecondsToRead;

//! The scout's side of one DSP instance: what it asks the component's scout
//! thread for, and what comes back. Made with the DSP and let go of with it.
//! start(), stop() and take() belong to the playback thread; none of them
//! allocates, locks or waits.
class Scout {
public:
    //! Allocates, and registers with the scout thread under a lock: once per
    //! DSP instance, never at a track change. Null if memory runs out.
    static std::unique_ptr<Scout> make();

    //! Cancels whatever is still being read for this instance and returns at
    //! once; the scout thread lets go of the rest.
    ~Scout();

    Scout(const Scout &) = delete;
    Scout & operator=(const Scout &) = delete;

    //! Read the opening of `path` for the track that starts now. `subsong` is
    //! the index from the track's playable_location, so cuesheet tracks and
    //! multi-subsong formats land on the right audio. Cancels the previous
    //! request. A stream or a protocol that could not be read faster than it
    //! plays is turned down on the scout thread, not here.
    //!
    //! `params` is used as the live DSP has it, minus the pinned frequency:
    //! the caller asks only when the frequency is on automatic, since a
    //! frequency the user pinned by hand outranks anything found by searching
    //! (and adopt() would refuse it anyway).
    void start(const char * path, uint32_t subsong, const dehum::Params & params);

    //! A track that is not to be scouted, or the end of playback: cancels the
    //! request in hand, so that nothing found for it is handed over.
    void stop();

    //! Hands over the result once, if there is one for the track last asked
    //! for, and returns how many lines were written. Zero until the scan is
    //! done and zero again afterwards - so the caller can poll this per chunk
    //! and adopt whatever turns up without remembering that it already did.
    int take(dehum::LineReport * out, int max);

    struct Slot;   // dehum_scout.cpp; shared with the scout thread

private:
    explicit Scout(const std::shared_ptr<Slot> & slot);

    void post(const char * path, uint32_t subsong, const dehum::Params & params);

    std::shared_ptr<Slot> m_slot;
    uint32_t m_gen = 0;   //!< the request last posted
};

} // namespace dehum_scout

#endif // FOO_DSP_DEHUM_SCOUT_H

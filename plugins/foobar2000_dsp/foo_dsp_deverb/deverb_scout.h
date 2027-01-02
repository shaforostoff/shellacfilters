/* ========================================
 *  foo_dsp_deverb - track scout
 *
 *  Measures the track that starts, off the file, ahead of the sound: the reverb
 *  is read from the whole of it. Same arrangement as dehum_scout.h - one thread
 *  for the component, made at start-up, and mailboxes in between - with two
 *  differences. The DSP waits for the answer at a track's start, since without
 *  it the opening would play with the reverb on; and answers are remembered, so
 *  a track played again, or a DSP rebuilt by a change of the chain, has it at
 *  once.
 * ======================================== */

#ifndef FOO_DSP_DEVERB_SCOUT_H
#define FOO_DSP_DEVERB_SCOUT_H

#include "deverb_core.h"

#include <memory>

namespace deverb_scout {

//! One DSP instance's side. All but make() and the destructor belong to the
//! playback thread.
class Scout {
public:
    //! Null if memory runs out or the component is closing.
    static std::unique_ptr<Scout> make();
    ~Scout();
    Scout(const Scout &) = delete;
    Scout & operator=(const Scout &) = delete;

    //! Measure this track; cancels the request before it.
    void start(const char * path, uint32_t subsong);
    //! Nothing to measure; cancels.
    void stop();

    //! True once per start(), when it is done; `out.valid` says whether there
    //! is anything in it (not for a stream or an unreadable file).
    bool take(deverb::Profile & out);
    //! Waits up to `seconds` for that, or until `abort`.
    bool wait(deverb::Profile & out, double seconds, abort_callback & abort);

    struct Slot;

private:
    explicit Scout(const std::shared_ptr<Slot> & slot);
    void post(const char * path, uint32_t subsong);

    std::shared_ptr<Slot> m_slot;
    uint32_t m_gen = 0;
};

} // namespace deverb_scout

#endif // FOO_DSP_DEVERB_SCOUT_H

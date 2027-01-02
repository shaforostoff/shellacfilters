/* ========================================
 *  foo_dsp_deverb - track scout
 *
 *  Measures the track that starts, off the file, ahead of the sound: the reverb
 *  is read from the whole of it. The thread and the hand-over are
 *  common/track_scout.h. The DSP waits for the answer at a track's start, since
 *  without it the opening would play with the reverb on; and answers are
 *  remembered, so a track played again, or a DSP rebuilt by a change of the
 *  chain, has it at once.
 * ======================================== */

#ifndef FOO_DSP_DEVERB_SCOUT_H
#define FOO_DSP_DEVERB_SCOUT_H

#include "deverb_core.h"

#include "track_scout.h"

#include <string>
#include <vector>

namespace deverb_scout {

class Job {
public:
    struct Params {};
    //! `valid` says whether there is anything in it: not for a stream or an
    //! unreadable file.
    typedef deverb::Profile Answer;

    Job();
    //! Normal priority, unlike dehum's: playback is waiting for the answer.
    static void threadStart() {}
    void run(const char * path, uint32_t subsong, const Params &,
             const track_scout::Ticket & ticket, deverb::Profile & out);

private:
    struct Remembered {
        std::string     path;
        uint32_t        subsong;
        t_filestats     stats;
        deverb::Profile profile;
    };
    std::vector<Remembered> m_memory;   //!< newest last
};

typedef track_scout::Scout<Job> Scout;

} // namespace deverb_scout

#endif // FOO_DSP_DEVERB_SCOUT_H

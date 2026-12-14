/* ========================================
 *  foo_dsp_dehum - track scout
 *
 *  See dehum_scout.h for why this exists.
 * ======================================== */

#include "stdafx.h"

#include "dehum_scout.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef __APPLE__
#include <pthread.h>
#endif

namespace dehum_scout {

// Sixty seconds. Measured on 78 rpm tango transfers: a line the prominence
// route can see turns up inside 15 s, but one sitting down in the rumble -
// 7.8 dB prominent, well under the 16 dB threshold - only reaches the coherence
// route at 43 s, because that ratio accumulates over kCohWindowSec. Those are
// exactly the transfers this is worth doing for, so the window has to cover
// them.
const double kSecondsToRead = 60.0;

namespace {

// ---------------------------------------------------------------------------
// Live workers. Detached, so nothing joins them; instead every one is counted
// from just before its thread is made until its last touch of anything in this
// component, and on_quit waits for the count to reach zero. Starting a worker
// is one atomic add - the playback thread never takes g_liveLock. Only the last
// worker out and on_quit do, which is what lets the wake-up not get lost: on_quit
// checks the count under the lock, so a worker that drops it to zero afterwards
// cannot notify until on_quit is already waiting.

std::atomic<int>        g_live(0);
std::atomic<bool>       g_quitting(false);
std::mutex              g_liveLock;
std::condition_variable g_liveDone;

void workerLeaves() {
    if (g_live.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        std::lock_guard<std::mutex> lock(g_liveLock);
        g_liveDone.notify_all();
    }
}

//! A hung decoder must not hang foobar2000's exit with it. Past this, the
//! process ends with the worker still in it, which it survives: nothing is
//! unloaded until the process is gone.
const std::chrono::seconds kQuitWait(5);

class scout_quit : public initquit {
public:
    void on_quit() override {
        // A worker still reading checks this per decoded chunk, so the wait is
        // one chunk's decode, not the rest of the window.
        g_quitting.store(true, std::memory_order_relaxed);

        std::unique_lock<std::mutex> lock(g_liveLock);
        g_liveDone.wait_for(lock, kQuitWait, [] {
            return g_live.load(std::memory_order_acquire) == 0;
        });
    }
};

initquit_factory_t<scout_quit> g_scout_quit_factory;

// Decoded a chunk at a time; the decoder picks the size, this is only the
// starting capacity of the downmix buffer.
const size_t kMonoReserve = 16384;

//! Reads the opening of one track and returns what dehum settles on. Throws
//! whatever the SDK throws - unreadable file, unsupported format, aborted.
//!
//! Analysed at the file's own sample rate, which saves resampling it: a hum sits
//! at the same frequency in Hz whatever rate you look at it from, so the figures
//! transfer straight to a live Channel running at the device rate. Channel::adopt
//! converts its search range into Hz for exactly this reason.
int scan(const char * path, uint32_t subsong, dehum::Params params,
         abort_callback & abort, dehum::LineReport * out, int max) {
    service_ptr_t<input_decoder> decoder;
    input_entry::g_open_for_decoding(decoder, service_ptr_t<file>(), path, abort);

    // Not input_flag_playback: this is not the playing decoder, and the flag
    // turns on buffering behaviour meant for one.
    decoder->initialize(subsong, input_flag_simpledecode, abort);

    params.frequency = 0.0f;   // belt and braces; start() will not get here otherwise
    params.sanitize();

    dehum::Channel channel;
    bool     configured = false;
    unsigned rate       = 0;
    uint64_t wanted     = 0;
    uint64_t read       = 0;

    audio_chunk_impl chunk;

    // Hum is common mode, so one summed channel finds it for a fraction of the
    // work of running every channel through its own detector.
    std::vector<audio_sample> mono;
    mono.reserve(kMonoReserve);

    {
        dehum::scoped_flush_denormals ftz;

        for (;;) {
            // run() polls the abort callback, and so does the I/O under it, so
            // cancelling gets us out of here without waiting for the window.
            if (!decoder->run(chunk, abort)) break;
            if (g_quitting.load(std::memory_order_relaxed)) break;

            const unsigned channels = chunk.get_channels();
            const unsigned sr       = chunk.get_sample_rate();
            size_t         frames   = chunk.get_sample_count();
            const audio_sample * const src = chunk.get_data();

            if (channels == 0 || sr == 0 || frames == 0 || src == NULL) continue;

            if (!configured) {
                dehum::Config cfg;
                cfg.compute(params, (double)sr);
                channel.configure(cfg);

                rate       = sr;
                wanted     = (uint64_t)(kSecondsToRead * (double)sr);
                configured = true;
            } else if (sr != rate) {
                // A rate change mid-stream would resize the analysis window and
                // throw away everything gathered so far. Stop with what we have.
                break;
            }

            if (read + frames > wanted) frames = (size_t)(wanted - read);
            if (frames == 0) break;

            mono.resize(frames);
            const audio_sample scale = (audio_sample)(1.0 / (double)channels);
            for (size_t f = 0; f < frames; ++f) {
                const audio_sample * const s = src + f * channels;
                audio_sample sum = 0;
                for (unsigned c = 0; c < channels; ++c) sum += s[c];
                mono[f] = sum * scale;
            }

            channel.process(mono.data(), frames, 1);

            read += frames;
            if (read >= wanted) break;
        }
    }

    if (!configured) return 0;

    int count = 0;
    channel.report(out, max, &count);
    return count;
}

//! Local files only. A stream has no opening to read ahead of, and reading one
//! over the network a second time to look for hum is not a trade worth making -
//! by the time it arrived the detector would have found the line on its own.
bool worthScouting(const char * path) {
    if (path == NULL || *path == 0) return false;
    try {
        return !filesystem::g_is_remote_or_unrecognized(path);
    } catch (...) {
        return false;
    }
}

} // anonymous namespace

// ---------------------------------------------------------------------------

//! Everything the worker and the Scout share. The worker holds a reference to
//! it for as long as it runs, so the Scout can be let go of - on the playback
//! thread, at a track change - without waiting for the worker to notice.
struct Scout::State {
    abort_callback_impl abort;

    //! Written by the worker before ready is set, read by the consumer after
    //! it sees ready. The release/acquire pair on ready is what publishes
    //! them; nothing else touches either field.
    dehum::LineReport lines[dehum::kMaxLines];
    int count;
    std::atomic<bool> ready;

    State() : count(0), ready(false) {}
};

namespace {

//! What a worker is given. Heap-allocated and deleted by the worker itself,
//! before it leaves the count, so that nothing it owns is freed afterwards.
struct Job {
    std::shared_ptr<Scout::State> state;
    std::string                   path;
    uint32_t                      subsong;
    dehum::Params                 params;
};

void work(Scout::State & st, const Job & job) {
    dehum::LineReport lines[dehum::kMaxLines];
    int count = 0;

    try {
        count = scan(job.path.c_str(), job.subsong, job.params, st.abort,
                     lines, (int)dehum::kMaxLines);
    } catch (...) {
        // Unreadable, unsupported, or cancelled. Nothing to hand over, and
        // nothing worth telling the user about: the detector carries on.
        count = 0;
    }

    if (count <= 0 || st.abort.is_aborting()) return;
    if (g_quitting.load(std::memory_order_relaxed)) return;

    try {
        // console::formatter prints itself when it goes out of scope.
        console::formatter msg;
        msg << "Dehum: scouted " << job.path.c_str() << " -";
        for (int i = 0; i < count; ++i) {
            msg << (i ? "," : "") << " " << pfc::format_float(lines[i].frequency, 0, 3)
                << " Hz (" << (lines[i].viaCoherence ? "coherence" : "prominence") << ")";
        }
    } catch (...) {
        // Nothing escapes a thread entry point, least of all over a log line.
    }

    for (int i = 0; i < count; ++i) st.lines[i] = lines[i];
    st.count = count;
    st.ready.store(true, std::memory_order_release);
}

//! Below the playback thread, and below declick's warm pass, which starts on
//! the same chunk as this does: a scout is worth having only on CPU time
//! nobody else needs. On a two-core machine at normal priority it stretched
//! the warm stall at a track change by about half.
void lowerPriority() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
}

void workerMain(Job * job) {
    lowerPriority();
    {
        std::unique_ptr<Job> owned(job);
        work(*owned->state, *owned);
        // The State goes with the Job, here, if the Scout has already been let
        // go of - still inside the count.
    }
    workerLeaves();
}

} // anonymous namespace

Scout::Scout(const std::shared_ptr<State> & state) : m_state(state) {}

Scout::~Scout() {
    cancel();
}

void Scout::cancel() {
    m_state->abort.abort();
}

std::shared_ptr<Scout> Scout::start(const char * path, uint32_t subsong,
                                    const dehum::Params & params) {
    if (!worthScouting(path)) return std::shared_ptr<Scout>();
    if (g_quitting.load(std::memory_order_relaxed)) return std::shared_ptr<Scout>();

    std::shared_ptr<Scout> scout;
    std::unique_ptr<Job> job;
    try {
        std::shared_ptr<State> state = std::make_shared<State>();
        scout.reset(new Scout(state));

        job.reset(new Job());
        job->state   = state;
        job->path    = path;
        job->subsong = subsong;
        job->params  = params;
    } catch (...) {
        // Out of memory. Scouting is an optimisation; without it the detector
        // still gets there, just later.
        return std::shared_ptr<Scout>();
    }

    // Counted before the thread exists, so on_quit cannot see zero between
    // the thread starting and it counting itself.
    g_live.fetch_add(1, std::memory_order_acq_rel);
    try {
        std::thread(&workerMain, job.get()).detach();
        job.release();   // the worker's now
    } catch (...) {
        // No thread to be had. Same as above.
        workerLeaves();
        return std::shared_ptr<Scout>();
    }
    return scout;
}

int Scout::take(dehum::LineReport * out, int max) {
    State & st = *m_state;
    if (!st.ready.load(std::memory_order_acquire)) return 0;

    int count = st.count;
    if (count > max) count = max;
    for (int i = 0; i < count; ++i) out[i] = st.lines[i];

    // Once. The lines are the Channel's business from here, and re-adopting them
    // every chunk would keep resetting the score of a line the detector had
    // already decided to let go of.
    st.ready.store(false, std::memory_order_relaxed);
    return count;
}

} // namespace dehum_scout

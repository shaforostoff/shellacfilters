/* ========================================
 *  foo_dsp_dehum - track scout
 *
 *  See dehum_scout.h for why this exists.
 * ======================================== */

#include "stdafx.h"

#include "dehum_scout.h"

#include "mailbox.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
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

//! Longest path a request carries, terminator included. A longer one is not
//! scouted: the request is copied, not allocated, on the playback thread.
const size_t kMaxPath = 4096;

//! What the playback thread asks for. An empty path asks for nothing, which
//! cancels the request before it.
struct Request {
    uint32_t      gen;
    uint32_t      subsong;
    dehum::Params params;
    char          path[kMaxPath];
};

//! What comes back, for request `gen`.
struct Result {
    uint32_t          gen;
    int               count;
    dehum::LineReport lines[dehum::kMaxLines];
};

} // anonymous namespace

//! One DSP instance's line to the scout thread. Each mailbox has one writer and
//! one reader: requests from that instance's playback thread to the scout
//! thread, results the other way.
struct Scout::Slot {
    rt::Mailbox<Request>  request;
    rt::Mailbox<Result>   result;
    //! The request last posted. The scout thread reads it per decoded chunk, so
    //! a request overtaken by the next track stops there.
    std::atomic<uint32_t> wanted{0};
    //! Set by the playback thread ahead of every request, to get a scan of the
    //! previous one out of blocking I/O; reset by the scout thread once it has
    //! taken the new one.
    abort_callback_impl   abort;
    std::atomic<bool>     closed{false};

    Request staging;   //!< the playback thread's, so a request is not built on its stack
    Result  taken;     //!< same, for take()
};

namespace {

// ---------------------------------------------------------------------------
// The scout thread: one for the component, made in on_init and stopped in
// on_quit. It sleeps on `wake` until a request is posted, then serves every
// slot that has one, one scan at a time.

struct Service {
    pfc::event wake;
    std::atomic<bool> quitting{false};

    std::mutex slotLock;   //!< DSP construction and destruction, and the thread's snapshot
    std::vector<std::shared_ptr<Scout::Slot> > slots;

    std::thread thread;
    std::mutex doneLock;
    std::condition_variable doneCv;
    bool done = false;
};

//! Set once in on_init and never freed: a DSP that outlives on_quit, or a
//! scout thread that does, must still find it.
std::atomic<Service *> g_service(nullptr);

//! A hung decoder must not hang foobar2000's exit with it. Past this, the
//! process ends with the scout thread still in it, which it survives: nothing
//! is unloaded until the process is gone.
const std::chrono::seconds kQuitWait(5);

// Decoded a chunk at a time; the decoder picks the size, this is only the
// starting capacity of the downmix buffer.
const size_t kMonoReserve = 16384;

//! Whether the scan of request `gen` should stop: the component is closing,
//! the DSP that asked is gone, or it has asked for another track since.
bool overtaken(const Service & svc, const Scout::Slot & slot, uint32_t gen) {
    return svc.quitting.load(std::memory_order_relaxed)
        || slot.closed.load(std::memory_order_relaxed)
        || slot.wanted.load(std::memory_order_relaxed) != gen;
}

//! Reads the opening of one track and returns what dehum settles on. Throws
//! whatever the SDK throws - unreadable file, unsupported format, aborted.
//!
//! Analysed at the file's own sample rate, which saves resampling it: a hum sits
//! at the same frequency in Hz whatever rate you look at it from, so the figures
//! transfer straight to a live Channel running at the device rate. Channel::adopt
//! converts its search range into Hz for exactly this reason.
int scan(const Service & svc, Scout::Slot & slot, const Request & req,
         dehum::LineReport * out, int max) {
    abort_callback & abort = slot.abort;
    service_ptr_t<input_decoder> decoder;
    input_entry::g_open_for_decoding(decoder, service_ptr_t<file>(), req.path, abort);

    // Not input_flag_playback: this is not the playing decoder, and the flag
    // turns on buffering behaviour meant for one.
    decoder->initialize(req.subsong, input_flag_simpledecode, abort);

    dehum::Params params = req.params;
    params.frequency = 0.0f;   // belt and braces; the DSP does not ask otherwise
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
            if (overtaken(svc, slot, req.gen)) return 0;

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

//! One request, start to finish: scan it, and hand the lines back if the DSP
//! still wants them.
void serve(const Service & svc, Scout::Slot & slot, const Request & req) {
    if (!worthScouting(req.path)) return;

    Result res;
    res.gen = req.gen;
    res.count = 0;
    try {
        res.count = scan(svc, slot, req, res.lines, (int)dehum::kMaxLines);
    } catch (...) {
        // Unreadable, unsupported, or cancelled. Nothing to hand over, and
        // nothing worth telling the user about: the detector carries on.
        return;
    }
    if (res.count <= 0 || overtaken(svc, slot, req.gen)) return;

    try {
        // console::formatter prints itself when it goes out of scope.
        console::formatter msg;
        msg << "Dehum: scouted " << req.path << " -";
        for (int i = 0; i < res.count; ++i) {
            msg << (i ? "," : "") << " " << pfc::format_float(res.lines[i].frequency, 0, 3)
                << " Hz (" << (res.lines[i].viaCoherence ? "coherence" : "prominence") << ")";
        }
    } catch (...) {
        // Nothing escapes the thread over a log line.
    }

    slot.result.post(res);
}

//! Below the playback thread, and below declick's warm pass, which starts on
//! the same chunk as a scan does: a scout is worth having only on CPU time
//! nobody else needs. On a two-core machine at normal priority it stretched
//! the warm stall at a track change by about half.
void lowerPriority() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
}

void threadMain(Service * svc) {
    lowerPriority();
    std::vector<std::shared_ptr<Scout::Slot> > slots;
    std::unique_ptr<Request> req(new Request());
    while (!svc->quitting.load(std::memory_order_acquire)) {
        try {
            // Cleared before the slots are looked at: a request posted after
            // this sets it again, so none is slept through.
            svc->wake.wait();
            svc->wake.set_state(false);
            {
                std::lock_guard<std::mutex> lock(svc->slotLock);
                slots = svc->slots;
            }
            for (size_t i = 0; i < slots.size(); ++i) {
                Scout::Slot & slot = *slots[i];
                if (!slot.request.take(*req)) continue;
                // After the take, not before: the abort that came with this
                // request was meant for the one before it. A newer request's
                // abort cleared here is caught by overtaken() at the next chunk.
                slot.abort.reset();
                if (req->path[0] == 0 || slot.closed.load(std::memory_order_relaxed)) continue;
                if (svc->quitting.load(std::memory_order_relaxed)) break;
                serve(*svc, slot, *req);
            }
        } catch (...) {
            // Nothing escapes a thread entry point. A failed wait or a snapshot
            // with no memory for it: the next wake tries again.
        }
        slots.clear();
    }
    std::lock_guard<std::mutex> lock(svc->doneLock);
    svc->done = true;
    svc->doneCv.notify_all();
}

class scout_init_quit : public initquit {
public:
    void on_init() override {
        Service * svc = NULL;
        try {
            svc = new Service();
            svc->thread = std::thread(&threadMain, svc);
        } catch (...) {
            // No memory or no thread: no scouting. The detector still gets
            // there, just later.
            delete svc;
            return;
        }
        g_service.store(svc, std::memory_order_release);
    }

    void on_quit() override {
        Service * svc = g_service.load(std::memory_order_acquire);
        if (svc == NULL) return;
        // A scan still reading checks this per decoded chunk, and the aborts
        // get it out of blocking I/O, so the wait is one chunk's decode.
        svc->quitting.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(svc->slotLock);
            for (size_t i = 0; i < svc->slots.size(); ++i) svc->slots[i]->abort.abort();
        }
        svc->wake.set_state(true);

        bool done;
        {
            std::unique_lock<std::mutex> lock(svc->doneLock);
            done = svc->doneCv.wait_for(lock, kQuitWait, [svc] { return svc->done; });
        }
        if (done) svc->thread.join(); else svc->thread.detach();
    }
};

initquit_factory_t<scout_init_quit> g_scout_init_quit_factory;

} // anonymous namespace

// ---------------------------------------------------------------------------

Scout::Scout(const std::shared_ptr<Slot> & slot) : m_slot(slot) {}

std::unique_ptr<Scout> Scout::make() {
    Service * svc = g_service.load(std::memory_order_acquire);
    if (svc == NULL || svc->quitting.load(std::memory_order_relaxed)) return std::unique_ptr<Scout>();
    try {
        std::shared_ptr<Slot> slot = std::make_shared<Slot>();
        std::unique_ptr<Scout> scout(new Scout(slot));
        std::lock_guard<std::mutex> lock(svc->slotLock);
        svc->slots.push_back(slot);
        return scout;
    } catch (...) {
        // Out of memory. Scouting is an optimisation; without it the detector
        // still gets there, just later.
        return std::unique_ptr<Scout>();
    }
}

Scout::~Scout() {
    m_slot->closed.store(true, std::memory_order_relaxed);
    m_slot->abort.abort();
    Service * svc = g_service.load(std::memory_order_acquire);
    // The scout thread may still hold the slot in its snapshot; it lets go of
    // it after the scan it is in, which `closed` ends at the next chunk.
    std::lock_guard<std::mutex> lock(svc->slotLock);
    std::vector<std::shared_ptr<Slot> > & v = svc->slots;
    v.erase(std::remove(v.begin(), v.end(), m_slot), v.end());
}

void Scout::post(const char * path, uint32_t subsong, const dehum::Params & params) {
    Request & r = m_slot->staging;
    r.gen = ++m_gen;
    r.subsong = subsong;
    r.params = params;
    r.path[0] = 0;
    if (path != NULL) {
        const size_t n = std::strlen(path);
        if (n < kMaxPath) std::memcpy(r.path, path, n + 1);
    }
    // In this order: the abort is for the request before this one, and the
    // scout thread clears it only once it has taken this one.
    m_slot->wanted.store(r.gen, std::memory_order_relaxed);
    m_slot->abort.abort();
    m_slot->request.post(r);
    g_service.load(std::memory_order_acquire)->wake.set_state(true);
}

void Scout::start(const char * path, uint32_t subsong, const dehum::Params & params) {
    post(path, subsong, params);
}

void Scout::stop() {
    post(NULL, 0, dehum::Params());
}

int Scout::take(dehum::LineReport * out, int max) {
    Result & r = m_slot->taken;
    if (!m_slot->result.take(r) || r.gen != m_gen) return 0;
    int count = r.count;
    if (count > max) count = max;
    for (int i = 0; i < count; ++i) out[i] = r.lines[i];
    // Once: the mailbox reports a result fresh only the first time it is
    // taken. The lines are the Channel's business from here, and re-adopting
    // them every chunk would keep resetting the score of a line the detector
    // had already decided to let go of.
    return count;
}

} // namespace dehum_scout

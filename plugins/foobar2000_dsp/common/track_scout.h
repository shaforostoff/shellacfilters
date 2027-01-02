/* ========================================
 *  track_scout.h - reads the playing track's file ahead of the sound
 *
 *  Shared by the components that measure a track from its file (Dehum, Deverb).
 *  One thread does the reading for the whole component. It is made at start-up
 *  (initquit::on_init), not at a track change: making a thread on the playback
 *  thread takes the Windows loader lock, and whoever holds that holds playback.
 *  A track change only copies the path into a mailbox and sets an event - no
 *  allocation, no lock, no thread.
 *
 *  What is read and what comes of it is the component's: a Job, with
 *
 *      struct Params;   what the DSP sends along with the path; copied
 *      struct Answer;   what comes back; copied. Answer() is "nothing found"
 *      Job();           in on_init; may allocate what it keeps between tracks
 *      static void threadStart();     first thing on the scout thread
 *      void run(const char * path, uint32_t subsong, const Params &,
 *               const Ticket &, Answer &);
 *                       on the scout thread, one at a time. May throw whatever
 *                       the SDK does; the answer is then Answer().
 *
 *  and, in one .cpp of the component,
 *
 *      initquit_factory_t<track_scout::InitQuit<Job> > g_factory;
 *
 *  Include after the SDK.
 * ======================================== */

#ifndef FOO_DSP_COMMON_TRACK_SCOUT_H
#define FOO_DSP_COMMON_TRACK_SCOUT_H

#include "mailbox.h"

#include <stdint.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace track_scout {

//! Longest path a request carries, terminator included. A longer one is not
//! read: the request is copied, not allocated, on the playback thread.
const size_t kMaxPath = 4096;

//! A hung decoder must not hang foobar2000's exit with it. Past this, the
//! process ends with the scout thread still in it, which it survives: nothing
//! is unloaded until the process is gone.
const std::chrono::seconds kQuitWait(5);

//! How a running job learns that nobody waits for it any more.
struct Ticket {
    abort_callback &              abort;     //!< for the SDK calls that take one
    const std::atomic<bool> &     quitting;
    const std::atomic<bool> &     closed;
    const std::atomic<uint32_t> & wanted;
    uint32_t                      gen;

    //! The component is closing, the DSP that asked is gone, or it has asked for
    //! another track since. Look per decoded chunk: `abort` alone can miss one.
    bool overtaken() const {
        return quitting.load(std::memory_order_relaxed)
            || closed.load(std::memory_order_relaxed)
            || wanted.load(std::memory_order_relaxed) != gen;
    }
};

template <class Job> class InitQuit;

//! One DSP instance's side. All but make() and the destructor belong to the
//! playback thread; none of those allocates or locks, and only wait() waits.
template <class Job>
class Scout {
public:
    typedef typename Job::Params Params;
    typedef typename Job::Answer Answer;

    //! Allocates, and registers with the scout thread under a lock: once per DSP
    //! instance, never at a track change. Null if memory runs out or the
    //! component is closing.
    static std::unique_ptr<Scout> make() {
        Service * svc = s_service.load(std::memory_order_acquire);
        if (svc == NULL || svc->quitting.load(std::memory_order_relaxed)) return std::unique_ptr<Scout>();
        try {
            std::shared_ptr<Slot> slot = std::make_shared<Slot>();
            std::unique_ptr<Scout> scout(new Scout(slot));
            std::lock_guard<std::mutex> lock(svc->slotLock);
            svc->slots.push_back(slot);
            return scout;
        } catch (...) {
            return std::unique_ptr<Scout>();
        }
    }

    //! Cancels whatever is still being read for this instance and returns at once.
    ~Scout() {
        m_slot->closed.store(true, std::memory_order_relaxed);
        m_slot->abort.abort();
        Service * svc = s_service.load(std::memory_order_acquire);
        // The scout thread may still hold the slot in its snapshot; it lets go of
        // it after the job it is in, which `closed` ends at the next chunk.
        std::lock_guard<std::mutex> lock(svc->slotLock);
        std::vector<std::shared_ptr<Slot> > & v = svc->slots;
        v.erase(std::remove(v.begin(), v.end(), m_slot), v.end());
    }

    Scout(const Scout &) = delete;
    Scout & operator=(const Scout &) = delete;

    //! Read this track; cancels the request before it. `subsong` is the index
    //! from the track's playable_location, so that cuesheet tracks and
    //! multi-subsong formats land on the right audio.
    void start(const char * path, uint32_t subsong, const Params & params = Params()) {
        post(path, subsong, params);
    }
    //! Nothing to read; cancels, so that nothing found for that is handed over.
    void stop() { post(NULL, 0, Params()); }

    //! True once per start(), when it is done: poll it per chunk.
    bool take(Answer & out) {
        Result & r = m_slot->taken;
        if (!m_slot->result.take(r) || r.gen != m_gen) return false;
        out = r.answer;
        return true;
    }

    //! Waits up to `seconds` for that, or until `abort`.
    bool wait(Answer & out, double seconds, abort_callback & abort) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        for (;;) {
            if (take(out)) return true;
            if (abort.is_aborting() || std::chrono::steady_clock::now() >= end) return false;
            // A result of the request before this one can set it too, early: take()
            // then says no, so clear it and look again.
            if (m_slot->done.wait_for(0.02)) {
                m_slot->done.set_state(false);
                if (take(out)) return true;
            }
        }
    }

private:
    friend class InitQuit<Job>;

    //! An empty path asks for nothing, which cancels the request before it.
    struct Request {
        uint32_t gen = 0;
        uint32_t subsong = 0;
        Params   params = Params();
        char     path[kMaxPath] = {};
    };

    struct Result {
        uint32_t gen = 0;
        Answer   answer = Answer();
    };

    //! One DSP instance's line to the scout thread. Each mailbox has one writer
    //! and one reader: requests from that instance's playback thread to the scout
    //! thread, results the other way.
    struct Slot {
        rt::Mailbox<Request>  request;
        rt::Mailbox<Result>   result;
        //! The request last posted; see Ticket::overtaken().
        std::atomic<uint32_t> wanted{0};
        //! Set by the playback thread ahead of every request, to get a job for the
        //! previous one out of blocking I/O; reset by the scout thread once it has
        //! taken the new one.
        abort_callback_impl   abort;
        std::atomic<bool>     closed{false};
        pfc::event            done;      //!< set with every result

        Request staging;   //!< the playback thread's, so a request is not built on its stack
        Result  taken;     //!< same, for take()
    };

    struct Service {
        pfc::event wake;
        std::atomic<bool> quitting{false};

        std::mutex slotLock;   //!< DSP construction and destruction, and the thread's snapshot
        std::vector<std::shared_ptr<Slot> > slots;

        Job job;               //!< the scout thread's own

        std::thread thread;
        std::mutex doneLock;
        std::condition_variable doneCv;
        bool done = false;
    };

    //! Set once in on_init and never freed: a DSP that outlives on_quit, or a
    //! scout thread that does, must still find it.
    static std::atomic<Service *> s_service;

    explicit Scout(const std::shared_ptr<Slot> & slot) : m_slot(slot) {}

    void post(const char * path, uint32_t subsong, const Params & params) {
        Request & r = m_slot->staging;
        r.gen = ++m_gen;
        r.subsong = subsong;
        r.params = params;
        r.path[0] = 0;
        if (path != NULL) {
            const size_t n = std::strlen(path);
            if (n < kMaxPath) std::memcpy(r.path, path, n + 1);
        }
        m_slot->done.set_state(false);
        // In this order: the abort is for the request before this one, and the
        // scout thread clears it only once it has taken this one.
        m_slot->wanted.store(r.gen, std::memory_order_relaxed);
        m_slot->abort.abort();
        m_slot->request.post(r);
        s_service.load(std::memory_order_acquire)->wake.set_state(true);
    }

    //! Posts an answer whatever happens, if it is still wanted: the DSP may be
    //! waiting for it.
    static void serve(Service & svc, Slot & slot, const Request & req) {
        const Ticket ticket = { slot.abort, svc.quitting, slot.closed, slot.wanted, req.gen };
        Result res;
        res.gen = req.gen;
        try {
            svc.job.run(req.path, req.subsong, req.params, ticket, res.answer);
        } catch (...) {
            res.answer = Answer();   // unreadable, unsupported or cancelled
        }
        if (ticket.overtaken()) return;
        slot.result.post(res);
        slot.done.set_state(true);
    }

    static void threadMain(Service * svc) {
        Job::threadStart();
        std::vector<std::shared_ptr<Slot> > slots;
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
                    Slot & slot = *slots[i];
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

    std::shared_ptr<Slot> m_slot;
    uint32_t m_gen = 0;   //!< the request last posted
};

template <class Job>
std::atomic<typename Scout<Job>::Service *> Scout<Job>::s_service(nullptr);

//! Makes the component's scout thread, and stops it.
template <class Job>
class InitQuit : public initquit {
    typedef Scout<Job> S;
public:
    void on_init() override {
        typename S::Service * svc = NULL;
        try {
            svc = new typename S::Service();
            svc->thread = std::thread(&S::threadMain, svc);
        } catch (...) {
            // No memory or no thread: no scouting, and make() returns null.
            delete svc;
            return;
        }
        S::s_service.store(svc, std::memory_order_release);
    }

    void on_quit() override {
        typename S::Service * svc = S::s_service.load(std::memory_order_acquire);
        if (svc == NULL) return;
        // A job still reading checks this per decoded chunk, and the aborts get it
        // out of blocking I/O, so the wait is one chunk's decode.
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

} // namespace track_scout

#endif // FOO_DSP_COMMON_TRACK_SCOUT_H

/* ========================================
 *  foo_dsp_deverb - track scout. See deverb_scout.h.
 * ======================================== */

#include "stdafx.h"

#include "deverb_scout.h"

#include "mailbox.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace deverb_scout {

namespace {

const size_t kMaxPath = 4096;
//! Enough of a long recording to know its reverb, and a bound on the memory.
const double kSecondsToRead = 360.0;
const size_t kRemembered = 32;

struct Request {
    uint32_t gen;
    uint32_t subsong;
    char     path[kMaxPath];
};

struct Result {
    uint32_t        gen = 0;
    deverb::Profile profile;
};

} // anonymous namespace

struct Scout::Slot {
    rt::Mailbox<Request>  request;
    rt::Mailbox<Result>   result;
    std::atomic<uint32_t> wanted{0};
    abort_callback_impl   abort;     //!< of the scan in hand; reset by the scout thread
    std::atomic<bool>     closed{false};
    pfc::event            done;      //!< set with every result

    Request staging;
    Result  taken;
};

namespace {

struct Remembered {
    std::string     path;
    uint32_t        subsong;
    t_filestats     stats;
    deverb::Profile profile;
};

struct Service {
    pfc::event wake;
    std::atomic<bool> quitting{false};

    std::mutex slotLock;
    std::vector<std::shared_ptr<Scout::Slot> > slots;

    std::vector<Remembered> memory;  //!< the scout thread's own, newest last

    std::thread thread;
    std::mutex doneLock;
    std::condition_variable doneCv;
    bool done = false;
};

std::atomic<Service *> g_service(nullptr);

const std::chrono::seconds kQuitWait(5);

bool overtaken(const Service & svc, const Scout::Slot & slot, uint32_t gen) {
    return svc.quitting.load(std::memory_order_relaxed)
        || slot.closed.load(std::memory_order_relaxed)
        || slot.wanted.load(std::memory_order_relaxed) != gen;
}

//! Throws whatever the SDK does. False: overtaken, or nothing in the file.
bool scan(const Service & svc, Scout::Slot & slot, const Request & req, deverb::Profile & out) {
    abort_callback & abort = slot.abort;
    service_ptr_t<input_decoder> decoder;
    input_entry::g_open_for_decoding(decoder, service_ptr_t<file>(), req.path, abort);
    double seconds = 0.0;
    try {
        file_info_impl info;
        decoder->get_info(req.subsong, info, abort);
        seconds = info.get_length();
    } catch (exception_aborted const &) { throw; } catch (...) {}   // only saves memory
    decoder->initialize(req.subsong, input_flag_simpledecode, abort);

    deverb::scoped_flush_denormals ftz;
    deverb::Analyzer analyzer;
    unsigned rate = 0;
    uint64_t wanted = 0, read = 0;
    audio_chunk_impl chunk;
    while (decoder->run(chunk, abort)) {
        if (overtaken(svc, slot, req.gen)) return false;
        const unsigned channels = chunk.get_channels(), sr = chunk.get_sample_rate();
        size_t frames = chunk.get_sample_count();
        if (channels == 0 || sr < 8000 || frames == 0 || chunk.get_data() == NULL) continue;
        if (rate == 0) {
            rate = sr;
            wanted = (uint64_t)(kSecondsToRead * sr);
            // A second over: the length can be rounded, and growing means a copy.
            analyzer.configure(rate, seconds > 0.0 ? (size_t)(std::min(seconds + 1.0, kSecondsToRead) * sr) : 0);
        } else if (sr != rate) {
            break;
        }
        frames = (size_t)std::min<uint64_t>(frames, wanted - read);
        analyzer.push(chunk.get_data(), frames, channels);
        read += frames;
        if (read >= wanted) break;
    }
    if (rate == 0) return false;
    analyzer.finish(out);
    return !overtaken(svc, slot, req.gen);
}

void log(const Request & req, const deverb::Profile & p) {
    try {
        console::formatter msg;
        float g[deverb::kBands];
        msg << "Deverb: " << pfc::string_filename_ext(req.path) << " - ";
        msg << (p.gate(false, g) ? "strong tail (" : p.gate(true, g) ? "slight tail (" : "no tail (")
            << pfc::format_float(p.tailDb(), 0, 1) << " dB), ";
        if (p.echoLag > 0) msg << "echo at " << pfc::format_float(1000.0 * p.echoLag / p.rate, 0, 1) << " ms";
        else msg << "no echo";
    } catch (...) {}
}

//! Always posts an answer, even an empty one: the DSP may be waiting for it.
void serve(Service & svc, Scout::Slot & slot, const Request & req) {
    Result res;
    res.gen = req.gen;
    try {
        if (!filesystem::g_is_remote_or_unrecognized(req.path)) {
            t_filestats stats = filestats_invalid;
            bool writable = false;
            try { filesystem::g_get_stats(req.path, stats, writable, slot.abort); } catch (exception_aborted const &) { throw; } catch (...) {}
            std::vector<Remembered> & mem = svc.memory;
            size_t i = 0;
            while (i < mem.size() && !(mem[i].subsong == req.subsong && mem[i].path == req.path
                                       && mem[i].stats == stats)) ++i;
            if (i < mem.size()) {
                res.profile = mem[i].profile;
                std::rotate(mem.begin() + i, mem.begin() + i + 1, mem.end());
            } else if (scan(svc, slot, req, res.profile)) {
                log(req, res.profile);
                if (mem.size() >= kRemembered) mem.erase(mem.begin());
                const Remembered r = { req.path, req.subsong, stats, res.profile };
                mem.push_back(r);
            } else {
                res.profile = deverb::Profile();
            }
        }
    } catch (...) {
        res.profile = deverb::Profile();   // unreadable, unsupported or cancelled
    }
    if (overtaken(svc, slot, req.gen)) return;
    slot.result.post(res);
    slot.done.set_state(true);
}

void threadMain(Service * svc) {
    // Normal priority, unlike dehum's: playback is waiting for the answer.
    std::vector<std::shared_ptr<Scout::Slot> > slots;
    std::unique_ptr<Request> req(new Request());
    while (!svc->quitting.load(std::memory_order_acquire)) {
        try {
            svc->wake.wait();
            svc->wake.set_state(false);
            {
                std::lock_guard<std::mutex> lock(svc->slotLock);
                slots = svc->slots;
            }
            for (size_t i = 0; i < slots.size(); ++i) {
                Scout::Slot & slot = *slots[i];
                if (!slot.request.take(*req)) continue;
                slot.abort.reset();   // after the take; see dehum_scout.cpp
                if (req->path[0] == 0 || slot.closed.load(std::memory_order_relaxed)) continue;
                if (svc->quitting.load(std::memory_order_relaxed)) break;
                serve(*svc, slot, *req);
            }
        } catch (...) {}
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
            svc->memory.reserve(kRemembered);
            svc->thread = std::thread(&threadMain, svc);
        } catch (...) {
            delete svc;
            return;
        }
        g_service.store(svc, std::memory_order_release);
    }

    void on_quit() override {
        Service * svc = g_service.load(std::memory_order_acquire);
        if (svc == NULL) return;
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
        return std::unique_ptr<Scout>();
    }
}

Scout::~Scout() {
    m_slot->closed.store(true, std::memory_order_relaxed);
    m_slot->abort.abort();
    Service * svc = g_service.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lock(svc->slotLock);
    std::vector<std::shared_ptr<Slot> > & v = svc->slots;
    v.erase(std::remove(v.begin(), v.end(), m_slot), v.end());
}

void Scout::post(const char * path, uint32_t subsong) {
    Request & r = m_slot->staging;
    r.gen = ++m_gen;
    r.subsong = subsong;
    r.path[0] = 0;
    if (path != NULL) {
        const size_t n = std::strlen(path);
        if (n < kMaxPath) std::memcpy(r.path, path, n + 1);
    }
    m_slot->done.set_state(false);
    m_slot->wanted.store(r.gen, std::memory_order_relaxed);
    m_slot->abort.abort();
    m_slot->request.post(r);
    g_service.load(std::memory_order_acquire)->wake.set_state(true);
}

void Scout::start(const char * path, uint32_t subsong) { post(path, subsong); }
void Scout::stop() { post(NULL, 0); }

bool Scout::take(deverb::Profile & out) {
    Result & r = m_slot->taken;
    if (!m_slot->result.take(r) || r.gen != m_gen) return false;
    out = r.profile;
    return true;
}

bool Scout::wait(deverb::Profile & out, double seconds, abort_callback & abort) {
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

} // namespace deverb_scout

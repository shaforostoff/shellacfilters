/* ========================================
 *  foo_dsp_deverb - track scout. See deverb_scout.h.
 * ======================================== */

#include "stdafx.h"

#include "deverb_scout.h"

#include <algorithm>

namespace deverb_scout {

namespace {

//! Enough of a long recording to know its reverb, and a bound on the memory.
const double kSecondsToRead = 360.0;
const size_t kRemembered = 32;

//! Throws whatever the SDK does. False: overtaken, or nothing in the file.
bool scan(const char * path, uint32_t subsong, const track_scout::Ticket & ticket, deverb::Profile & out) {
    abort_callback & abort = ticket.abort;
    service_ptr_t<input_decoder> decoder;
    input_entry::g_open_for_decoding(decoder, service_ptr_t<file>(), path, abort);
    double seconds = 0.0;
    try {
        file_info_impl info;
        decoder->get_info(subsong, info, abort);
        seconds = info.get_length();
    } catch (exception_aborted const &) { throw; } catch (...) {}   // only saves memory
    decoder->initialize(subsong, input_flag_simpledecode, abort);

    deverb::scoped_flush_denormals ftz;
    deverb::Analyzer analyzer;
    unsigned rate = 0;
    uint64_t wanted = 0, read = 0;
    audio_chunk_impl chunk;
    while (decoder->run(chunk, abort)) {
        if (ticket.overtaken()) return false;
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
    return !ticket.overtaken();
}

void log(const char * path, const deverb::Profile & p) {
    try {
        console::formatter msg;
        float g[deverb::kBands];
        msg << "Deverb: " << pfc::string_filename_ext(path) << " - ";
        msg << (p.gate(false, g) ? "strong tail (" : p.gate(true, g) ? "slight tail (" : "no tail (")
            << pfc::format_float(p.tailDb(), 0, 1) << " dB), ";
        if (p.echoLag > 0) msg << "echo at " << pfc::format_float(1000.0 * p.echoLag / p.rate, 0, 1) << " ms";
        else msg << "no echo";
    } catch (...) {}
}

initquit_factory_t<track_scout::InitQuit<Job> > g_scout_init_quit_factory;

} // anonymous namespace

Job::Job() { m_memory.reserve(kRemembered); }

void Job::run(const char * path, uint32_t subsong, const Params &,
              const track_scout::Ticket & ticket, deverb::Profile & out) {
    if (filesystem::g_is_remote_or_unrecognized(path)) return;
    t_filestats stats = filestats_invalid;
    bool writable = false;
    try { filesystem::g_get_stats(path, stats, writable, ticket.abort); } catch (exception_aborted const &) { throw; } catch (...) {}
    std::vector<Remembered> & mem = m_memory;
    size_t i = 0;
    while (i < mem.size() && !(mem[i].subsong == subsong && mem[i].path == path && mem[i].stats == stats)) ++i;
    if (i < mem.size()) {
        out = mem[i].profile;
        std::rotate(mem.begin() + i, mem.begin() + i + 1, mem.end());
    } else if (scan(path, subsong, ticket, out)) {
        log(path, out);
        if (mem.size() >= kRemembered) mem.erase(mem.begin());
        const Remembered r = { path, subsong, stats, out };
        mem.push_back(r);
    } else {
        out = deverb::Profile();
    }
}

} // namespace deverb_scout

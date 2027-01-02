/* ========================================
 *  foo_dsp_dehum - track scout
 *
 *  See dehum_scout.h for why this exists.
 * ======================================== */

#include "stdafx.h"

#include "dehum_scout.h"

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
         const track_scout::Ticket & ticket, dehum::LineReport * out, int max) {
    abort_callback & abort = ticket.abort;
    service_ptr_t<input_decoder> decoder;
    input_entry::g_open_for_decoding(decoder, service_ptr_t<file>(), path, abort);

    // Not input_flag_playback: this is not the playing decoder, and the flag
    // turns on buffering behaviour meant for one.
    decoder->initialize(subsong, input_flag_simpledecode, abort);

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
            if (ticket.overtaken()) return 0;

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

initquit_factory_t<track_scout::InitQuit<Job> > g_scout_init_quit_factory;

} // anonymous namespace

//! Below the playback thread, and below declick's warm pass, which starts on
//! the same chunk as a scan does: a scout is worth having only on CPU time
//! nobody else needs. On a two-core machine at normal priority it stretched
//! the warm stall at a track change by about half.
void Job::threadStart() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
}

//! Unreadable, unsupported and cancelled throw out of here. Nothing worth telling
//! the user about: the detector carries on.
void Job::run(const char * path, uint32_t subsong, const Params & params,
              const track_scout::Ticket & ticket, Answer & out) {
    if (!worthScouting(path)) return;
    out.count = scan(path, subsong, params, ticket, out.lines, (int)dehum::kMaxLines);
    if (out.count <= 0 || ticket.overtaken()) return;

    try {
        // console::formatter prints itself when it goes out of scope.
        console::formatter msg;
        msg << "Dehum: scouted " << path << " -";
        for (int i = 0; i < out.count; ++i) {
            msg << (i ? "," : "") << " " << pfc::format_float(out.lines[i].frequency, 0, 3)
                << " Hz (" << (out.lines[i].viaCoherence ? "coherence" : "prominence") << ")";
        }
    } catch (...) {
        // Nothing escapes the thread over a log line.
    }
}

} // namespace dehum_scout

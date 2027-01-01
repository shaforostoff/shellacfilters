/* ========================================
 *  foo_dsp_paraeq - the Opus decoder for womic_capture.h: foobar2000's own
 *
 *  Opened the way a Matroska file's Opus track is, with an OpusHead made up
 *  for 48 kHz mono and no pre-skip.
 * ======================================== */

#include "stdafx.h"

#include "womic_decoder.h"

#include <memory>

womic_capture::Capture::Decode womic_decoder(std::wstring & error)
{
    static const uint8_t head[19] = {
        'O', 'p', 'u', 's', 'H', 'e', 'a', 'd',
        1,                          // version
        1,                          // channels
        0, 0,                       // pre-skip
        0x80, 0xBB, 0, 0,           // 48000
        0, 0,                       // gain
        0                           // mapping family
    };
    packet_decoder::matroska_setup setup = {};
    setup.codec_id = "A_OPUS";
    setup.sample_rate = setup.sample_rate_output = 48000;
    setup.channels = 1;
    setup.codec_private = head;
    setup.codec_private_size = sizeof head;

    packet_decoder::ptr dec;
    try {
        packet_decoder::g_open(dec, true, packet_decoder::owner_matroska, 0, &setup, sizeof setup, fb2k::noAbort);
    } catch (std::exception const & e) {
        error = L"foobar2000 could not open its Opus decoder: ";
        error += pfc::stringcvt::string_wide_from_utf8(e.what()).get_ptr();
        return nullptr;
    }
    const size_t padding = dec->initPadding();

    return [dec, padding, in = std::vector<uint8_t>(), chunk = std::make_shared<audio_chunk_impl>()]
           (const uint8_t * data, size_t size, std::vector<float> & out) mutable {
        try {
            in.assign(data, data + size);
            in.resize(size + padding, 0);
            chunk->reset();
            dec->decode(in.data(), size, *chunk, fb2k::noAbort);
            if (chunk->is_empty()) return true;     // the decoder holding back its first packet
            if (chunk->get_sample_rate() != 48000) return false;
            const unsigned ch = chunk->get_channels();
            const audio_sample * p = chunk->get_data();
            for (size_t n = chunk->get_sample_count(); n > 0; --n) {
                audio_sample s = 0;
                for (unsigned c = 0; c < ch; ++c) s += *p++;
                out.push_back((float)(s / ch));
            }
            return true;
        } catch (std::exception const &) {
            return false;
        }
    };
}

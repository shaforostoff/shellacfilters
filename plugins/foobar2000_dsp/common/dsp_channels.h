/* ========================================
 *  dsp_channels.h - a core's Channels, one per channel of the stream
 *
 *  Shared by the Declick, Dehum and ParaEQ wrappers. No SDK in here.
 * ======================================== */

#ifndef FOO_DSP_COMMON_DSP_CHANNELS_H
#define FOO_DSP_COMMON_DSP_CHANNELS_H

#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace dsp_channels {

template <class Channel>
using List = std::vector<std::unique_ptr<Channel> >;

//! `count` new channels configured with `cfg` in place of those in `out`.
//! False, with `out` empty, if there is no memory for them.
template <class Channel, class Config>
bool build(List<Channel> & out, unsigned count, const Config & cfg) {
    List<Channel> made;
    try {
        // Sized once: a vector that can grow brings its reallocation along.
        List<Channel>(count).swap(made);
        for (auto & channel : made) {
            channel.reset(new Channel());
            channel->configure(cfg);
        }
    } catch (const std::bad_alloc &) {
        out.clear();
        return false;
    }
    out.swap(made);
    return true;
}

//! Interleaved audio through a core that works in place, two channels at a
//! time, which runs their filters side by side: see the cores' processPair().
//! Same output as one at a time.
template <class Channel, class Sample>
void processInPlace(List<Channel> & chan, Sample * data, size_t frames) {
    const size_t channels = chan.size();
    size_t c = 0;
    for (; c + 1 < channels; c += 2)
        Channel::processPair(*chan[c], data + c, *chan[c + 1], data + c + 1, frames, channels);
    if (c < channels) chan[c]->process(data + c, frames, channels);
}

} // namespace dsp_channels

#endif // FOO_DSP_COMMON_DSP_CHANNELS_H

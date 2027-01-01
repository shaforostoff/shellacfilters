/* ========================================
 *  ParaEQ Audio Unit - the Opus decoder for womic_capture.h: AudioToolbox's,
 *  where the foobar2000 component uses foobar2000's
 *
 *  From EmbraceNG, MIT as is the rest. WO Mic sends 48 kHz mono, one packet of
 *  20 ms at a time.
 * ======================================== */

#include "womic_decoder.h"

#include <AudioToolbox/AudioToolbox.h>

#include <memory>
#include <string>

namespace {

// The longest packet Opus allows, 120 ms at 48 kHz
const UInt32 kMaxFrames = 5760;

struct Feed {
    const uint8_t *data;
    UInt32         size;
    AudioStreamPacketDescription desc;
    bool           given;
};

OSStatus sSupply(AudioConverterRef, UInt32 *ioPackets, AudioBufferList *io,
                 AudioStreamPacketDescription **outDesc, void *user)
{
    Feed *feed = (Feed *)user;

    // One packet per call to the decoder.  The status is what tells the
    // converter it has had it, rather than an error that reaches the caller.
    if (feed->given) {
        *ioPackets = 0;
        return 1;
    }

    feed->given = true;
    feed->desc.mStartOffset = 0;
    feed->desc.mVariableFramesInPacket = 0;
    feed->desc.mDataByteSize = feed->size;

    io->mNumberBuffers = 1;
    io->mBuffers[0].mNumberChannels = 1;
    io->mBuffers[0].mData = (void *)feed->data;
    io->mBuffers[0].mDataByteSize = feed->size;
    if (outDesc) *outDesc = &feed->desc;
    *ioPackets = 1;

    return noErr;
}

} // anonymous namespace


womic_capture::Capture::Decode womic_decoder(std::string & error)
{
    AudioStreamBasicDescription in = {0}, out = {0};

    in.mSampleRate       = 48000;
    in.mFormatID         = kAudioFormatOpus;
    in.mChannelsPerFrame = 1;
    in.mFramesPerPacket  = 960;

    out.mSampleRate       = 48000;
    out.mFormatID         = kAudioFormatLinearPCM;
    out.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    out.mChannelsPerFrame = 1;
    out.mBitsPerChannel   = 32;
    out.mBytesPerFrame    = 4;
    out.mBytesPerPacket   = 4;
    out.mFramesPerPacket  = 1;

    AudioConverterRef converter = NULL;
    OSStatus err = AudioConverterNew(&in, &out, &converter);

    if (err != noErr || !converter) {
        error = "This Mac could not open an Opus decoder (error " + std::to_string((int)err) + ").";
        return nullptr;
    }

    std::shared_ptr<OpaqueAudioConverter> owner(converter, [](AudioConverterRef c) { AudioConverterDispose(c); });

    return [owner](const uint8_t *data, size_t size, std::vector<float> &pcm) -> bool {
        if (!data || size == 0 || size > 0xFFFF) return false;

        Feed feed = { data, (UInt32)size, {}, false };

        const size_t at = pcm.size();
        pcm.resize(at + kMaxFrames);

        AudioBufferList list;
        list.mNumberBuffers = 1;
        list.mBuffers[0].mNumberChannels = 1;
        list.mBuffers[0].mData = pcm.data() + at;
        list.mBuffers[0].mDataByteSize = kMaxFrames * sizeof(float);

        UInt32 frames = kMaxFrames;
        OSStatus status = AudioConverterFillComplexBuffer(owner.get(), sSupply, &feed, &frames, &list, NULL);

        pcm.resize(at + frames);

        // 1 is sSupply saying it had nothing more, after the packet went in.
        // Nothing out is a packet it could not use: unlike foobar2000's,
        // this decoder does not hold the first one back, so a false here
        // has womic_capture put silence in its place and the timing holds.
        return (status == noErr || status == 1) && frames > 0;
    };
}

/* ========================================
 *  Deverb - takes added reverberation off transfers.
 *
 *  Reissues of old records were often run through a plate, a chamber or a
 *  digital unit. Measured on 28 of them against dry transfers of the same
 *  takes, that leaves two different things in the sound:
 *
 *  - A tail: 10-20 dB below the music and 2-5 s long, so it is heard in the
 *    gaps. It cannot be subtracted as a waveform, since the unit is not known,
 *    but its level can be predicted from what was played: power, delayed 70 ms
 *    and averaged with the decay of the tail. Each bin is turned down by as
 *    much of it as that prediction explains.
 *  - An echo: one repeat at a fixed delay (115.7 ms on four of the 28, with two
 *    different orchestras), fed back. That one is a linear filter, so it is
 *    subtracted as a waveform, and the music under it is left whole. How much
 *    of it there is changes within a song (on Tabaco, 1944, it more than doubles
 *    after 45 s), so its level is followed as the song plays.
 *
 *  Both are read off the record itself, over the whole track, by Analyzer:
 *
 *  - The tail's level is the lower edge of the sound. A tail is a floor the
 *    level cannot fall through, so a low quantile of it, regressed on a fast
 *    and a slow decay, gives the slow one's weight: -17 to -22 dB on
 *    strongly reverberated copies, mostly below -27 dB on dry ones. Only a track
 *    with a strong tail is touched, unless Params::slight asks for the rest; the
 *    others are left as they are - to the bit.
 *  - The echo is a peak in the autocorrelation of the whitened sound.
 *
 *  Engine computes what is to be removed and subtracts it from the input.
 * ======================================== */

#ifndef DEVERB_CORE_H
#define DEVERB_CORE_H

#include <stddef.h>
#include <stdint.h>

#include <vector>

namespace deverb {

enum {
    kBands   = 12,      //!< bands the tail is measured in
    kWhite   = 32,      //!< taps of the whitener the echo is followed with
    kMaxFir  = 1025,    //!< longest echo filter, for 192 kHz
    kDelay   = 6,       //!< hops before sound counts as tail: 70 ms
    kSegs    = 4        //!< hops in a transform
};

struct Params {
    float strength = 0.5f;  //!< 0..1; 0.5 takes off the tail as measured, 0 none of it
    float maxCut   = 10.0f; //!< dB; the furthest any bin is turned down
    bool  slight   = false; //!< act on faint reverb too, not only on a strong tail
    bool  echo     = true;  //!< cancel a distinct echo
    bool  delta    = false; //!< output what is removed

    static Params defaults() { return Params(); }
    void sanitize();
    bool operator==(const Params & o) const {
        return strength == o.strength && maxCut == o.maxCut && slight == o.slight
            && echo == o.echo && delta == o.delta;
    }
    bool operator!=(const Params & o) const { return !(*this == o); }
};

//! What was measured on a track. Plain data: it crosses threads in a mailbox.
struct Profile {
    bool     valid = false;
    unsigned rate  = 0;
    float    fast[kBands] = {};     //!< weight of the 0.8 s decay, power
    float    slow[kBands] = {};     //!< weight of the 3.5 s decay, same
    float    slowDb[kBands] = {};   //!< the slow one in dB: what the gate goes by
    int      echoLag = 0;           //!< samples at `rate`; 0 = no echo
    float    echoScore = 0.0f;      //!< how far the best peak stands out; kEchoScore counts
    int      firLen = 0;            //!< odd; the middle tap sits at echoLag, the oldest sample's is first
    float    fir[kMaxFir] = {};
    float    white[kWhite] = {};    //!< predictor of the sound, newest sample last
    float    echoStart = 1.0f;      //!< share of the echo that is there as the track opens

    //! How far each band counts as reverberated, 0..1. False: none does.
    bool  gate(bool slight, float * g) const;
    //! The tail of the track in one figure: the mean of its three strongest bands.
    float tailDb() const;
};

//! Complex FFT, float, size a power of two from 16, unscaled. Stockham, radix 4,
//! split arrays.
class Fft {
public:
    void configure(int n);
    int  size() const { return m_n; }
    //! Forward transform in place. The inverse is run(im, re).
    void run(float * re, float * im);
private:
    int m_n = 0;
    std::vector<float> m_mem;
};

//! Transform length for a rate: 46 ms at 44.1 kHz.
int fftSize(unsigned rate);

//! Reads a whole track, then says what is on it. Not for the audio thread.
class Analyzer {
public:
    //! `expected`: frames that will come, if known; saves memory, not binding.
    void configure(unsigned rate, size_t expected = 0);
    //! Interleaved. Only the first two channels are looked at.
    template <class S> void push(const S * in, size_t frames, unsigned channels);
    //! Settles it. Call once; configure() starts over.
    void finish(Profile & out);

private:
    void frame();
    void measureTail(Profile & out);
    void measureEcho(Profile & out);

    unsigned m_rate = 0;
    int m_n = 0, m_hop = 0, m_fill = 0;
    Fft m_fft;
    std::vector<float> m_win, m_l, m_r, m_re, m_im, m_half;
    struct Bin { int k; int band; };
    std::vector<Bin>   m_bins;
    std::vector<float> m_pow;   //!< frames x bins
    std::vector<float> m_lev;   //!< per frame
    std::vector<float> m_mono;  //!< whole track; the echo is searched in it
};

//! The processor. Everything is allocated in configure(), nothing after it.
class Engine {
public:
    Engine() {}
    Engine(const Engine &) = delete;
    Engine & operator=(const Engine &) = delete;

    bool configure(unsigned rate, unsigned channels, const Params & p);
    void setParams(const Params & p);
    //! `glide`: fade to it, for a profile that arrives after the sound started.
    void setProfile(const Profile & p, bool glide);
    void reset();

    //! Samples the output is behind, beyond the hop being filled.
    int  latency() const { return m_n - m_hop; }
    int  pending() const { return m_fill; }
    int  hop() const { return m_hop; }

    //! Takes up to hop() - pending() frames; returns how many it took. When
    //! that completes a hop, *ready is set and out() holds hop() frames. A null
    //! `in` is silence.
    template <class S> size_t push(const S * in, size_t frames, bool * ready);
    const double * out() const { return &m_out[0]; }   //!< interleaved

private:
    void runHop();
    bool cancelEcho();
    void transform(unsigned c);
    void gains();
    void addRemoved(unsigned c);
    void target();

    Params   m_params;
    Profile  m_prof;
    unsigned m_rate = 0, m_ch = 0;
    int m_n = 0, m_hop = 0, m_fill = 0;
    int m_half = 0, m_wide = 0;    //!< bins, and the same rounded up to whole registers
    float m_floor = 0.32f;
    float m_a1 = 0, m_a2 = 0;
    float m_open = 1, m_close = 1; //!< how fast a gain goes up, and down
    bool  m_idle = true;           //!< weights all zero: nothing to transform
    Fft m_fft;

    // Rings of kSegs hops per channel; m_seg is the newest, the one after it the oldest.
    int m_seg = 0;
    std::vector<double> m_in;      //!< ch x n: the input
    std::vector<double> m_out;     //!< ch x hop, interleaved
    std::vector<double> m_sums;    //!< running sums over bins: tail, then sound

    std::vector<float> m_mem;      //!< holds all of the following
    float * m_win = nullptr;
    float * m_re = nullptr, * m_im = nullptr;
    float * m_pw = nullptr, * m_p3 = nullptr, * m_gain = nullptr;   //!< per bin
    float * m_lg = nullptr;        //!< log gain, two bins of margin each side
    float * m_keep = nullptr;      //!< the gain, as evened out over time
    float * m_k1 = nullptr, * m_k2 = nullptr, * m_g1 = nullptr, * m_g2 = nullptr; //!< weights per bin: now, and wanted
    float * m_pred = nullptr;      //!< ch x hop: the echo
    float * m_state = nullptr;     //!< the rest is what reset() clears
    size_t  m_stateLen = 0;
    float * m_clean = nullptr;     //!< ch x n, ring: what the transform sees, echo taken off
    float * m_ola = nullptr;       //!< ch x n, ring: removed part, overlap-added
    float * m_sm = nullptr;
    float * m_t1 = nullptr, * m_t2 = nullptr;   //!< the two tails
    float * m_hist = nullptr;      //!< kDelay x bins of smoothed power
    int m_histPos = 0;

    // echo
    float * m_past = nullptr;      //!< first channel's prediction: kWhite old samples, then the hop
    float * m_line = nullptr;      //!< ch x m_lineLen: the input's past, up to m_lineEnd
    int   m_lineLen = 0, m_lineEnd = 0;
    int   m_reach = 0;             //!< how much of the past has to be there
    float m_echoGain = 0.0f;
    double m_exy = 0.0, m_eyy = 0.0, m_heard = 0.0;   //!< how much of the echo is there; see cancelEcho()
};

extern const float kEchoScore;

//! Sets flush-to-zero for the scope.
class scoped_flush_denormals {
public:
    scoped_flush_denormals();
    ~scoped_flush_denormals();
private:
    unsigned m_old;
};

} // namespace deverb

#endif // DEVERB_CORE_H

/* ========================================
 *  foo_dsp_declick - portable DSP core
 *
 *  A detect-and-interpolate declicker for mono/stereo transfers of shellac and
 *  vinyl. This is the classic autoregressive approach (Vaseghi, Godsill &
 *  Rayner) and it is what dedicated declick tools do:
 *
 *    1. Fit an AR model to a block of audio.
 *    2. Clicks are broadband impulses, so they blow up the AR prediction
 *       residual while music does not. Threshold the residual against a robust
 *       local scale, with hysteresis so the whole burst is captured.
 *    3. Replace the flagged samples with the least squares interpolation
 *       implied by the model and the surrounding good audio - reconstruct what
 *       the waveform should have been, rather than smoothing what is there.
 *
 *  Step 3 is what Airwindows DeCrackle has no equivalent of, and step 2 is why
 *  DeCrackle cannot work on mono material at all: its detector keys on the
 *  L*R cross product, which collapses to x^2 when both channels are the same.
 *
 *  No foobar2000, VST or Win32 dependency, so the maths can be tested against
 *  the Python reference implementation directly.
 * ======================================== */

#ifndef DECLICK_CORE_H
#define DECLICK_CORE_H

#include <stddef.h>
#include <stdint.h>

#include <new>
#include <vector>

namespace declick {

enum {
    kMinOrder = 8,
    //! 256 rather than 64 because model order turned out to be the one lever
    //! that clearly pays: measured against injected-click ground truth, order
    //! 128 takes whole-file error from +0.60 to +1.31 dB and order 256 to
    //! +2.55 dB, with less collateral damage and less residual crackle at the
    //! same time. It costs real CPU, so the default sits at 128 rather than at
    //! the top of the range - see the README for the throughput figures.
    kMaxOrder = 256,
    kBlock    = 512,     //!< analysis hop; also sets most of the latency
    kCarpetMax = 64,     //!< seconds the carpet key can look back; see Config::carpet
    kShapeMax = 128,     //!< the shape fit's longest half length; see Config::shape
    //! The low pop stage, in low-rate samples: model order, frame, hop, the
    //! longest gap, and candidates kept per frame. See Config::pop.
    kPopP = 64, kPopN = 512, kPopH = 128, kPopLmax = 24, kPopCand = 128,
    //! ... a loud pop's tail and the bumps it is made of. See Config::popTail.
    kPopTail = 112, kPopTailK = 14
};

//! User-facing controls, all normalised 0..1 except where noted.
struct Params {
    float sensitivity;  //!< 0 = only the most obvious clicks, 1 = aggressive
    float extent;       //!< how far a detection spreads outwards into its tail
    float maxLengthMs;  //!< longest single repair, in milliseconds
    float depth;        //!< 0 = least added error, 1 = replace damaged samples outright
    int   passes;       //!< 1..3; a second pass catches clicks the first uncovers
    int   order;        //!< AR model order
    float dryWet;       //!< 0 = bypass, 1 = full repair
    //! Output what the repair takes out - input minus output - instead of the
    //! repaired audio. For listening to what is being removed: it should be
    //! crackle and nothing else, and any music heard in it is collateral.
    bool  delta;
    //! Decrackle. On, the default, every stage after the AR repair runs. Off
    //! (the switch was "Extra cautious", inverted) leaves the AR
    //! detect-and-interpolate repair and nothing else. Every stage after it -
    //! the shape fit, the body, fine, micro and mid stages, the flank repair
    //! and the crackle floor - takes something from the spectrum or the
    //! waveform beside the flagged samples, and on some records some of that
    //! is music. Off turns all of them off (and the carpet and Poisson keys,
    //! which only gate them), so what is removed is the clicks the detector
    //! flags and the music is left as it is. More crackle stays: the carpet
    //! under the clicks, and the bodies and ringing of the clicks that are
    //! repaired. Config::compute() applies it. The low keep (Config::lowKeep)
    //! stays on: it takes nothing, it puts back.
    bool  decrackle;
    //! Deep top-band cleaning. Off, the default, the fine and micro stages
    //! clip a bin to four times its background; on, to twice it, as up to
    //! Declick 1.1.3: more of the crackle above 4.5 kHz goes, and more of the
    //! air with it. The top band's back-off (Config::fineMask) is on either
    //! way. Nothing to do with Decrackle off, where those stages are off.
    //! Config::compute() applies it.
    bool  deepTop;
    //! The hiss cut, in whole dB, 0 (off, the default) .. kMaxHissCut: how far
    //! the smooth hiss between the partials is turned down from ~1.5 kHz up;
    //! see Config::hissCut, which this sets. Nothing with Decrackle off: it
    //! works in the note keep's frames.
    int   hissCut;
    enum { kMaxHissCut = 9 };

    static Params defaults() {
        Params p;
        // 0.9 puts the trigger at 2.85 sigma. It was 0.8 (3.2 sigma), chosen
        // by ear on three full shellac transfers, until weak detections got a
        // partial repair (Config::softMin): with that, 0.9 reaches the small
        // clicks 0.8 did and takes less from clean records. See the README.
        p.sensitivity = 0.9f;
        p.extent      = 0.5f;
        p.maxLengthMs = 4.0f;
        // 1 replaces the damaged samples outright. The old default of 0, a
        // 45% subtraction, was chosen for least whole-file error, and that
        // capped every repair at -5.2 dB however good the estimate was: a
        // -24 dBFS click on a pure tone came out only 5 dB quieter.
        p.depth       = 1.0f;
        p.passes      = 2;
        // 128. Model order is the one lever that clearly pays - see kMaxOrder.
        // On the click probes it is worth about 1 dB of removal over 64 and
        // 1.5 dB less harm, at about 1.9x the CPU - still 24x real time stereo
        // on a 2014 Haswell MacBook Pro, measured. Drop to 64 where that is
        // too much; it gives up surprisingly little.
        // Higher orders model the music better, so they change clean
        // records least: removed from the Malvon master, -35.4 dB at 64,
        // -36.4 at 128, -38.7 at 256. But they also predict some short
        // clicks well enough to miss them - clicks above 8 sigma left on a
        // crackly D'Arienzo MP3 go 1.63/s, 1.93/s, 2.57/s - so 128 stays
        // the balance, 256 is for clean records, and any even order is as
        // valid as a power of two (CPU scales smoothly with it).
        p.order       = 128;
        p.dryWet      = 1.0f;
        p.delta       = false;
        p.decrackle   = true;
        p.deepTop     = false;
        p.hissCut     = 0;
        return p;
    }
    //! What a user can reach. Every stage added after the AR repair - body,
    //! flank, carpet key, crackle floor, micro and mid, the shape fit, the top
    //! band's back-off - was
    //! tuned by ear with that repair at its defaults, so moving Extent, Max
    //! repair, Repair depth or Passes moves the ground all of them stand on,
    //! into combinations nobody has heard. The plug-ins therefore expose only
    //! Sensitivity, Model order (64, 128 or 256), Decrackle, Deep top-band
    //! cleaning, Hiss cut and, where there is a place for it, delta. This puts every other field back to its
    //! default - Dry/Wet included, at 1: a declicker blended with its input
    //! gives the clicks back only 6 dB down at half wet, so there was no
    //! setting between bypass and full worth having - and Model order on the
    //! nearest of the three. The CLI and the tests set
    //! Params directly and are not held to it.
    void restrictToControls();
    //! 64, 128 or 256, whichever is nearest; a tie goes up.
    static int snapOrder(int order);

    enum { kSliderCount = 2 };
    //! The plug-in formats' two sliders, each 0..1 and pinned there, in the
    //! order Sensitivity, Model order, and the Decrackle and Deep top-band
    //! cleaning switches; `hiss` is the Hiss cut slider, 0..1 for 0..kMaxHissCut
    //! dB in whole dB, pinned likewise. Everything else is default.
    //! Model order reads its slider the way the old 16 .. 256-in-eights one
    //! did and snaps that to 64, 128 or 256, so a position saved by an older
    //! build lands on the nearest of the three: 0 on 64, 0.4677 (the old
    //! default) and 0.5 on 128, 1 on 256.
    static Params fromSliders(const float s[kSliderCount], bool decrackle = true,
                              bool deepTop = false, float hiss = 0.0f);
    //! A Model order slider position that reads as snapOrder(order) both here
    //! and on the old 16 .. 256 slider: 0.2097, 0.4677 or 1. For writing a
    //! preset an older build can open as it sounds here.
    static float orderSlider(int order);
    void sanitize();
    bool operator==(const Params & o) const;
    bool operator!=(const Params & o) const { return !(*this == o); }
};

//! Everything derived from (params, sample rate).
struct Config {
    int    order        = 32;
    int    maxRun       = 176;   //!< longest repair, samples
    int    passes       = 2;
    int    madWindow    = 6615;  //!< samples used for the robust noise estimate
    double thresholdHi  = 3.5;   //!< trigger
    double thresholdLo  = 1.6;   //!< hysteresis extension
    double depth        = 0.0;   //!< pushes the weighting towards replacement
    double wet          = 1.0;
    bool   delta        = false;   //!< see Params::delta

    //! Subtractive repair. Calibration constants, not derived from params and
    //! not user-facing.
    //!
    //! `wienerMax` is the fraction of the click estimate that gets subtracted
    //! at depth 0; depth scales it towards 1, so at the default depth of 1 it
    //! plays no part. For how 0.45 was chosen see the README, "What did not
    //! work: per-sample Wiener weighting".
    double wienerMax    = 0.45;

    //! Re-repair. Not user-facing; declick_cli can sweep it.
    //! Each pass refits the model on the window the previous one cleaned, but
    //! the runs that pass repaired were repaired with the model it had, which
    //! was fitted on the crackle as well as the music. 1 repairs them again
    //! with the refitted model at the start of every later pass; 2 also
    //! refits once more after the last pass and repairs everything found in
    //! the block again; 0 repairs every run exactly once. It needs passes >= 2
    //! to do anything at all at 1. For why 1, see the README, "Dense crackle".
    int    rerepair     = 1;

    //! How many samples below the hysteresis floor a run may step over, and
    //! how far above the floor - as a fraction of the way up to the trigger -
    //! the detection function must be on the other side. Not user-facing;
    //! declick_cli sweeps them as --dip and --dip-far. dip 0 is plain
    //! hysteresis, and dipFar 0 accepts any return above the floor.
    //! A click's prediction error rings, and on band-limited material it
    //! swings through zero inside the click; where that dipped under the floor
    //! the run ended early, and the repair leaned on damaged samples just past
    //! its edge.
    //!
    //! dipPeak (--dip-peak): only a run whose detection peaks at this many
    //! sigma may step over a dip. Most runs that are stretched barely cross
    //! the trigger, and on clean material those carried most of what the dip
    //! removed. For the measurements and the listening behind all three, see
    //! the README, "Dense crackle".
    int    dip          = 1;
    double dipFar       = 0.5;
    double dipPeak      = 6.0;

    //! Partial repair of weak detections. Not user-facing; declick_cli sweeps
    //! them as --soft-min and --soft-span. A run whose detection peaks right
    //! at the trigger has only softMin of its discrepancy taken out, rising
    //! linearly to all of it softSpan sigma above the trigger. A run that
    //! barely crosses the trigger is about as likely noise or music as a
    //! click; this was tuned together with Sensitivity 0.9 (trigger 2.85
    //! sigma). See the README, "Dense crackle".
    //! The half repair is what m_win holds, so the refits and the detection
    //! see it, but a repair's estimate is solved against Channel::m_full,
    //! where every run is in full; see there for why.
    double softMin      = 0.5;
    double softSpan     = 3.5;

    //! The shape fit. Not user-facing; declick_cli sweeps it as --shape,
    //! --shape-chi, --shape-gate, --shape-ms, --shape-fitq and --shape-peak.
    //! A shellac click is a doublet a fraction of a millisecond long, and over
    //! a run of 13-20 samples the AR interpolation gets its second lobe wrong
    //! and leaves a quarter to three quarters of it. So before the first pass
    //! looks for runs, each block's strongest clicks are fitted as a sum of
    //! three fixed shapes, +-shapeMs: a 1-8 kHz band-limited impulse, its
    //! derivative, and a shellac click measured against a vinyl copy (down,
    //! up, and a slow tail that carries its 0.5-2 kHz). Only the fitted shapes are
    //! subtracted, and the music under them stays. A click is a peak of the
    //! matched filter on the model's residual, shapeChi sigma or more (as a
    //! two-shape test; the three-shape threshold has the same false alarm
    //! rate), where the input's 3-8 kHz power over 1 ms stands shapeGate times
    //! over its median across +-15 ms, and the shapes explain shapeFitq or
    //! more of the residual's energy over their own span (0: no such test).
    //! And a fit is taken only where it stands out of the music around it,
    //! over +-5 ms: its peak is shapePeak or more of the input's peak, or
    //! shapeHigh or more of the input's 3-8 kHz RMS (the click's own span left
    //! out). A loud attack the shapes half fit does neither; a click under
    //! loud, dark music does the second. Without that guard it shaves loud
    //! transients on clean records. See the README, "Clicks the interpolation
    //! gets wrong".
    int    shape        = 1;
    double shapeChi     = 3.0;
    double shapeGate    = 3.5;
    double shapeMs      = 0.75;
    double shapeFitq    = 0.0;
    double shapePeak    = 0.4;
    double shapeHigh    = 4.0;
    //! How far either side of an open gate the matched filter is worked out:
    //! the gate's band filter is causal and opens a little after the click.
    double shapeSlackMs = 0.25;

    //! The body stage. Not user-facing; declick_cli sweeps it as --body,
    //! --body-floor, --body-peak, --body-rate0 and --body-rate1.
    //! Each crackle on a shellac transfer is a sharp core, which the detector
    //! repairs, and a smooth bump around it, 0.3-0.6 ms wide, which an AR
    //! model predicts as if it were music. On dense crackle the bumps are a
    //! carpet, heard in 1-2 kHz as a "squirt", too dense to be detected one by
    //! one, so the stage treats them as noise.
    //! In an STFT of the repaired audio (N ~46 ms, hop N/4), a bin in
    //! bodyLo..bodyHi is cut by its non-tonal share H^2 / (H^2 + P^2), never
    //! below bodyFloor. P is the median over ~370 Hz of the same frame. H is
    //! the louder of the medians over the frames before and the frames after,
    //! so that an onset or a release counts as tonal. How much of that cut is
    //! applied is the key: the number of runs per second that peak at bodyPeak
    //! sigma or more, over 0.1 s, and then the minimum of that over the last
    //! 0.5 s. Crackle on a surface is steady, and the bursts musical attacks
    //! fire come and go. The cut ramps in from bodyRate0 to bodyRate1, and
    //! once open it is held for bodyRelease seconds. Where the key never opens
    //! the stage subtracts nothing, and the output is the repaired audio to
    //! the bit. It starts at 1 kHz: from 500 Hz, on records with a clean copy,
    //! what it took at 0.5-1 kHz was music. For the measurements and how the
    //! band, the floor and the release were chosen, see the README, "The body
    //! of dense crackle: the body stage".
    //! It costs bodyLatency samples of latency, ~70 ms at 44.1 kHz. A host
    //! that reads ahead does not hear that as delay.
    int    body         = 1;
    double bodyLo       = 1000.0;
    double bodyHi       = 3000.0;
    double bodyFloor    = 0.25;
    double bodyPeak     = 6.0;
    double bodyRate0    = 20.0;    //!< strong runs per second
    double bodyRate1    = 60.0;
    double bodyRateWin  = 0.1;     //!< seconds
    double bodyHold     = 0.5;     //!< seconds
    double bodyRelease  = 2.0;     //!< seconds
    //! The click share. A click's low body goes with the click, so where the
    //! clicks are small beside the music there is no body to take, and the
    //! stage took music: seven Di Sarli LPs, 1956-58, whose crackle is as
    //! dense as a shellac's and 5-10 dB lower. So the key is scaled by the
    //! power the repair took of bodyShareLo..bodyShareHi over the power of the
    //! input there, averaged over the last bodyShareMem seconds: nothing at
    //! bodyShare0 dB, all of it from bodyShare1. The flank repair and the fine
    //! stage follow this key too; the carpet and surface keys are left as they
    //! are, and so are the low pops: a thump does not go by the clicks' size.
    //! See the README, "Clicks without a body: the click share".
    int    bodyShare    = 1;
    double bodyShareLo  = 6000.0;  //!< Hz
    double bodyShareHi  = 10000.0;
    double bodyShare0   = -14.0;   //!< dB
    double bodyShare1   = -11.0;
    double bodyShareMem = 60.0;    //!< seconds
    int    bodyShareOn  = 0;       //!< bodyShare, and the rate has the band
    int    bodyN        = 2048;    //!< from the sample rate alone
    int    bodyLatency  = 0;       //!< bodyDelay(bodyN) if body, else 0

    //! The fine stage. Not user-facing; declick_cli sweeps it as --fine,
    //! --fine-lo, --fine-hi, --fine-alpha, --fine-q and --fine-floor.
    //! Above ~4 kHz a shellac transfer's music is weak and its crackle is not:
    //! each crackle leaves a burst of ringing 1-2 ms long there, and on dense
    //! crackle they come every few milliseconds. The detector repairs only the
    //! largest.
    //! In an STFT of the repaired audio with frames of ~2.9 ms (hop N/4, a
    //! square-root Hann either side), a bin from fineLo up is clipped to
    //! fineAlpha times its background, never below fineFloor. The background
    //! is the louder of the fineQ quantiles over the fineM frames before and
    //! the fineM after: a quantile low enough to fall between bursts that
    //! come every 4 ms, which a median does not, and the louder side so an
    //! onset or a release is left alone. It runs alongside the body stage on
    //! the same repaired audio and adds to what that stage removes; the two
    //! bands do not meet. It is gated by the body stage's key, so where that
    //! is shut it subtracts nothing - and by the carpet key, which opens it on
    //! a steady carpet of crackle where the body key stays shut (see
    //! Config::carpet). Its delay, a frame and the larger of fineM hops and the
    //! voice guard's 24 ms (below), fits inside the body stage's, so it adds no
    //! latency. It needs the body stage, and is off when that is.
    //! For the measurements and how fineAlpha was chosen by ear, see the
    //! README, "The top band of dense crackle: the fine stage". It was 2 up
    //! to Declick 1.1.3; after a report that Declick sounded dull, 4 was
    //! heard as better and is the default, and Deep top-band cleaning
    //! (Params::deepTop) puts 2 back - see "Music in the top band".
    int    fine         = 1;
    double fineLo       = 4500.0;
    //! Bins above this are not processed. Nothing in them can be heard, and at
    //! 96 kHz they would be two thirds of the stage's work.
    double fineHi       = 20000.0;
    double fineAlpha    = 4.0;       //!< 2 with Params::deepTop
    double fineQ        = 0.2;
    double fineFloor    = 0.125893;  //!< -18 dB
    int    fineM        = 16;        //!< frames either side; sizes buffers
    int    fineN        = 128;       //!< from the sample rate alone
    //! The voice guard. A voice's top band, and a reed's, comes as one burst
    //! per period, every 4-8 ms, and the clip above cannot tell that from
    //! crackle. So below fineMid the cut backs off as far as the band's
    //! envelope repeats: by the normalised autocorrelation of the fineLo ..
    //! fineMid envelope over +-24 ms, at its best lag in 2.5-12 ms, it is full
    //! at finePeriodic0 and gone at finePeriodic1. Above fineMid a voice on
    //! shellac has little, and the clip stays as it was. For the settings
    //! heard, see the README, "The top band of dense crackle: the fine stage".
    double fineMid       = 8000.0;
    double finePeriodic0 = 0.1;
    double finePeriodic1 = 0.3;
    //! The top band's back-off. Not user-facing; declick_cli sweeps it as
    //! --fine-mask, --fine-mask0, --fine-mask1, --fine-mask-min,
    //! --fine-mask-win and --fine-mask-q.
    //! A record's crackle stands at a steady level; its music comes and goes.
    //! Where the band is loud - cymbals, sibilants, bright strings - most of
    //! what the clip takes is music, and the music masks the crackle anyway.
    //! So for each cut frame the band's background (the sum over its bins of
    //! the louder of the two quantiles the clip uses, which leaves the bursts
    //! out) is set against its floor: the fineMaskQ quantile of that
    //! background over the last fineMaskWin seconds, kept per ~46 ms. Below
    //! and above fineMid each by itself. From fineMask0 dB over the floor to
    //! fineMask1 the key's strength comes down to fineMaskMin of itself: at 1
    //! only the carpet key's (the body key stands as it is), at 2 the whole
    //! key. The micro stage takes the back-off of the fine frame nearest. For
    //! its first second of history the band is not backed off. 0 turns it
    //! off. For the measurements and the setting heard, see the README, "Music
    //! in the top band: the back-off".
    int    fineMask     = 2;
    double fineMask0    = 3.0;       //!< dB over the floor
    double fineMask1    = 12.0;      //!< dB over the floor
    double fineMaskMin  = 0.25;      //!< the key's strength at full back-off
    double fineMaskWin  = 20.0;      //!< seconds
    double fineMaskQ    = 0.2;

    //! The micro stage. Not user-facing; declick_cli sweeps it as --micro,
    //! --micro-ms, --micro-alpha and --micro-q.
    //! On a dense carpet the crackle's micro-clicks come closer together than
    //! the fine stage's 2.9 ms frame, and the fine stage's background is then
    //! made of clicks.
    //! So the fine stage's clip runs again on its output, at a quarter of its
    //! frame (~0.73 ms, hop N/2), with a background of the louder of the
    //! microQ quantiles over microMs either side, over the fine stage's band
    //! and under its key, floor and voice guard: below fineMid it backs off as
    //! far as the fine stage's guard did for the frame nearest. It reads the
    //! fine stage's output once that is final, so its delay is the fine
    //! stage's plus microM hops and a frame, and that fits inside the body
    //! stage's: it adds no latency. It needs the fine stage, and is off when
    //! that is. For the measurements and the guard chosen, see the README,
    //! "Micro-clicks closer than the fine frame: the micro stage".
    int    micro        = 1;
    double microMs      = 6.0;
    double microAlpha   = 4.0;       //!< 2 with Params::deepTop, as fineAlpha
    double microQ       = 0.2;
    int    microN       = 32;        //!< fineN / 4, from the sample rate alone
    int    microM       = 17;        //!< frames either side, from microMs and the rate

    //! The mid stage. Not user-facing; declick_cli sweeps it as --mid,
    //! --mid-lo, --mid-peak, --mid-p0, --mid-p1 and --mid-yield.
    //! A shellac click's 2-4.5 kHz part outlasts its run: the run is the
    //! onset, the AR model predicts the ringing after it, so it is never
    //! flagged and the repair leaves it. What tells it from the record's own
    //! events is how the band's envelope repeats, by the fine guard's
    //! statistic taken on this band.
    //! So the fine stage's frames also take the bins from midLo up to
    //! fineLo, clipped as its own are - fineAlpha times the louder of the
    //! fineQ quantiles either side, floor fineFloor, under its key - but only
    //! in frames that hold, or neighbour, a repaired run that peaked at
    //! midPeak sigma or more, and backing off as this band's envelope
    //! repeats, from midPeriodic0 (none) to midPeriodic1 (all). In the body
    //! stage's band, where the body key is open, it yields to that stage by
    //! the key (midYield): the two read the same audio, and their cuts would
    //! add on one click. No latency added. A record whose keys never open is
    //! untouched. For the measurements and the guard heard, see the README,
    //! "Clicks that outlast their run: the mid stage".
    int    mid          = 1;
    double midLo        = 2000.0;
    double midPeak      = 4.0;       //!< sigma
    double midPeriodic0 = 0.3;
    double midPeriodic1 = 0.5;
    int    midYield     = 1;
    //! The ring is never louder than its click. Against other transfers of
    //! the same recordings, most of what this stage took from bursts of its
    //! band sat on bursts the other copy has too - the music's own attacks -
    //! and those lie by repairs smaller than themselves, where a click's
    //! ring lies by one larger. So the cut backs off by the largest sample
    //! the repair took in the gating runs, over the rms of this band in the
    //! frame: none of the cut at midRing0 or under, all of it from midRing1.
    //! midRing1 <= midRing0: no such guard. See docs/stages-vinyl.md.
    double midRing0     = 4.0;
    double midRing1     = 8.0;
    //! And only where the band bursts: by the frame's energy in the band
    //! over its background's (the quantiles the clip is taken against), the
    //! guard is off at midBurst0 or under and whole from midBurst1. A steady
    //! band reads about 4.5 (the mean square over the 0.2 quantile squared).
    //! midBurst1 <= midBurst0: the guard wherever the stage cuts.
    double midBurst0    = 3.0;
    double midBurst1    = 5.0;

    //! The flank repair. Not user-facing; declick_cli sweeps it as --flank,
    //! --flank-pad-ms, --flank-hz, --flank-edge0 and --flank-edge1.
    //! On a band-limited transfer a click is a 3-4 sample spike that rings
    //! for +-10-15 samples. A run ends inside the ringing, the interpolation
    //! is pinned to flanks that are still click, and it rebuilds part of it.
    //! So once a block is repaired, each of its runs is widened by flankPad
    //! samples either side, into the samples between it and its neighbours but
    //! never into one, and interpolated again against every repair in full, at
    //! its own gain. Only the high-passed (flankHz) difference from the output
    //! is kept, so below that the audio is exactly what the repair made of it.
    //! The difference goes into m_flAcc, which is added as each block leaves
    //! for the body stage, a block later than it would have: room for the next
    //! block's flanks and the filter's spill.
    //! It acts only as far as the transfer is band-limited: the pad is full
    //! where the long-term spectrum falls 40 dB under its 2-5 kHz level by
    //! flankEdge0, and gone by flankEdge1. Off below 32 kHz, where a low
    //! sample rate cannot be told from a band-limited transfer.
    //! And it acts where the body stage's key is open, then fades out over
    //! flankHold seconds once it shuts: a dense carpet inflates sigma until
    //! few runs reach the key's 6 sigma, and the key shuts where the crackle
    //! is worst. A record whose key never opens is untouched by it. For the
    //! measurements and how flankHold was heard, see the README, "Band-limited
    //! transfers: the flank repair".
    //! Its strength is also at least the carpet key's; see Config::carpet.
    int    flank        = 1;
    double flankPadMs   = 0.18;      //!< 8 samples at 44.1 kHz
    double flankHz      = 3000.0;
    double flankEdge0   = 13000.0;
    double flankEdge1   = 15000.0;
    double flankHold    = 12.0;      //!< seconds
    //! Where the key is open: the share of the pad a full-band transfer gets.
    //! For why it went from 0 to 1, see the README, "Micro-clicks closer than
    //! the fine frame: the micro stage", which it was heard with.
    double flankWide    = 1.0;
    int    flankPad     = 8;         //!< from flankPadMs and the rate
    int    flankHalf    = 63;        //!< the high-pass's half length, from the rate
    //! Samples the repaired audio waits before the body stage, for the flank
    //! repair: a block, or 0 when it is off. Part of the latency.
    int    flankStage   = 0;
    //! The shape fit's half length in samples, from shapeMs and the rate
    //! (at most kShapeMax), and its threshold for three shapes.
    int    shapeK       = 33;
    double shapeThr     = 3.4;

    //! The carpet key. Not user-facing; declick_cli sweeps it as --carpet,
    //! --carpet-peak, --carpet-win, --carpet-q, --carpet-rate0, --carpet-rate1,
    //! --carpet-warm and --carpet-min.
    //! The body key counts runs that peak at bodyPeak sigma, and dense crackle
    //! inflates sigma, so fewer of its clicks reach that just where it is
    //! densest, and the key flickers or stays shut. What tells a crackly
    //! transfer from a clean one is the record: its surface keeps a carpet of
    //! runs going through the quiet passages, where on a clean record runs
    //! come and go with the music.
    //! So in every repair block this counts the runs that peak at carpetPeak
    //! sigma, where the body key counts its own, and takes their rate per
    //! 44.1k samples over each second. The carpetQ quantile of the last
    //! carpetWin seconds of those rates is the key's value, ramped in from
    //! carpetRate0 to carpetRate1. It may open once carpetMin seconds are in,
    //! and while the ring fills both thresholds stand up to carpetWarm higher:
    //! a loud opening of a few seconds is little evidence. Crackly transfers
    //! read 100-350 here, the clean records measured at most 108.
    //! It opens the fine stage and the flank repair, never the body stage: the
    //! fine stage cuts by the larger of this key and the body key's, and the
    //! flank repair's strength is at least this key. Opening the body stage
    //! as well took music. For the measurements, see the README, "Crackle the
    //! body key misses: the carpet key".
    int    carpet       = 1;
    double carpetPeak   = 4.0;       //!< sigma
    int    carpetWin    = 20;        //!< seconds, 1 .. kCarpetMax
    double carpetQ      = 0.2;
    double carpetRate0  = 110.0;     //!< runs per second, per 44.1k samples
    double carpetRate1  = 150.0;
    double carpetWarm   = 0.5;       //!< thresholds x (1 + this x the window's empty share)
    int    carpetMin    = 3;         //!< seconds, 1 .. carpetWin
    //! The key's first seconds. Its first rate needs a whole second, and it
    //! may not open before carpetMin, so on a crackly record the stages it
    //! opens stayed off for three seconds, heard as noisier than the rest. So
    //! from carpetFirst seconds until carpetMin, the key follows the rate of
    //! runs at carpetPeak sigma over everything seen so far, against the
    //! thresholds raised by the whole of carpetWarm. 0 turns it off. See the
    //! README, "The first seconds: an early carpet key".
    double carpetFirst  = 0.25;      //!< seconds
    //! The Poisson key, a second ramp for the carpet key. Not user-facing;
    //! declick_cli sweeps it as --carpet-fano, --fano-rate0, --fano-rate1,
    //! --fano0 and --fano1.
    //! On some crackly records the carpet count sits under the carpetRate0
    //! ramp, and no threshold on the count separates them from clean records.
    //! How the runs arrive does. A surface's crackle is a Poisson process, and
    //! a clean record's runs bunch on the music's attacks. So the runs at
    //! carpetPeak sigma are also counted in bins of ~11.6 ms (a repair block,
    //! or as many as make that at the rate), and each second's Fano factor
    //! (variance / mean of those counts) goes into a ring beside the rates.
    //! The key also opens as far as ramp(K, fanoRate0 .. fanoRate1) x
    //! ramp(median Fano, fano0 down to fano1), K the carpet value above, with
    //! the same warm-up; the carpet key is the larger of the two. From
    //! fanoFirst until carpetMin it reads the counts so far, as the carpet key
    //! does from carpetFirst; not from carpetFirst, because over a quarter
    //! second the Fano factor is too rough. 0 turns it off. For the
    //! measurements, see the README, "Crackle that comes at random: the
    //! Poisson key".
    int    carpetFano   = 1;
    double fanoRate0    = 80.0;      //!< runs per second, per 44.1k samples
    double fanoRate1    = 110.0;
    double fano0        = 1.4;       //!< Fano factor where it starts to open
    double fano1        = 1.2;       //!< ... and where it is fully open
    double fanoFirst    = 0.5;       //!< seconds
    int    fanoBlocks   = 1;         //!< repair blocks per bin, from the rate

    //! The surface key. Not user-facing; declick_cli sweeps it as --surface,
    //! --surface-k0, --surface-k1, --surface-off, --surface-l0, --surface-l1,
    //! --surface-win and --surface-min.
    //! Where the crackle is fine and dense enough to be the noise floor, few of
    //! its clicks stand out of the residual, so the keys above, which count
    //! those, stay shut. What gives it away is the quiet between the notes:
    //! hiss there is Gaussian (kurtosis 3), such a floor is spiky (4.5 and up),
    //! and it stands close under the music. So this takes the input at
    //! surfaceLo .. surfaceHi in frames of ~46 ms, the power and the kurtosis
    //! of each, over the last surfaceWin seconds. Of the quietest surfaceQ of
    //! those frames, K is the median kurtosis, and L the median power in dB
    //! over the mean of all. The key ramps in with K over surfaceK0 ..
    //! surfaceK1 times L over surfaceL0 .. surfaceL1, both at once: dense
    //! playing lifts L too, but there K is low. Then it keeps the most it has
    //! reached until K falls below surfaceOff, never over L's ramp as it
    //! stands. It may open once surfaceMin seconds are in, and while the window
    //! fills K counts for up to surfaceWarm less.
    //! It opens what the body key opens, the body stage included, but not the
    //! low pop stage, which took music there. Under a quieter floor than
    //! surfaceL0 the body stage took music at 1-2 kHz. For the measurements,
    //! see the README, "Crackle that is the noise floor: the surface key".
    int    surface      = 1;
    double surfaceLo    = 1500.0;    //!< Hz
    double surfaceHi    = 4500.0;
    double surfaceWin   = 60.0;      //!< seconds
    double surfaceQ     = 0.2;
    double surfaceK0    = 4.6;       //!< kurtosis where it starts to open
    double surfaceK1    = 5.0;       //!< ... and where it is fully open
    double surfaceOff   = 3.5;       //!< ... and below which it shuts
    double surfaceL0    = -16.0;     //!< dB, the floor's level where it starts to open
    double surfaceL1    = -15.0;     //!< ... and where it is fully open
    double surfaceWarm  = 0.5;       //!< K / (1 + this x the window's empty share)
    double surfaceMin   = 5.0;       //!< seconds
    int    surfaceHist  = 0;         //!< frames in surfaceWin, from the rate; 0 off

    //! The crackle floor stage (named `denoise` in b525d0a7f). On by default,
    //! with no control of its own in the plug-ins. declick_cli turns it off
    //! with --crackle-floor 0 and sweeps --crackle-floor-lo, -hi, -beta, -min,
    //! -q, -win and -release.
    //! On a dense carpet the crackle merges into a floor, heard as sizzle and
    //! frying, and the click stages cut only what stands above it.
    //! So this is a spectral denoiser on the finished output, under the key the
    //! fine stage follows. An STFT of ~23 ms (hop N/4, Hann either side); per
    //! bin from crackleFloorLo up (ramped in over the half octave below), the
    //! noise floor is the crackleFloorQ quantile of the bin's power, smoothed
    //! over 5 frames, every fourth frame over the last crackleFloorWin seconds.
    //! The gain is Wiener's on the power averaged over 7 bins x 5 frames
    //! (~300 Hz x 29 ms) against crackleFloorBeta x that floor, never below
    //! crackleFloorMin, rising at once and falling back over
    //! crackleFloorRelease, then averaged over 3 bins: a stretch of pure noise
    //! gets one steady cut rather than bins that twinkle.
    //! The per-bin cut stops at crackleFloorHi: full up to crackleFloorHi /
    //! sqrt 2, none from crackleFloorHi up, and the top is left as it was:
    //! above ~5 kHz the music lies under the crackle, so a cut there follows
    //! the crackle and makes the hiss uneven. crackleFloorHi <= 0 cuts to
    //! Nyquist as before.
    //! The history leaves out the stream's first second (before 2 s, the first
    //! half of it), so that a record that fades in does not hold the quantile
    //! under the floor. Where the key is shut nothing is cut. In the stream's
    //! first two seconds the history then waits, so a record's start is cut as
    //! before; from then on it goes on under the shut key too, a quarter as
    //! often (each value standing for four), so the window is the last
    //! crackleFloorWin seconds whatever the key did. After the key opens
    //! again, until the window has been renewed under it, the floor is no
    //! higher than it stood when the key last shut (not in the first two
    //! seconds): a floor taken while the key was shut may be the music's.
    //! The floor is followed only as far up as the cut needs (~0.4 MB a
    //! channel at 44.1 kHz rather than ~2.2 MB). The stage adds
    //! crackleFloorLatency. Where its key is open it costs 20-30% more than
    //! the rest of the core; where it is shut, 1-3% more than when the history
    //! waited there. For the auditions, the top band and the mid-song
    //! openings, see the README, "The floor under dense crackle: the crackle
    //! floor stage (on)".
    int    crackleFloor        = 1;
    double crackleFloorLo      = 1000.0;
    double crackleFloorHi      = 4500.0;  //!< Hz; <= 0 for no upper edge
    double crackleFloorBeta    = 1.2;
    double crackleFloorMin     = 0.32;    //!< about -10 dB
    double crackleFloorQ       = 0.1;
    double crackleFloorWin     = 6.0;     //!< seconds of history
    double crackleFloorRelease = 0.06;    //!< seconds
    int    crackleFloorN       = 1024;    //!< from the sample rate alone
    int    crackleFloorHist    = 259;     //!< floor values over crackleFloorWin
    int    crackleFloorLatency = 0;       //!< bodyDelay(crackleFloorN), if on
    //! The floor's cap below crackleFloorRef0. A bin's quantile is the
    //! crackle's floor only where the music falls under the crackle a tenth
    //! of the time. From 2 kHz up it does. Below, on most records it does
    //! not: the quantile there is the quiet music, the same in a vinyl
    //! transfer of the recording that has no crackle, 4-6 dB over the noise
    //! itself, and what the stage then cut at 1-2 kHz was in the vinyl too -
    //! heard as the music's rhythm in what the stage removed
    //! (docs/stages-vinyl.md, "The crackle floor's cap"). The noise is close
    //! to level across 1-3 kHz, a little higher towards the low end. So each
    //! time the floor is taken, a bin below crackleFloorRef0 is held to the
    //! median of the floor over crackleFloorRef0 .. crackleFloorRef1 plus
    //! crackleFloorTilt dB an octave below the middle of that band. A record
    //! whose crackle does stand over the music down there has its floor under
    //! the cap already and is cut as before. crackleFloorRef1 <=
    //! crackleFloorRef0: no cap.
    double crackleFloorRef0    = 2000.0;
    double crackleFloorRef1    = 3000.0;
    double crackleFloorTilt    = 2.0;     //!< dB an octave

    //! The low pop stage: isolated pops below ~1.2 kHz, smooth pulses of 1-6 ms
    //! at the music's own level, which the repair cannot see (its model spans
    //! 3 ms and whitens them away) and no per-bin cut can take (they are
    //! shorter than a frame). It runs last, on the finished output, decimated
    //! by popD to ~2.76 kHz, where such a pulse is a click again.
    //! Every kPopH low-rate samples (~46 ms) a model of order kPopP is fitted to
    //! the last kPopN (~186 ms): forward and backward covariance method,
    //! refitted once without the rows whose residual stands out, since 23 ms of
    //! bandoneon or piano below 1.2 kHz is a dozen partials that the
    //! autocorrelation method on a window blurs (5-13 dB of prediction gain
    //! against 6-17). For gaps of 4, 6, 10 and 16 low-rate samples at each
    //! position (and 24 with popLong), the least-squares interpolation from
    //! both sides gives the pulse that would have to be taken out, how much of
    //! the residual's energy that explains (T, in sigmas of its chance value)
    //! and what is left over the gap and the kPopP samples after it (Q, 1 when
    //! all of it is explained). A pop is a pulse that explains everything: T
    //! >= popT, Q <= popQ (or, from popBigT, a remainder under popKappa of
    //! what is explained), as loud as the music around it (its RMS >= popAmp x
    //! the frame's), and of one or two lobes (fewer than popLobes sign
    //! changes). A note's attack fails on Q: what follows it is new, and no
    //! short pulse taken out makes the model fit again. A gap of 24 fails on
    //! loud music: the interpolation misses it, and the "pulse" is 10-20 ms of
    //! the music itself; hence popLong off and the lobes. The pulse is then
    //! subtracted, interpolated back up to the full rate; nothing above
    //! ~1.2 kHz and nothing outside it changes.
    //! Only under an open body or carpet key (popKey): a clean record is left
    //! alone. It adds popLatency, ~93 ms at 44.1 and 48 kHz, and a sixth to
    //! the core's time. For the measurements see docs/low-pops.md.
    int    pop          = 1;
    double popT         = 10.0;
    double popQ         = 2.0;
    double popAmp       = 0.8;
    double popBigT      = 40.0;
    double popKappa     = 0.6;
    int    popKey       = 1;
    //! 2, from 3: against vinyl transfers of seven of the songs (docs/
    //! stages-vinyl.md) the pulses with two sign changes carry 1% of the
    //! energy of the pulses that are absent from the vinyl and 37% of that of
    //! the ones that are in it too, i.e. music; and none of the pops heard.
    int    popLobes     = 2;         //!< sign changes a pulse may not reach; 0: any
    int    popLong      = 0;         //!< 1: also gaps of 24 low-rate samples
    //! The busy frame. A pulse is judged by a model of the 186 ms around it,
    //! and where the music itself starts something in that stretch the model
    //! describes none of it: its residual stands out all over the frame, and
    //! a "pulse" found there is a piece of an attack. So a pulse is not taken
    //! if more than popBusy samples of the frame's residual are over 3.5
    //! sigma outside the stretch the pulse itself disturbs (its gap, kPopP
    //! after it, 4 either side); negative, or popBusyT 0: no such test. Against the vinyl
    //! transfers (docs/stages-vinyl.md, the stage's own figures traced per
    //! pulse) this is what tells the two apart best: the pulses that are in
    //! the vinyl too have 5 such samples at the median, the ones that are not
    //! have 1, and the ten pops heard have 0-2. At 3 it keeps 87% of the
    //! energy of the latter and 46% of that of the former. A pulse of popBusyT
    //! sigma or more is exempt: a pop that large rings on past its gap and
    //! makes the frame busy by itself.
    int    popBusy      = 3;
    double popBusyT     = 100.0;
    //! The click on the pop. A pop is what a click leaves below the click
    //! repair's reach, so the repair has usually taken something at the same
    //! moment. Under popT the pulses are music (docs/stages-vinyl.md: against
    //! other transfers of 48 songs what popT 7 takes more is in the other
    //! transfer too), except the few with a repaired click on them. So a pulse
    //! of popClickT sigma or more that is short of popT is taken as well if
    //! the stages before took, within 7 low-rate samples (2.5 ms) of its peak,
    //! a sample at least popClickK times that peak. 0: off. At 8 it takes 17
    //! more pulses in the 48 songs, as often absent from the other transfer as
    //! what the stage takes anyway; from 7 down it takes music.
    double popClickT    = 8.0;
    double popClickK    = 1.0;
    //! The loud pop. Under the surface key alone (Config::surface) the stage was
    //! shut, and a record like that has its pops too. There, and only there, a
    //! pulse is also taken if it is of popLoudT sigma, its RMS popLoudAmp x the
    //! frame's and Q <= popLoudQ, however busy the frame: a pop well over the
    //! music lands on its attacks as often as not. Against other transfers of
    //! the recordings (130 pairs) every such pulse that could be told was
    //! absent from the other transfer; at popLoudAmp 1.3 one in fifteen was
    //! music, and without the key the busy frames let music through. popLoudT
    //! 0: off.
    double popLoudT     = 15.0;
    double popLoudAmp   = 1.5;
    double popLoudQ     = 2.5;
    //! What a loud pop leaves. Its front is a few ms; after it the pickup
    //! swings back for 10-40 ms, at a tenth to a third of the height and
    //! below ~150 Hz, which is the thump one hears. No interpolation finds it:
    //! it is estimated as a smooth curve from the middle of the pulse on, of
    //! kPopTailK bumps evenly spaced in log time, against the frame's own
    //! model of the music. Their prior: popTail x the pulse's peak, falling
    //! with a time constant of 30 ms. Over the 49 loud pops the other
    //! transfers confirm, it takes 60% of the energy the front leaves at the
    //! median and makes none worse than it was. 0: off.
    double popTail      = 0.6;
    int    popD         = 16;        //!< from the sample rate alone
    int    popLatency   = 0;         //!< whole blocks, if on

    //! The low keep: of what the repair takes out of a run, the part below
    //! lowKeepHz goes back, unless the run is a big click. Measured against
    //! vinyl transfers of the same recordings lined up to the shellac ones
    //! (docs/stages-vinyl.md): above ~2 kHz all of what the repair removes is
    //! absent from the vinyl, and below ~1 kHz almost none of it is, for the
    //! 97% of runs that peak under 6 dB over the music around them. There the
    //! removal is the interpolation's own error, which follows the music; it
    //! is what carries the rhythm in a delta. Only clicks that stand 12 dB or
    //! more over the music have a low band of their own.
    //! A run is a stretch of samples the repair (or the shape fit) changed,
    //! cut at lowKeepCap; its size is the peak of what was removed against the
    //! RMS of the repaired signal lowKeepWin either side. From lowKeepP0 dB
    //! down all of the low band goes back, from lowKeepP1 up none, linear in
    //! dB between. The low band is a Hann-windowed sinc of 2 lowKeepHalf + 1
    //! taps, so the output differs from the input lowKeepHalf samples either
    //! side of a run, below lowKeepHz and by less than the repair alone did.
    //! It sits between the repair and the body stage, is on with Decrackle
    //! off too, and adds lowKeepLatency (whole blocks, ~23 ms at 44.1 kHz).
    int    lowKeep      = 1;
    double lowKeepHz    = 1200.0;
    double lowKeepP0    = 6.0;
    double lowKeepP1    = 12.0;
    int    lowKeepHalf  = 127;       //!< from the sample rate alone
    int    lowKeepCap   = 176;       //!< 4 ms
    int    lowKeepWin   = 441;       //!< 10 ms
    int    lowKeepLatency = 0;       //!< whole blocks, if on
    double lowKeepR0    = 2.0, lowKeepR1 = 4.0;   //!< P0 and P1 as ratios

    //! The note keep. Not user-facing; declick_cli sweeps it as --note-keep,
    //! --note-keep-p0 and --note-keep-p1. The last stage: some of what the
    //! stages took from held notes goes back.
    //! A click, or a cut that follows clicks, is spread evenly over a frame
    //! long enough to resolve a note, and has no fixed relation to one; music
    //! the stages took is a share of the note itself. So in frames of ~93 ms
    //! (hop N/2, a square-root Hann either side), where a bin of the output Y
    //! is part of a note, the share of it that was taken, Re(D Y*) / |Y|^2
    //! held to 0..1 with D the input less the output, is added back: Y times
    //! that share, never D itself, so what D holds besides the note stays out.
    //! A bin is part of a note by its power, averaged over the last three
    //! frames, against the geometric mean of the noteKeepBins bins around it:
    //! not at noteKeepP0 dB, wholly at noteKeepP1. Lower, or without the
    //! average, more music comes back, and hiss starts to twinkle: its chance
    //! peaks come back too. And it is only as much of a note as
    //! noteKeepOnset times the power it had in the frame before: a note that
    //! starts within the frame would come back ahead of its start as well.
    //! It works from noteKeepLo to noteKeepHi; above
    //! that nothing tells the music from the crackle.
    //! Against other transfers of the same recordings it returns 2-3 dB of
    //! music for each dB of the rest, where easing a stage returns 0.3-0.9.
    //! See the README, "Notes the stages thin out: the note keep". It is off
    //! with Decrackle off. It adds noteKeepLatency (whole blocks, ~93 ms).
    int    noteKeep     = 1;
    double noteKeepLo   = 800.0;
    double noteKeepHi   = 10000.0;
    double noteKeepP0   = 5.0;
    double noteKeepP1   = 11.0;
    double noteKeepOnset = 4.0;
    int    noteKeepBins = 41;
    int    noteKeepN    = 4096;      //!< from the sample rate alone
    int    noteKeepLatency = 0;      //!< whole blocks, if on

    //! The hiss cut. Off (0) unless Params::hissCut sets it; declick_cli
    //! takes it as --hiss-cut and sweeps the rest as
    //! --hiss-*. What is left of a hissy record once the clicks are out is
    //! smooth hiss, which no click stage may take. In the note keep's frames,
    //! on their transform, the bed between the partials is turned down by up
    //! to hissCut dB; a partial stays, by the note keep's test but a lower bar:
    //! wholly at hissP1 dB over the bins around, not at all at hissP0.
    //! The bed is each bin's power held to 6 times the geometric mean around
    //! it, summed over ~330 Hz every ~170 Hz: too wide for hiss to move it by
    //! chance, so nothing twinkles. Its floor is the hissQ quantile of that
    //! over the last hissWin seconds. The cut is whole up to hissO0 dB over
    //! the floor and gone at hissO1, so loud and bright passages keep their
    //! top; its opening falls back by hissRel a frame. From hissLo up, ramped
    //! in over the half octave below. It needs noteKeep, and hissMin seconds
    //! of history (a warm start brings them). No latency of its own.
    //! See the README, "Smooth hiss: the hiss cut".
    double hissCut      = 0.0;       //!< dB
    double hissLo       = 1500.0;    //!< Hz
    double hissP0       = 2.0;       //!< dB over the bins around
    double hissP1       = 6.0;
    double hissO0       = 5.0;
    double hissO1       = 15.0;
    double hissRel      = 0.3;
    double hissQ        = 0.15;
    double hissWin      = 20.0;      //!< seconds
    double hissMin      = 3.0;       //!< seconds
    int    hissHist     = 0;         //!< frames in hissWin, from the rate; 0 off

    double rate         = 44100.0;   //!< the sample rate compute() was given

    int    pad          = 272;   //!< context needed either side of a block
    int    latency      = 784;

    //! Buffer envelope: every allocation Channel makes is sized from these
    //! three, and they are derived from the sample rate alone - never from the
    //! parameters.
    //!
    //! That is what makes a parameter change allocation-free even when it
    //! resizes the pipeline. configure() reassigns its vectors to sizes they
    //! already have, and neither assign() nor resize() reallocates below the
    //! capacity it is already holding. Only a sample rate change - or the first
    //! configure() - is allowed to touch the heap, because a real-time audio
    //! thread must not.
    //!
    //! bufMaxRun is the longest repair Params::sanitize() can produce (its
    //! 20 ms ceiling), and bufOrder is kMaxOrder, so no setting of Max repair
    //! or Model order can exceed them.
    int    bufOrder     = (int)kMaxOrder;
    int    bufMaxRun    = 882;
    int    bufPad       = 1074;

    //! Largest single push() the caller promises to make between pulls. The
    //! output ring is sized for it; a longer push is handled correctly but
    //! grows the ring once, which allocates. Callers that push and pull in
    //! lockstep never come near it.
    int    maxBlock     = 16384;

    void compute(const Params & p, double sampleRate);

    //! The body stage's delay for transform length n: 1.5 n - 1, in whole
    //! blocks. See compute().
    static int bodyDelay(int n);

    //! The low pop stage's delay at decimation d, in whole blocks: from the
    //! first sample a frame may change to the last one it reads. See compute().
    static int popDelay(int d);

    //! The fine stage at transform length n, hop n/4, at `rate`: the voice
    //! guard's half window, 24 ms in frames; and how many frames the cut one
    //! trails the newest, the larger of that and fineM.
    int fineWindow(int n) const;
    int fineDelay(int n) const;

    //! The micro stage reads the fine stage's output this many samples after
    //! the stage takes a sample in: when the fine removal of it is final.
    int microLag() const { return fineDelay(fineN) * (fineN / 4) + fineN - 1; }

    //! Seconds of the coming audio a host that reads ahead gives
    //! Channel::beginWarm(): with the crackle floor stage on, its window and
    //! the first second it leaves out; else a second more than the carpet
    //! key's carpetMin, so that it reads its ring rather than its early value.
    double warmSeconds() const;

    //! True if `o` needs exactly the buffers this config already has, i.e. it
    //! can be swapped into a running Channel with retune() instead of
    //! configure(), which reallocates and therefore resets.
    //!
    //! Only `order`, `maxRun`, `madWindow`, `body`, `bodyN`, `fineN`, `fineM`,
    //! `microN`, `microM`, `mid`, `midLo`, `flankStage`, `flankHalf` and the
    //! crackle floor stage's `crackleFloor`, `crackleFloorN`, `crackleFloorLo`,
    //! `crackleFloorHi` and `crackleFloorHist`, and the shape fit's `shape` and
    //! `shapeK` (its shapes are built by configure()) size
    //! anything or set the latency (`pad` and `latency` are derived from them);
    //! thresholds, depth, wet, delta, passes and whether the fine and micro
    //! stages run are read per block and can change under a live stream.
    bool structurallyEquals(const Config & o) const {
        return order == o.order && maxRun == o.maxRun && madWindow == o.madWindow
            && body == o.body && bodyN == o.bodyN && fineN == o.fineN
            && fineM == o.fineM && microN == o.microN && microM == o.microM
            && mid == o.mid && midLo == o.midLo
            && flankStage == o.flankStage
            && flankHalf == o.flankHalf && flankHz == o.flankHz
            && crackleFloor == o.crackleFloor && crackleFloorN == o.crackleFloorN
            && crackleFloorLo == o.crackleFloorLo && crackleFloorHi == o.crackleFloorHi
            && crackleFloorHist == o.crackleFloorHist && rate == o.rate
            && crackleFloorRef0 == o.crackleFloorRef0 && crackleFloorRef1 == o.crackleFloorRef1
            && crackleFloorTilt == o.crackleFloorTilt
            && shape == o.shape && shapeK == o.shapeK
            && pop == o.pop && popD == o.popD
            && lowKeep == o.lowKeep && lowKeepHz == o.lowKeepHz
            && noteKeep == o.noteKeep && noteKeepN == o.noteKeepN
            && noteKeepLo == o.noteKeepLo && noteKeepHi == o.noteKeepHi
            && noteKeepBins == o.noteKeepBins
            && hissHist == o.hissHist && hissLo == o.hissLo
            && surfaceHist == o.surfaceHist
            && bodyShareOn == o.bodyShareOn
            && surfaceLo == o.surfaceLo && surfaceHi == o.surfaceHi;
    }
};

//! Flush-to-zero for the duration of a scope. The AR fit and the Cholesky
//! solve both run recursions down towards zero, so denormals are reachable and
//! expensive. Every wrapper must hold one of these across its processing loop:
//! FTZ changes results in the last bits, so it is part of the numerical
//! contract rather than an optimisation, and the ports are only comparable to
//! each other while they all agree about it.
//!
//! MXCSR.FTZ on x86, FPCR.FZ on AArch64. Holding only the x86 half - which is
//! all this did until the ARM builds appeared - leaves the two ports disagreeing,
//! which is the one thing the contract above exists to prevent.
class scoped_flush_denormals {
public:
    scoped_flush_denormals(const scoped_flush_denormals &) = delete;
    void operator=(const scoped_flush_denormals &) = delete;
#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__) || \
    defined(_M_ARM64) || defined(__aarch64__)
    scoped_flush_denormals();
    ~scoped_flush_denormals();
private:
    unsigned m_saved;   //!< MXCSR, or the defined low half of FPCR
#else
    scoped_flush_denormals() {}
#endif
};

//! Allocator that starts every block on a 64-byte cache line, for the buffers
//! the residual filters read and write. The Windows heap and glibc only
//! promise 16 bytes, and on Haswell under Windows x64 the window landed 4
//! doubles off a line, or the residuals did, depending on the heap's state.
//! With them on a line, declick ran 1-2% faster end to end there at orders
//! 128 and 256, and the output did not change.
//!
//! macOS malloc serves these sizes from a zone with a 512-byte quantum, so they
//! are on a line already and Apple builds keep the plain std::vector. That is
//! also what lets the Xcode projects stay C++11: this needs C++17 aligned new,
//! which every other build of this file now compiles with.
//!
//! That only lines up the hot reads while maxRun + 2*order is a multiple of 8,
//! which the defaults are at every rate but 176.4 kHz; see
//! alignment-research.md for the lead in front of the window that would hold
//! it at any setting, and why it was not worth it.
#if !defined(__APPLE__)
template <class T> struct CacheAlignedAlloc {
    typedef T value_type;
    CacheAlignedAlloc() {}
    template <class U> CacheAlignedAlloc(const CacheAlignedAlloc<U> &) {}
    T * allocate(size_t n) {
        return (T *)::operator new(n * sizeof(T), std::align_val_t(64));
    }
    void deallocate(T * p, size_t) {
        ::operator delete(p, std::align_val_t(64));
    }
    template <class U> bool operator==(const CacheAlignedAlloc<U> &) const { return true; }
    template <class U> bool operator!=(const CacheAlignedAlloc<U> &) const { return false; }
};
#endif

//! A stage's transform: M complex points with its work space, twiddles and bit
//! reversal. A real transform of N = 2M samples is packed two to a point, and
//! `tw` holds the twiddles of N that unpack it.
struct Fft {
    std::vector<double> re, im;       //!< the work, M points
    std::vector<double> stRe, stIm;   //!< M's twiddles, stage by stage
    std::vector<double> twRe, twIm;   //!< N's, the first nTw of them
    std::vector<int>    rev;          //!< bit reversal of M

    void configure(int M, int N, int nTw);
    void clear();
    void run(bool inverse);           //!< over re and im; see fftRadix2()
    size_t heapBytes() const;
};

class Channel;

//! The carpet key's state; see Config::carpet. Runs at carpetPeak sigma in
//! the second being counted, with the samples they have spanned so far, and
//! since the start, for carpetFirst; the last carpetWin seconds' rates, as a
//! ring; the key. Then the Poisson key's (see Config::carpetFano): the bin
//! being counted and its blocks so far; the sums of the finished bins'
//! counts and their squares, over the second being counted and since the
//! start; each second's Fano factor, beside `ring`. Fixed arrays: twenty
//! numbers a second need no allocation. All of it is what a warm pass keeps
//! of the key, so a warm start copies it whole.
struct Carpet {
    double runs = 0.0, samp = 0.0;
    double totRuns = 0.0, totSamp = 0.0;
    double ring[kCarpetMax] = {};
    int    pos = 0, have = 0;
    double key = 0.0;
    double bin = 0.0;
    int    binBlk = 0;
    double s1 = 0.0, s2 = 0.0, binN = 0.0;
    double totS1 = 0.0, totS2 = 0.0, totBinN = 0.0;
    double fRing[kCarpetMax] = {};
};

//! The hiss cut's place in its history; see Config::hissCut.
struct Hiss {
    int pos = 0, have = 0;
    bool ready = false;     //!< every floor has been taken
};

//! The surface key's state, its history apart; see Config::surface. The band's
//! filter; the frame being taken, its sums of the 2nd and 4th powers and its
//! blocks so far; the ring's place and fill; frames since the key was last
//! worked out; the most the two ramps have reached; the key.
struct Surface {
    double z[8] = {};
    double e2 = 0.0, e4 = 0.0;
    int    blk = 0;
    int    pos = 0, have = 0;
    int    since = 0;
    double held = 0.0;
    double key = 0.0;
};

//! The click share's state: the band filter over the input and over what the
//! repair took, their leaky powers, and the share of the body key that is left.
//! See Config::bodyShare.
struct ClickShare {
    double zx[8] = {}, zd[8] = {};
    double px = 0.0, pd = 0.0;
    double key = 0.0;
};

//! What a warm pass keeps (see Channel::beginWarm()), held apart from the
//! channel that ran it: Channel::saveWarm() fills it, Channel::adoptWarm()
//! starts a channel from it as from the warmed channel itself. For a host
//! that goes on streaming the channel it warmed and still starts others warm
//! afterwards - VirtualDJ's, which catches that channel up with the play head
//! and swaps it in - without a third channel to hold the pass. ~20 kB: the
//! carpet key's two rings, the surface key's, the hiss cut's and the crackle floor ceiling.
class WarmState {
public:
    WarmState() {}
    //! Holds a pass, which adoptWarm() will take.
    bool valid() const { return m_valid; }
    void clear() { m_valid = false; }
    size_t heapBytes() const {
        return m_nWarm.capacity() * sizeof(double) + (m_sfRing.capacity() + m_hRing.capacity()) * sizeof(float);
    }

private:
    friend class Channel;
    bool   m_valid = false;
    Config m_cfg;
    Carpet m_c;
    Hiss m_h;
    std::vector<float> m_hRing;
    Surface m_sf;
    ClickShare m_cs;
    uint64_t m_warmBlocks = 0;
    uint64_t m_nWarmT = 0;
    std::vector<double> m_nWarm;
    std::vector<float> m_sfRing;
};

//! One independent channel of processing.
class Channel {
public:
    //! Allocates nothing: configure() is what sizes the pipeline, and nothing
    //! else may be called until it has been. The constructor used to configure
    //! itself at 44.1 kHz defaults, which meant every Channel built a whole
    //! envelope for its caller to replace on the next line - 2.1 MB of it, on
    //! whatever thread the caller happened to be.
    Channel();
    ~Channel();   //!< in the .cpp: inline, its member vectors are kilobytes at every use

    void configure(const Config & cfg);
    void reset();

    //! Swap in a config that needs the same buffers, without resetting - so a
    //! host moving Sensitivity, Extent, Repair depth, Passes or Dry/Wet does
    //! not punch a `latency`-sample hole in the audio. Returns false if the new
    //! config is structurally different, in which case the caller has to
    //! configure() and accept the discontinuity.
    bool retune(const Config & cfg);

    //! Streaming, push/pull because the pipeline holds config().latency
    //! samples: feed everything, then take whatever is ready.
    //!
    //!   ch.push(in, n, stride);
    //!   size_t k = ch.available();
    //!   ch.pull(out, k, stride);
    //!
    //! All channels configured alike consume and produce in lockstep, so one
    //! available() query covers the whole frame.
    template<typename Sample>
    void push(const Sample * in, size_t frames, size_t stride);

    size_t available() const { return m_outCount; }

    template<typename Sample>
    void pull(Sample * out, size_t frames, size_t stride);

    //! End of stream: run `latency` zeros through so the tail comes out. The
    //! zeros are not audio, as prime()'s are not: the stream's last samples
    //! are judged against the music before them, not against the silence
    //! after. Anything pushed afterwards starts as a stream does after prime().
    void drain();

    //! Pre-roll, for a host that insists on n samples out for n samples in.
    //! Feeding `latency` zeros up front makes `available() >= n` hold after
    //! every subsequent push of n - for any n, any block size - so push/pull
    //! pairs can run forever without underrunning. The cost is that the output
    //! is then delayed by `latency` relative to the input, which is what a VST
    //! declares through setInitialDelay(). Mechanically the same operation as
    //! drain(); named separately because the intent is the opposite one.
    //!
    //! A host that can READ AHEAD does not have to pay that delay and should
    //! not call this at all. What the repair needs is the samples that come
    //! after the ones it is fixing, not a delay as such; a caller that can
    //! reach them - a file player can, a live input cannot - satisfies the
    //! model by feeding them early instead of by holding the output back:
    //!
    //!     while (ch.available() < n) { read n more from the source; ch.push(...); }
    //!     ch.pull(out, n, stride);
    //!
    //! No arithmetic about `latency` is needed, because available() already
    //! knows, and an underrun cannot happen because the pull only runs once
    //! available() says it can be satisfied. Measured against this core run
    //! over a whole file in one go, the output is then bit-identical and output
    //! frame i is input frame i - no delay at all - at n of 64, 128, 256, 512,
    //! 600, 1024 and 2048. It costs latency/n extra reads on the first block
    //! and one per block after that, which leaves the source between `pad` and
    //! `pad + kBlock` ahead of what is being heard.
    //!
    //! Two things the caller owes in return. The source ends up ahead, so
    //! anything derived from its read position - elapsed time, end of stream -
    //! runs early by that much and has to be offset; otherwise the last samples
    //! are still in the pipeline when the stream is declared over, and the tail
    //! is lost. And being ahead is a state to maintain, not something to do
    //! once at the start: feed `latency` up front and then go back to n in,
    //! n out, and the head start decays by a block per call until it arrives at
    //! a 512-sample delay, by way of one dropout where it runs out.
    //!
    //! The zeros are marked as not audio - before they go in, since the last of
    //! them completes the first block - so no repair reaches back into them and
    //! they stay out of the noise estimate: the stream's first `latency`
    //! samples are exactly silent, and the first real ones are judged against
    //! real noise rather than against silence.
    void prime() { m_silentUntil = m_fill + m_cfg.latency; feedZeros(); }

    //! WARM START, the same idea for the core's slow state. A host that can
    //! read the track ahead - foobar2000 and VirtualDJ can, a VST or an AU
    //! cannot - gives the core the stream's coming seconds before the stream
    //! itself, and the first seconds are then processed with the keys and the
    //! crackle floor the core has once those seconds are in, instead of with
    //! empty history:
    //!
    //!     ch.beginWarm();
    //!     ch.push(ahead, n, stride);   // Config::warmSeconds() of it; nothing comes out
    //!     ch.endWarm();
    //!     ...then push the stream from the same place, as usual.
    //!
    //! The warm pass is the ordinary pipeline with its output held back, so it
    //! costs what processing those seconds costs (less with the crackle floor
    //! stage off: it runs only the repair, which is all the key reads).
    //! endWarm() puts the audio path back to its opening state, as reset()
    //! does, and keeps what the pass learned:
    //!  - The carpet key, with its Poisson ramp. It stands still while the
    //!    stream goes back over the seconds the pass has seen - it already
    //!    counts them - and goes on from there exactly as it would have: for
    //!    t under the warm length it is what it is at that length, and past it
    //!    it is the cold stream's to the bit. On a clean record whose loud
    //!    opening used to open it for the first half second (*Jueves*, *Ahora
    //!    no me conoces*, *El Marne*), seven seconds' evidence keeps it shut;
    //!    on a crackly one it is open from the first sample.
    //!  - The crackle floor the pass ended with, as a ceiling. The stage's
    //!    history starts again as it always has, and until the stream is past
    //!    the warm length the floor is no higher than that one, as after a
    //!    reopening it is no higher than when the key shut. A loud start can no
    //!    longer make its own few frames the floor; a quiet one keeps the
    //!    floor it had, which is lower than one taken over the loud seconds
    //!    after it (*El abrojito*'s opening bars).
    //! The body key starts afresh: it reads half a second, and was never slow
    //! to open. So does the long-term spectrum the flank repair's pad reads,
    //! which has no pad for the first three seconds: kept, it brought the pad
    //! in from the first sample, and on clean band-limited records that let
    //! the repair act on the body key's opening at the needle drop: 3-25 dB
    //! more at 4.5-10 kHz in their first five seconds, on 15 of a 109-song set.
    //! On that set, in no second of the first seven did the warm start take
    //! 3 dB more than the cold stream, at 1-4.5 or 4.5-10 kHz, with the crackle
    //! floor stage on or off. Past the warm length the output is the cold
    //! stream's to the bit with the stage off; with it on, from a second past
    //! it, within -55 dB (its history takes every fourth frame, counted from a
    //! different start).
    //! Without these calls nothing changes. Neither allocates.
    void beginWarm();
    void endWarm();

    //! The warm start, run on another channel: what this channel's warm pass
    //! kept - the carpet key and the crackle floor ceiling - into `s`, for
    //! adoptWarm() to start other channels from. For a host whose audio
    //! thread cannot afford the warm pass (VirtualDJ's): it warms a channel
    //! of its own on a worker thread, saves the pass, and starts the stream
    //! from it at each restart, while the warmed channel streams on. This
    //! channel must have ended its warm pass and taken nothing since;
    //! otherwise `s` is cleared and this returns false. Allocates only when
    //! `s` has not held a state of this config's shape before: a host that
    //! must not saves once at configure(), from the freshly configured
    //! channel, and clears it.
    bool saveWarm(WarmState & s) const;

    //! reset(), then what `s` holds copied in. From where the warm pass
    //! started, the stream then comes out as the warmed channel's own would,
    //! to the bit; from anywhere else, it starts there with the key and the
    //! ceiling of those seconds, standing still for as long as they did. A
    //! state that is not valid(), or whose config does not structurallyEquals()
    //! this one's, is reset() and false. Does not allocate.
    bool adoptWarm(const WarmState & s);

    const Config & config() const { return m_cfg; }

    //! Diagnostics: how many samples this channel has repaired.
    uint64_t repairedSamples() const { return m_repaired; }
    uint64_t seenSamples() const { return m_seen; }

    //! Diagnostics: how many repaired samples had their estimate clamped to
    //! the local range in repairRun(), on first repairs and on re-repairs. A
    //! clamped estimate means the solve went wrong; on clean records it
    //! should stay near zero. A re-repair counts every time it is done.
    uint64_t clampedSamples() const { return m_clamped; }
    uint64_t reclampedSamples() const { return m_reclamped; }

    //! Clicks the shape fit took. See Config::shape.
    uint64_t shapeFits() const { return m_shFits; }

    //! Diagnostics for the flank repair: spans interpolated again, spans
    //! passed over (longer than maxRun, or too near the window's edge), and
    //! the -40 dB edge of the long-term spectrum in Hz with the pad it gives
    //! now. See Config::flank.
    uint64_t flankSpans() const { return m_flSpans; }
    uint64_t flankSkipped() const { return m_flSkipped; }
    double bandEdge() const { return m_wEdge; }
    int flankPadNow() const { return m_flPOpen; }

    //! Diagnostics for the carpet key: repair blocks it was open in, and its
    //! value now, 0..1. See Config::carpet.
    uint64_t carpetOpenBlocks() const { return m_cOpen; }
    //! The same of the surface key, and the key as it stands.
    uint64_t surfaceOpenBlocks() const { return m_sfOpen; }
    double surfaceKey() const { return m_sf.key; }
    //! The click share, dB. See Config::bodyShare.
    double clickShare() const;
    double carpetKey() const { return m_c.key; }

    //! Diagnostics for the micro stage: frames it took something from. See
    //! Config::micro.
    uint64_t microFrames() const { return m_mCuts; }

    //! Diagnostics for the mid stage: frames it took something from. See
    //! Config::mid.
    uint64_t midFrames() const { return m_dCuts; }

    //! Diagnostics for the crackle floor stage: frames it took something from.
    //! See Config::crackleFloor.
    uint64_t crackleFloorFrames() const { return m_nCuts; }

    //! Diagnostics for the low pop stage: pulses it took. See Config::pop.
    uint64_t popFires() const { return m_pFires; }

    //! Diagnostics: total bytes this channel is holding. Nothing in the
    //! processing path adds to this - see the buffer envelope in Config.
    size_t heapBytes() const;

private:
    //! A block on its way down the chain: the audio, its dry counterpart, what
    //! the repair took from it (before the flank repair), how much of what was
    //! taken is a loud pop, and the run flags. Each stage replaces it with the
    //! block that comes out, and returns false while none does.
    struct Pass {
        double  y[kBlock], d[kBlock], r[kBlock];
        float   x[kBlock];
        uint8_t s[kBlock];
    };
    void step();
    void chain(Pass & p);
    void feedZeros();             //!< `latency` zeros: prime()'s and drain()'s
    //! reset() in parts: the audio path and everything that restarts with it,
    //! and the state a warm start keeps (see beginWarm()).
    void resetPath();
    void resetCarpet();
    void resetFloorHistory();
    //! What endWarm() keeps, from one holder to another: a Channel or a
    //! WarmState either side, which name it alike.
    template <class To, class From> static void copyWarm(To & to, const From & from);
    bool keepStage(Pass & p);           //!< see Config::lowKeep
    bool bodyStage(Pass & p);           //!< the body, mid, fine and micro stages
    bool crackleFloorStage(Pass & p);   //!< see Config::crackleFloor
    bool popStage(Pass & p);            //!< see Config::pop
    bool noteStage(Pass & p);           //!< see Config::noteKeep
    //! The run of `len` samples from stage sample `a`, peaking at `pk`, has
    //! lowKeepWin samples after it: weigh it, and add its low band to m_kAcc.
    void keepRun(uint64_t a, int len, double pk);
    //! The frame starting at stage sample `start` is complete: transform it,
    //! and cut the one two hops before it.
    void bodyHop(uint64_t start);
    //! The key's strength, 0..1, from the strong-run rates of the last
    //! Config::bodyHold seconds, as of the latest repair block.
    double bodyKey() const;
    //! The key as the stage applies it: the strongest of the last
    //! Config::bodyRelease seconds of bodyKey().
    double bodyBeta() const;
    //! The carpet key, once per repair block; see Config::carpet.
    void carpetBlock();
    //! The carpet ramp of a carpet value K, and the Poisson key's of K and a
    //! Fano factor F, with the thresholds raised by wf; see Config::carpetFano.
    double carpetRamp(double K, double wf) const;
    double fanoKey(double K, double F, double wf) const;
    //! The Fano factor of n bins whose counts sum to s1, their squares to s2.
    static double fanoOf(double s1, double s2, double n);
    //! The surface key, once per repair block; see Config::surface.
    void surfaceBlock();
    void surfaceKeyNow();
    void shareBlock();
    //! The note keep's frame starting at its sample `start` is complete.
    void noteHop(uint64_t start);
    //! The low pop stage's frame is complete; its first sample is low-rate
    //! sample j0 of the stream (negative while the lead-in zeros last).
    void popFrame(int64_t j0);
    //! The slow swing a loud pop leaves, from the frame with the pulses taken
    //! out, into z[kPopTail]; pk is the pulse's peak. See Config::popTail.
    void popTail(int from, double pk, double sig, double * z);
    //! The crackle floor stage's frame starting at its sample `start` is
    //! complete: transform it, and cut the one two hops before it.
    void crackleFloorHop(uint64_t start);
    //! The fine stage's frame starting at stage sample `start` is complete:
    //! transform it, and cut the one fineM hops before it. See Config::fine.
    void fineHop(uint64_t start);
    //! The micro stage's frame starting at stage sample `start` is complete
    //! (its fine removal is final): transform it, and cut the one microM hops
    //! before it. See Config::micro.
    void microHop(uint64_t start);
    void growOut();               //!< only reachable by overrunning maxBlock
    void processBlock();          //!< repairs m_win[m_pad .. m_pad+kBlock)
    void detect(int from, int to, int pass);
    //! The shape fit (Config::shape): builds its shapes for the rate, and fits
    //! and subtracts the clicks centred in this block, from m_win, m_full and
    //! m_in, before the first pass. Returns how many it took.
    void shapeBuild();
    int  shapeFit(int to);
    void shapeBand(int end);
    //! The median of the noise ring's first `have` entries; see the .cpp.
    double ringMedian(size_t have);
    //! Repairs bursts that start in [from, to); a burst may run on to `reach`.
    void interpolate(int from, int to, int reach);
    //! Repairs m_win[s..e] with the current model. False if it could not.
    //! `again` for a re-repair: the click is taken from m_dry, and the
    //! repair is not counted a second time. `gain` scales what is taken out
    //! of m_win; m_full takes all of it. See Config::softMin.
    bool repairRun(int s, int e, bool again, double gain);
    //! The interpolation of m_win[s..e] from m_full around it, into m_rhs.
    //! The caller has checked that the span and its context fit the window.
    bool solveSpan(int s, int e);
    //! Repairs every run recorded this block again, with the current model.
    void rerepairRuns();
    //! The flank repair of this block's runs, into m_flAcc; see Config::flank.
    void flankPass();
    void flankSpan(int s, int e, double gain, double strength);
    //! The long-term spectrum of the input, every fourth block, and from it
    //! the -40 dB edge and the flank repair's pad.
    void bandwidthBlock();
    void fitModel(int from, int to);
    //! The fit's autocorrelation from the last one's; see the .cpp.
    bool updateAutocorr(int n, int order);
    //! a[0] = 1, rest zero: pass the audio through unmodelled. Keeps m_arev in
    //! step, which is why the degenerate paths in fitModel() all come here.
    void setUnitModel();

    Config m_cfg;

    //! The window and the two residuals are what the filters stream through,
    //! and m_dry is read alongside m_win; see CacheAlignedAlloc.
#if defined(__APPLE__)
    typedef std::vector<double> AlignedBuf;
#else
    typedef std::vector<double, CacheAlignedAlloc<double> > AlignedBuf;
#endif

    AlignedBuf m_win;             //!< sliding window of input/repaired audio
    std::vector<uint8_t> m_flag;  //!< parallel to m_win: repair mask
    //! Parallel to m_win: in a run repaired at Config::midPeak sigma or more.
    std::vector<uint8_t> m_strong;
    AlignedBuf m_dry;             //!< untouched copy, for the dry/wet mix
    //! m_dry less the clicks the shape fit took: the input the repairs take
    //! their clicks from. m_dry itself stays the input, for the mix and the
    //! delta. Equal to m_dry when the shape fit is off.
    AlignedBuf m_in;
    //! The shape fit. Parallel to m_win: the input's 3-8 kHz power, from four
    //! biquads (m_shB coefficients, m_shZ state) over m_in, worked out up to
    //! window index m_shAt and the rest before each block. m_shQ: the
    //! three shapes, 2 shapeK + 1 each; m_shG: them through the model, with
    //! `order` more each; m_shMi: the inverse of their Gram matrix. The rest
    //! is per-block scratch.
    std::vector<double> m_shBand, m_shQ, m_shG, m_shSum, m_shAvg, m_shMed, m_shChi, m_shCo;
    std::vector<int> m_shPk;
    double m_shB[20] = {};
    double m_shZ[8] = {};
    double m_shMi[9] = {};
    int    m_shAt = 0;
    double m_shSigHint = 0.0;    //!< the last block's residual median; see shapeFit()
    uint64_t m_shFits = 0;
    //! m_win with every repair in full, whatever its Config::softMin gain:
    //! what repairRun() solves against. Solved against m_win, a run's context
    //! held its neighbours' half clicks. After the first pass the refit has
    //! the clicks out and whitens harder, and through it those half clicks
    //! pushed a re-repair out of the local range, to the clamp, which was the
    //! context of the next. Through a cluster of weak runs the estimates went
    //! 0.066, 0.10, 0.18, 0.71, 1.0 against limits of 0.053-0.066, and the
    //! gaps between the runs then read up to 440 sigma and were repaired in
    //! full, at the clamp: a loud burst on Tanturi's Voz de tango at 14.37 s
    //! after Dehum, and smaller ones elsewhere. Equal to m_win wherever every
    //! gain is 1, so the hard repair is unchanged bit for bit.
    AlignedBuf m_full;
    int    m_fill = 0;            //!< samples currently held in m_win
    //! m_win below this is not audio: reset()'s pad, or prime()'s zeros. From
    //! m_tailFrom on, while drain() runs, it is drain()'s; 1 << 30 otherwise.
    int    m_silentUntil = 0;
    int    m_tailFrom = 1 << 30;
    int    m_pad = 0;

    AlignedBuf m_fwd, m_bwd;
    std::vector<double> m_det;
    std::vector<double> m_a, m_ra;
    //! m_a reversed. The forward residual and the interpolation residual both
    //! want sum_k a[k]*x[i-k], which walks one array backwards; holding the
    //! coefficients the other way round turns both into plain inner products.
    std::vector<double> m_arev;
    //! Autocorrelation of m_a, ridged: the first column of every repair's
    //! normal equations. It depends on the model alone, so it is built by the
    //! first repair after each fit and shared by the rest - and blocks with
    //! nothing to repair never build it at all.
    std::vector<double> m_aa;
    std::vector<double> m_aarev;     //!< m_aa reversed, for repairRun()
    bool   m_aaValid = false;
    //! Hann window for the model fit, precomputed. It depends only on the fit
    //! length, which is fixed once configured, so computing it per block cost a
    //! cos() per sample - about nine per output sample at high orders.
    std::vector<double> m_hann;
    int    m_hannLen = 0;
    std::vector<double> m_scratch;   //!< model fitting / median
    //! The last fit's tapered window, behind m_fitLead zeros, and its
    //! autocorrelation before the ridge: what the next pass over the same
    //! window updates instead of recomputing. m_fitLen is its length, 0 once
    //! the window has moved on.
    std::vector<double> m_fitWin;
    std::vector<double> m_fitR;
    std::vector<double> m_delta;     //!< new taper minus m_fitWin
    std::vector<double> m_corr;      //!< updateAutocorr()'s two filters
    int    m_fitLen = 0;
    int    m_fitLead = 0;
    std::vector<double> m_rhs;       //!< interpolation right hand side
    std::vector<double> m_solve;     //!< Cholesky factor
    //! Runs repaired in the current block, as (start, end) pairs, for
    //! Config::rerepair. Runs are disjoint and start inside the block, so
    //! there can be no more than kBlock of them.
    std::vector<int> m_runs;
    std::vector<double> m_runGain;   //!< each run's repair gain, one per pair
    int    m_nruns = 0;

    //! The flank repair; see Config::flank. Every run repaired this block, on
    //! any pass, as (start, end) pairs with its gain, whatever Config::rerepair
    //! says; and the high-passed corrections, aligned with m_win and slid with
    //! it, which the output adds as it leaves for the body stage.
    std::vector<int> m_flRun;
    std::vector<double> m_flGain;
    std::vector<int> m_flOrder;      //!< the runs in start order
    int    m_flN = 0;
    std::vector<double> m_flAcc;
    //! The high-pass, 2 flankHalf + 1 taps, twice: with kFlankPad zeros either
    //! side, -0.0 in m_flHpP and +0.0 in m_flHpN. See flankAddAvx2().
    std::vector<double> m_flHpP, m_flHpN;
    //! The last sample a flank span reached, in m_win's coordinates: the next
    //! block's spans start after it, so no sample is corrected twice.
    int    m_flEnd = 0;
    int    m_flP = 0;                //!< the pad where the key is shut: from the edge alone
    int    m_flPOpen = 0;            //!< ... and where it is open, with flankWide
    //! Blocks since the key was last open, for flankHold; huge until it opens.
    int    m_flSince = 1 << 30;
    //! The repaired block held back for the flank repair, its dry copy, and
    //! m_bBeta as it stood when it was repaired, which is what the body and
    //! fine stages see while it goes through them.
    std::vector<double> m_stY, m_stD;
    std::vector<uint8_t> m_stS;
    bool   m_stHave = false;
    double m_bBetaPrev = 0.0;
    uint64_t m_flSpans = 0, m_flSkipped = 0;
    //! The long-term spectrum for the edge: a 512-point transform of every
    //! fourth block of input, averaged over ~10 s.
    std::vector<double> m_wSpec, m_wWin;
    Fft    m_wFft;
    int    m_wBlock = 0;             //!< blocks since the last transform
    double m_wFrames = 0.0;          //!< transforms averaged so far
    double m_wEdge = 0.0;            //!< Hz; 0 until there is enough of them

    //! The body stage; see Config::body. Rings of repaired (m_bY) and dry
    //! (m_bD) audio and of what it removes from them (m_bR), indexed by the
    //! stage's sample count m_bT. All sized in configure() from bodyN, which
    //! depends on the sample rate alone.
    enum { kBodyFrames = 5 };     //!< the cut frame, two either side
    int    m_bN = 0, m_bH = 0;
    size_t m_bMask = 0;           //!< ring size - 1
    uint64_t m_bT = 0;            //!< samples into the stage
    //! m_bT + 1 at the next hop. A countdown rather than a modulo of m_bT:
    //! a 64-bit divide every sample was a third of the stage's cost on
    //! Haswell with the key shut.
    uint64_t m_bNextHop = 0;
    int    m_bK0 = 0, m_bK1 = 0;  //!< the band, as bins
    int    m_bM0 = 0, m_bM1 = 0;  //!< bins whose magnitudes are kept
    int    m_bHalf = 0;           //!< half-width of the median over frequency
    int    m_bHist = 0;           //!< consecutive frames transformed, to 5
    int    m_bSlot = 0;           //!< where the next frame goes in the rings
    double m_bNorm = 1.0;         //!< sum of the squared window over the hops
    std::vector<double> m_bY, m_bD, m_bR;
    std::vector<double> m_bWin;            //!< periodic Hann
    Fft    m_bFft;
    std::vector<double> m_bMag;            //!< kBodyFrames x (m_bM1-m_bM0+1)
    std::vector<double> m_bXRe, m_bXIm;    //!< kBodyFrames x (m_bK1-m_bK0+1)
    //! The median's window, kept sorted, with one place of pad either side
    //! for sortedReplace()'s vector paths.
    std::vector<double> m_bMed;
    //! Strong runs per repair block, and the rate over bodyRateWin, as rings.
    std::vector<int>    m_bCount;
    std::vector<double> m_bRate;
    std::vector<double> m_bKey;   //!< bodyKey() per block, over bodyRelease
    int    m_bCountPos = 0, m_bRatePos = 0, m_bRateHave = 0, m_bStrong = 0;
    int    m_bKeyPos = 0;

    //! The fine stage; see Config::fine. It reads the body stage's ring of
    //! repaired audio and adds what it removes to m_bR. Sized in configure()
    //! from fineN and fineM.
    int    m_fN = 0, m_fH = 0;
    int    m_fK0 = 0, m_fNb = 0;  //!< the band: m_fNb bins from m_fK0
    int    m_fNbLow = 0;          //!< of them, the first m_fNbLow are below fineMid
    //! The voice guard's window, +-m_fW frames (24 ms), and its lags.
    int    m_fW = 0, m_fLmin = 0, m_fLmax = 0;
    //! How far the cut frame trails the newest: the larger of fineM, for the
    //! quantile after it, and m_fW, for the guard's window.
    int    m_fD = 0;
    //! Frames held: back to the cut frame and the one that has just left the
    //! latest quantile window, whose value has to be taken out of it.
    int    m_fSlots = 0;
    int    m_fQSlots = 0;         //!< rows of m_fQ: windows ending m_fD + 1 back to the newest
    int    m_fESlots = 0;         //!< the guard's envelope, back to the cut frame's window
    int    m_fHist = 0;           //!< consecutive frames transformed, to 2 m_fD + 1
    uint64_t m_fFrame = 0;        //!< frames transformed; frame f is in slot f % m_fSlots
    uint64_t m_fNextHop = 0;      //!< as m_bNextHop
    double m_fNorm = 1.0;         //!< sum of the squared window over the hops
    std::vector<double> m_fWin;            //!< square-root periodic Hann
    Fft    m_fFft;
    std::vector<double> m_fMag;            //!< m_fSlots x (m_dNb + m_fNb)
    std::vector<double> m_fXRe, m_fXIm;    //!< m_fSlots x (m_dNb + m_fNb)
    //! Per bin, the magnitudes of the last fineM frames, kept sorted: a hop
    //! moves one value out and one in.
    std::vector<double> m_fSorted;   //!< (m_dNb + m_fNb) x fineM, a place of pad either side
    //! Whether m_fSorted holds the last fineM frames: not where the kernels
    //! take the quantile straight from the frames. See frameQuantile().
    bool   m_fSortedLive = false;
    //! The fineQ quantile of each window of fineM frames, by the frame that
    //! ends it: frame f in row f % m_fQSlots. The windows before and after
    //! the cut frame are two of these, fineM + 1 frames apart, so each window
    //! is ranked once rather than twice.
    std::vector<double> m_fQ;        //!< m_fQSlots x (m_dNb + m_fNb)
    std::vector<double> m_fE;        //!< the guard's envelope per frame, m_fESlots
    std::vector<double> m_fSeg;      //!< 2 m_fW + 1 of it, around the cut frame
    //! What the fine stage alone removes, a ring like m_bR: the micro stage
    //! reads m_bY less this. And the guard's back-off for each frame it cut,
    //! with the frame's number + 1, for the micro stage's frames near it.
    std::vector<double> m_fR;
    std::vector<double> m_fKeep;
    std::vector<uint64_t> m_fKeepAt;
    size_t m_fKeepMask = 0;
    //! The top band's back-off; see Config::fineMask. The background's
    //! history per band (m_fmR entries each, one per m_fmSegHops frames), its
    //! floor, and each cut frame's back-off by band, kept as m_fKeep is.
    std::vector<double> m_fmRing;    //!< 2 x m_fmR
    std::vector<double> m_fmTmp;     //!< m_fmR, for the quantile
    std::vector<double> m_fBo;       //!< 2 x (m_fKeepMask + 1)
    int    m_fmR = 1, m_fmSegHops = 1, m_fmMinHave = 1;
    int    m_fmPos = 0, m_fmHave = 0, m_fmN = 0;
    double m_fmAcc[2] = { 0.0, 0.0 };
    double m_fmFloor[2] = { 0.0, 0.0 };
    void fineMaskHop(const double * qBefore, const double * qAfter, int nd, int nb, double * bo);

    //! The mid stage; see Config::mid. Its m_dNb bins come first in the fine
    //! stage's band, which then starts at bin m_fK0 - m_dNb: the per-bin rings
    //! above hold m_dNb + m_fNb. The first m_dYieldNb of them are in the body
    //! stage's band. Its guard's envelope, as m_fE; and per hop of the body
    //! stage's count, whether a sample in it lay in a run of midPeak sigma.
    int    m_dNb = 0, m_dYieldNb = 0;
    std::vector<double> m_dE;
    std::vector<uint8_t> m_dRun;
    std::vector<float> m_dAmp;    //!< per hop, the largest repair in such a run
    double m_dRms = 0.0;          //!< sum of a frame's |X|^2 over the band to its mean square
    size_t m_dRunMask = 0;
    int    m_fHShift = 0;         //!< m_fH = 1 << this
    uint64_t m_dCuts = 0;

    //! The micro stage; see Config::micro. As the fine stage, at microN, hop
    //! microN/2, its input m_bY - m_fR read m_mLag samples behind the body
    //! stage's count.
    int    m_mN = 0, m_mH = 0;
    int    m_mK0 = 0, m_mNb = 0, m_mNbLow = 0;
    int    m_mSlots = 0, m_mQSlots = 0;
    int    m_mHist = 0;
    uint64_t m_mLag = 0;
    uint64_t m_mFrame = 0;
    uint64_t m_mNextHop = 0;      //!< in the micro stage's count, m_bT - m_mLag
    uint64_t m_mCuts = 0;
    double m_mNorm = 1.0;
    std::vector<double> m_mWin;
    Fft    m_mFft;
    std::vector<double> m_mMag, m_mXRe, m_mXIm;  //!< m_mSlots x m_mNb
    std::vector<double> m_mSorted;   //!< m_mNb x microM, a place of pad either side
    bool   m_mSortedLive = false;  //!< as m_fSortedLive
    std::vector<double> m_mQ;        //!< m_mQSlots x m_mNb
    //! bodyBeta() as of the latest repair block. It only changes there, and
    //! the fine stage, hopping every N/4 samples, cannot afford to rescan
    //! Config::bodyRelease seconds of key for it each time.
    double m_bBeta = 0.0;

    //! The carpet key; see Config::carpet. Runs at carpetPeak sigma in this
    //! repair block; the key's state; repair blocks it was open in.
    int    m_cBlk = 0;
    Carpet m_c;
    uint64_t m_cOpen = 0;

    //! The surface key; see Config::surface. Its band's four biquads; its
    //! state; the frames' powers, their kurtoses and room to select in, each
    //! surfaceHist long; repair blocks it was open in; the cut's strength by
    //! the body key alone, which is what the low pop stage goes by.
    double m_sfB[20] = {};
    Surface m_sf;
    double m_csB[20] = {};          //!< the click share's band; see Config::bodyShare
    ClickShare m_cs;
    std::vector<float> m_sfRing;
    uint64_t m_sfOpen = 0;
    double m_bOwn = 0.0;

    //! The crackle floor stage; see Config::crackleFloor. Rings of the finished
    //! audio (m_nY), its dry counterpart (m_nD) and what the stage removes
    //! (m_nR), indexed by its sample count m_nT. Per kept bin, m_nM0 .. m_nM0 +
    //! m_nNb - 1: the last five frames' transform and power, the per-bin cut's
    //! weight (the band ramped in and out). Per followed bin, the first
    //! m_nTop of those: the power summed over 7 bins, the floor's
    //! history as a ring and kept sorted, the floor, the floor as it stood
    //! when the key last shut, the gain with its release. Per place in the
    //! ring, the take it stands at. Held only while the stage is on.
    enum { kFloorFrames = 5, kFloorDec = 4, kShutCycle = 16 };
    int    m_nN = 0, m_nH = 0;
    size_t m_nMask = 0;
    uint64_t m_nT = 0;
    uint64_t m_nNextHop = 0;      //!< as m_bNextHop
    int    m_nK0 = 0, m_nM0 = 0, m_nNb = 0, m_nTop = 0;
    int    m_nHist = 0;           //!< consecutive frames transformed, to 5
    int    m_nSlot = 0;
    uint64_t m_nCutCount = 0;     //!< frames whose gain has been worked out
    int    m_nHave = 0, m_nPos = 0;  //!< floor values held, and where the next goes
    uint64_t m_nTaken = 0;        //!< takes since the start; a shut key's value stands for kShutCycle / kFloorDec
    uint64_t m_nEarly = 0;        //!< of those, the ones in the stream's first two seconds
    uint64_t m_nShutHops = 0;     //!< hops since the key shut
    uint64_t m_nSinceOpen = 0;    //!< floor values taken since the key opened
    bool   m_nOpen = false;       //!< the key was open at the last hop
    bool   m_nHasSaved = false;   //!< m_nSaved holds a floor
    bool   m_nKeep = false;       //!< this opening keeps under m_nSaved
    double m_nNorm = 1.0;
    double m_nRel = 0.0;          //!< the release's step, per hop
    uint64_t m_nCuts = 0;
    std::vector<double> m_nY, m_nD, m_nR;
    std::vector<double> m_nWin;
    Fft    m_nFft;
    std::vector<double> m_nP, m_nPb, m_nXRe, m_nXIm;   //!< kFloorFrames x m_nNb
    std::vector<double> m_nRing;     //!< m_nTop x crackleFloorHist
    std::vector<double> m_nSorted;   //!< m_nTop x (crackleFloorHist + 2), padded either side
    std::vector<double> m_nFloor, m_nSaved, m_nG;   //!< m_nTop
    //! m_nTop: the value going into each bin's window and the one it replaces,
    //! gathered so that the whole row goes through the tiled kernel at once.
    std::vector<double> m_nIn, m_nOut;
    std::vector<double> m_nWarm;     //!< m_nTop: the floor a warm pass ended with
    std::vector<uint64_t> m_nAt;     //!< crackleFloorHist
    std::vector<double> m_nWf;     //!< m_nNb
    //! The floor's cap; see Config::crackleFloorRef0. The reference band's
    //! bins m_nRefA .. m_nRefB - 1 (none: no cap), each lower bin's cap as a
    //! factor on the reference, and room for the median.
    int    m_nRefA = 0, m_nRefB = 0;
    std::vector<double> m_nCap, m_nRefTmp;

    //! The low keep; see Config::lowKeep. Rings of the repaired audio (m_kY),
    //! its dry counterpart (m_kD), what the repair removed (m_kRm), the run
    //! flag (m_kS) and the low band going back (m_kAcc), indexed by its sample
    //! count m_kT. m_kFir: the low-pass. The run being followed (m_kLen > 0)
    //! and those waiting for the samples after them (m_kPend, a ring).
    //! Always held, sized from the rate alone.
    struct KeepRun { uint64_t a; int len; double pk; };
    size_t m_kMask = 0, m_kPMask = 0;
    uint64_t m_kT = 0, m_kStart = 0;
    int    m_kLen = 0;
    double m_kPeak = 0.0;
    size_t m_kHead = 0, m_kTail = 0;
    std::vector<double> m_kY, m_kD, m_kRm, m_kAcc, m_kFir;
    std::vector<double> m_kHpP, m_kHpN, m_kV;   //!< m_kFir padded for the flank kernel; one run's values
    std::vector<uint8_t> m_kS;
    std::vector<KeepRun> m_kPend;

    //! The low pop stage; see Config::pop. Rings of the finished audio (m_pY),
    //! its dry counterpart (m_pDry) and what the stage removes (m_pR), indexed
    //! by its sample count m_pT. m_pFir: the decimating low-pass, 2 m_pHalf + 1
    //! taps, also the interpolator. m_pLow: the last kPopN low-rate samples,
    //! the first m_pFill of them in; m_pJ0: the stream's low-rate index of
    //! m_pLow[0]. The rest is per-frame scratch, sized once. Held only while
    //! the stage is on.
    struct PopCand { int s, L; bool loud; double T; double v[kPopLmax]; };
    int    m_pD = 0, m_pHalf = 0;
    size_t m_pMask = 0;
    uint64_t m_pT = 0;
    uint64_t m_pNext = 0;          //!< the next m_pT a low-rate sample is centred popHalf before
    int    m_pFill = 0;
    int64_t m_pJ0 = 0;
    uint64_t m_pFires = 0;
    std::vector<double> m_pY, m_pDry, m_pR, m_pFir, m_pLow;
    std::vector<float> m_pX;      //!< beside m_pR: its loud pops alone
    std::vector<double> m_pTail;  //!< the tail's bumps, kPopTailK rows of kPopTail
    std::vector<float> m_pClk;    //!< beside m_pLow: the largest earlier removal per low-rate sample
    std::vector<double> m_pF, m_pA, m_pB, m_pC, m_pE, m_pEb, m_pW, m_pRc, m_pG, m_pCh, m_pTmp;
    std::vector<uint8_t> m_pBad;
    std::vector<PopCand> m_pCand;
    std::vector<int> m_pOrd;

    //! The note keep; see Config::noteKeep. Rings of the finished audio (m_vY),
    //! its dry counterpart (m_vD) and what goes back (m_vR), by its sample
    //! count m_vT. m_vP: the last kNoteFrames frames' power, bins m_vK0 .. on,
    //! m_vNb of them; m_vL: their logs, summed. Held only while it is on.
    enum { kNoteFrames = 3 };
    size_t m_vMask = 0;
    int    m_vK0 = 0, m_vNb = 0, m_vSlot = 0;
    uint64_t m_vT = 0, m_vNextHop = 0;
    double m_vNorm = 1.0;
    Fft    m_vFft, m_vInv;         //!< N points, two real signals at once; N / 2, one
    std::vector<float> m_vX;      //!< beside m_vD: what of it is a loud pop
    std::vector<double> m_vY, m_vD, m_vR, m_vWin, m_vP, m_vL;
    //! The hiss cut; see Config::hissCut. m_vKeep: how many of the m_vNb bins
    //! the note keep may return. m_hBands bands, kHissStep bins apart, the
    //! first centred kHissStep bins into them; m_hRing their beds' history,
    //! m_hSort a band's to select in, m_hFloor the floors, m_hOpen how far each
    //! is open, m_hRamp the ramp at the lower edge by bin.
    enum { kHissStep = 16 };
    void hissFrame(const double * P);
    int    m_vKeep = 0, m_hBands = 0;
    Hiss   m_h;
    std::vector<float> m_hRing, m_hSort;
    std::vector<double> m_hFloor, m_hOpen, m_hRamp, m_hCut;

    std::vector<double> m_madRing; //!< |forward residual| history
    int    m_madPos = 0;
    bool   m_madFull = false;
    double m_scale = 1e-6;
    double m_medHint = 0.0;        //!< last ringMedian(), where to look next

    //! Finished samples, as a fixed-capacity ring - m_out.size() IS the
    //! capacity, so reset() must not clear() it. It used to be a vector that
    //! grew by push_back to 65536 samples and was then compacted with erase(),
    //! which meant a 720 kB reallocation a second or so into every stream, on
    //! the audio thread.
    std::vector<double> m_out;
    size_t m_outHead = 0;          //!< read position
    size_t m_outCount = 0;         //!< samples held

    uint64_t m_repaired = 0, m_seen = 0;
    uint64_t m_clamped = 0, m_reclamped = 0;

    //! The warm start; see beginWarm(). Whether output is held back; repair
    //! blocks processed; how many of them the warm pass has already counted;
    //! and the crackle floor stage's samples it saw, over which m_nWarm caps
    //! the floor.
    bool     m_warming = false;
    uint64_t m_blocks = 0;
    uint64_t m_warmBlocks = 0;
    uint64_t m_nWarmT = 0;
};

//! The inner-product kernels this process runs: "avx2" where the CPU and OS
//! support AVX2 and FMA, chosen when the module loads, otherwise "sse2";
//! "neon" on every AArch64 CPU; "scalar" anywhere else. Wide and baseline
//! differ in the last bits, so output is bit-reproducible per kernel, not
//! across machines.
const char * kernelName();

//! For tests and benchmarks: false pins the baseline kernels even where AVX2
//! or NEON is available, true goes back to choosing. Process-wide and not
//! thread-safe - call it before any processing starts.
void allowWideKernels(bool allow);

//! Levinson-Durbin. `a` receives order+1 coefficients with a[0] == 1.
//! Returns false if the autocorrelation is degenerate.
bool levinson(const double * r, int order, double * a);

//! Banded symmetric Toeplitz Cholesky solve, half-bandwidth `band`.
//! `d` holds the Toeplitz first column (band+1 entries). Solves G x = b in
//! place on `b`. Returns false if not positive definite. `scratch` is left
//! holding the Cholesky factor.
bool solveBandedToeplitz(const double * d, int band, double * b, int n,
                         std::vector<double> & scratch);

} // namespace declick

#endif // DECLICK_CORE_H

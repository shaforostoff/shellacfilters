/* ========================================
 *  preset_roundtrip - every parameter survives a save/load cycle.
 *
 *  This exists because `depth` once got written by make() and skipped by
 *  parse(), which silently shifted every field after it. A blind spot like
 *  that does not show up in a smoke test: the dialog looks right, the DSP
 *  runs, and only a saved-and-reloaded chain comes back wrong.
 *
 *  Uses only dsp_preset_builder/parser, so it needs the SDK but not an
 *  installed foobar2000.
 * ======================================== */

#include "stdafx_host.h"

#include "../foo_dsp_declick/declick_preset.h"
#include "../foo_dsp_decrackle/decrackle_preset.h"
#include "../foo_dsp_dehum/dehum_preset.h"
#include "../foo_dsp_deverb/deverb_preset.h"
#include "../foo_dsp_paraeq/paraeq_preset.h"

#include <stdio.h>

#include <string>

namespace {

int g_failures = 0;

void check(bool ok, const char * what) {
    if (!ok) { printf("  FAIL  %s\n", what); ++g_failures; }
}

void checkNear(double got, double want, const char * what) {
    // Params are floats; the preset stores them as floats. Exact is expected.
    if (got != want) {
        printf("  FAIL  %s: got %.9g, want %.9g\n", what, got, want);
        ++g_failures;
    }
}

void compare(const declick::Params & got, const declick::Params & want,
             const char * label) {
    printf("%s\n", label);
    checkNear(got.sensitivity, want.sensitivity, "sensitivity");
    checkNear(got.extent,      want.extent,      "extent");
    checkNear(got.maxLengthMs, want.maxLengthMs, "maxLengthMs");
    checkNear(got.depth,       want.depth,       "depth");
    checkNear(got.dryWet,      want.dryWet,      "dryWet");
    check(got.passes == want.passes, "passes");
    check(got.order  == want.order,  "order");
    check(got.delta  == want.delta,  "delta");
    check(got.decrackle == want.decrackle, "decrackle");
    check(got.deepTop == want.deepTop, "deepTop");
    check(got.hissCut == want.hissCut, "hissCut");
}

declick::Params roundTrip(const declick::Params & in) {
    dsp_preset_impl preset;
    declick_preset::make(in, preset);
    return declick_preset::parse(preset);
}

//! A version-1 preset, as written by the build that shipped before `depth`
//! existed: same field order, minus depth.
void makeLegacyV1(const declick::Params & p, dsp_preset & out) {
    dsp_preset_builder builder;
    builder << (t_uint32)1;
    builder << p.sensitivity << p.extent << p.maxLengthMs << p.dryWet;
    builder << (t_uint32)p.passes << (t_uint32)p.order;
    builder.finish(declick_preset::guid(), out);
}

//! A version-3 preset, as written before `decrackle` was appended to it.
void makeLegacyV3(const declick::Params & p, dsp_preset & out) {
    dsp_preset_builder builder;
    builder << (t_uint32)3;
    builder << p.sensitivity << p.extent << p.maxLengthMs << p.depth << p.dryWet;
    builder << (t_uint32)p.passes << (t_uint32)p.order << (t_uint32)(p.delta ? 1 : 0);
    builder.finish(declick_preset::guid(), out);
}

//! A version-2 preset, as written before `delta` existed.
void makeLegacyV2(const declick::Params & p, dsp_preset & out) {
    dsp_preset_builder builder;
    builder << (t_uint32)2;
    builder << p.sensitivity << p.extent << p.maxLengthMs << p.depth << p.dryWet;
    builder << (t_uint32)p.passes << (t_uint32)p.order;
    builder.finish(declick_preset::guid(), out);
}

} // anonymous namespace

int main() {
    // 1. Defaults survive.
    {
        declick::Params d = declick::Params::defaults();
        compare(roundTrip(d), d, "defaults round-trip");
    }

    // 2. Every settable field away from its default, so a shifted read cannot
    //    accidentally pass.
    {
        declick::Params p = declick::Params::defaults();
        p.sensitivity = 0.8125f;   // exact in binary, no rounding to argue about
        p.order       = 256;
        p.delta       = true;
        p.decrackle   = false;
        p.deepTop     = true;
        p.hissCut     = 6;
        compare(roundTrip(p), p, "non-default values round-trip");
        p.order = 64;
        compare(roundTrip(p), p, "order 64 round-trips");
    }

    // 2b. The fields the dialog does not show are written and read as their
    //     defaults, and an order off the three choices lands on the nearest.
    {
        declick::Params p = declick::Params::defaults();
        p.extent      = 0.375f;
        p.maxLengthMs = 6.5f;
        p.depth       = 0.25f;
        p.passes      = 3;
        p.dryWet      = 0.75f;
        p.order       = 48;
        declick::Params want = declick::Params::defaults();
        want.order = 64;
        compare(roundTrip(p), want, "hidden fields go out and come back as defaults");
        p.order = 176;
        want.order = 128;
        compare(roundTrip(p), want, "order 176 lands on 128");
        p.order = 192;
        want.order = 256;
        compare(roundTrip(p), want, "order 192 lands on 256");
    }

    // 3. Extremes, after sanitize() has had its say.
    {
        declick::Params p = declick::Params::defaults();
        p.sensitivity = 1.0f; p.dryWet = 0.0f; p.order = 8;
        p.delta = false;
        declick::Params want = p;
        want.order = 64;
        want.dryWet = 1.0f;   // Dry/Wet is no longer settable: always fully wet
        compare(roundTrip(p), want, "extremes round-trip");
    }

    // 4. A version-1 preset still loads: what it set that is still settable
    //    survives, and everything else is at its default.
    {
        declick::Params p = declick::Params::defaults();
        p.sensitivity = 0.8125f;
        p.extent      = 0.375f;
        p.maxLengthMs = 6.5f;
        p.dryWet      = 0.75f;
        p.passes      = 3;
        p.order       = 48;
        p.depth       = 123.0f;   // never written; must not come back

        dsp_preset_impl preset;
        makeLegacyV1(p, preset);
        const declick::Params got = declick_preset::parse(preset);

        declick::Params want = declick::Params::defaults();
        want.sensitivity = p.sensitivity;
        want.order       = 64;    // 48, on the nearest of the three
                                  // and its Dry/Wet 0.75 ignored: fully wet
        compare(got, want, "version-1 preset upgrades");
    }

    // 4b. A version-2 preset loads with delta off, whatever it was set to.
    {
        declick::Params p = declick::Params::defaults();
        p.sensitivity = 0.8125f;
        p.depth       = 0.25f;
        p.order       = 48;
        p.delta       = true;     // never written; must not come back

        dsp_preset_impl preset;
        makeLegacyV2(p, preset);
        const declick::Params got = declick_preset::parse(preset);

        declick::Params want = declick::Params::defaults();
        want.sensitivity = p.sensitivity;
        want.order       = 64;
        compare(got, want, "version-2 preset upgrades");
    }

    // 4c. A version-3 preset from before the switches loads with Decrackle on,
    //     Deep top-band cleaning off and everything else as saved.
    {
        declick::Params p = declick::Params::defaults();
        p.sensitivity = 0.8125f;
        p.order       = 256;
        p.delta       = true;
        dsp_preset_impl preset;
        makeLegacyV3(p, preset);
        compare(declick_preset::parse(preset), p, "version-3 preset without the switches");
    }

    // 4d. And the other way: a build from before the switches reads up to
    //     delta and stops, so what it reads must be where it was.
    {
        declick::Params p = declick::Params::defaults();
        p.sensitivity = 0.8125f;
        p.order       = 256;
        p.delta       = true;
        p.decrackle   = false;
        p.deepTop     = true;
        p.hissCut     = 6;
        dsp_preset_impl preset;
        declick_preset::make(p, preset);
        dsp_preset_parser parser(preset);
        t_uint32 ver = 0, passes = 0, order = 0, delta = 0;
        float s = 0, e = 0, l = 0, d = 0, w = 0;
        parser >> ver >> s >> e >> l >> d >> w >> passes >> order >> delta;
        printf("older build reads a new preset\n");
        check(ver == 3u, "still version 3");
        checkNear(s, p.sensitivity, "sensitivity");
        checkNear(w, 1.0f, "dryWet, fully wet");
        check(order == 256u, "order");
        check(delta == 1u, "delta");
    }

    // 4e. Bypass, foobar2000's own, after the switches: it round-trips, it is
    //     off when not asked for and in a preset from before it, and it moves
    //     nothing in front of it.
    {
        declick::Params p = declick::Params::defaults();
        p.sensitivity = 0.8125f;
        p.order       = 256;
        p.delta       = true;
        p.decrackle   = false;
        p.deepTop     = true;
        p.hissCut     = 6;
        bool bypass = false;
        dsp_preset_impl preset;
        declick_preset::make(p, preset, true);
        compare(declick_preset::parse(preset, &bypass), p, "bypass preset, other fields");
        check(bypass, "bypass round-trips on");
        compare(declick_preset::parse(preset), p, "and reads without asking for it");

        declick_preset::make(p, preset);
        bypass = true;
        declick_preset::parse(preset, &bypass);
        check(!bypass, "bypass defaults to off");

        makeLegacyV3(p, preset);
        bypass = true;
        declick_preset::parse(preset, &bypass);
        check(!bypass, "a preset from before it reads bypass off");

        GUID other = declick_preset::guid();
        other.Data1 ^= 1;
        dsp_preset_builder builder;
        builder << (t_uint32)0xDEADBEEF;
        builder.finish(other, preset);
        bypass = true;
        declick_preset::parse(preset, &bypass);
        check(!bypass, "a foreign preset reads bypass off");
    }

    // 4f. A preset that ends at Decrackle reads Deep top-band cleaning and
    //     Bypass off, and everything in front of them as saved.
    {
        declick::Params p = declick::Params::defaults();
        p.sensitivity = 0.8125f;
        p.decrackle   = false;
        dsp_preset_impl preset;
        dsp_preset_builder builder;
        builder << (t_uint32)3;
        builder << p.sensitivity << p.extent << p.maxLengthMs << p.depth << p.dryWet;
        builder << (t_uint32)p.passes << (t_uint32)p.order << (t_uint32)0;
        builder << (t_uint32)0;   // decrackle off, and nothing after it
        builder.finish(declick_preset::guid(), preset);
        bool bypass = true;
        compare(declick_preset::parse(preset, &bypass), p, "preset without deepTop");
        check(!bypass, "and bypass off");
    }

    // 4g. A preset that ends at Bypass, from before Hiss cut, reads it off and
    //     everything in front of it as saved; one past the top lands on it.
    {
        declick::Params p = declick::Params::defaults();
        p.sensitivity = 0.8125f;
        p.deepTop     = true;
        for (int k = 0; k < 2; ++k) {
            dsp_preset_impl preset;
            dsp_preset_builder builder;
            builder << (t_uint32)3;
            builder << p.sensitivity << p.extent << p.maxLengthMs << p.depth << p.dryWet;
            builder << (t_uint32)p.passes << (t_uint32)p.order << (t_uint32)0;
            builder << (t_uint32)1 << (t_uint32)1 << (t_uint32)1;   // decrackle, deepTop, bypass
            if (k) { builder << (t_uint32)0xFFFFFFFFu; p.hissCut = declick::Params::kMaxHissCut; }
            builder.finish(declick_preset::guid(), preset);
            bool bypass = false;
            compare(declick_preset::parse(preset, &bypass), p,
                    k ? "preset with a Hiss cut past the top" : "preset without hissCut");
            check(bypass, "and bypass on");
        }
    }

    // 5. A preset belonging to somebody else is ignored, not misread.
    {
        dsp_preset_impl preset;
        dsp_preset_builder builder;
        builder << (t_uint32)0xDEADBEEF << 1.0f << 2.0f;
        GUID other = declick_preset::guid();
        other.Data1 ^= 1;
        builder.finish(other, preset);

        compare(declick_preset::parse(preset), declick::Params::defaults(),
                "foreign preset falls back to defaults");
    }

    // 6. Truncated payload: must fall back, must not throw out of parse().
    {
        dsp_preset_impl preset;
        dsp_preset_builder builder;
        builder << (t_uint32)declick_preset::version << 0.5f;   // and nothing else
        builder.finish(declick_preset::guid(), preset);

        compare(declick_preset::parse(preset), declick::Params::defaults(),
                "truncated preset falls back to defaults");
    }

    // 7. Same guarantee for the other component in the pack.
    {
        using airwindows::DeCrackleParams;
        DeCrackleParams p;
        p.filter = 0.8125f; p.window = 0.375f; p.threshold = 0.625f;
        p.surface = 0.125f; p.dryWet = 0.75f;
        p.sanitize();

        dsp_preset_impl preset;
        decrackle_preset::make(p, preset);
        const DeCrackleParams got = decrackle_preset::parse(preset);

        printf("decrackle round-trip\n");
        checkNear(got.filter,    p.filter,    "filter");
        checkNear(got.window,    p.window,    "window");
        checkNear(got.threshold, p.threshold, "threshold");
        checkNear(got.surface,   p.surface,   "surface");
        checkNear(got.dryWet,    p.dryWet,    "dryWet");
    }

    // 8. And for dehum. Values are deliberately all different from each other
    //    and from the defaults, so a field read out of position cannot pass.
    {
        using dehum::Params;
        Params p;
        p.sensitivity = 0.3125f;
        p.bandwidth   = 2.375f;
        p.searchTo    = 275.0f;
        p.harmonics   = 6;
        p.frequency   = 123.5f;
        p.rumbleHz    = 47.0f;
        p.dryWet      = 0.8125f;
        p.delta       = true;
        p.sanitize();

        dsp_preset_impl preset;
        dehum_preset::make(p, preset);
        bool bypassed = true;
        const Params got = dehum_preset::parse(preset, &bypassed);

        printf("dehum round-trip\n");
        checkNear(got.sensitivity, p.sensitivity, "sensitivity");
        checkNear(got.bandwidth,   p.bandwidth,   "bandwidth");
        checkNear(got.searchTo,    p.searchTo,    "searchTo");
        checkNear(got.frequency,   p.frequency,   "frequency");
        checkNear(got.rumbleHz,    p.rumbleHz,    "rumbleHz");
        checkNear(got.dryWet,      1.0f,          "dryWet 0.8125 goes out as fully wet");
        check(got.harmonics == p.harmonics, "harmonics");
        check(got.delta == p.delta, "delta");
        check(!bypassed, "bypass off by default");

        // Bypass, foobar2000's own, appended after delta.
        dsp_preset_impl byp;
        dehum_preset::make(p, byp, true);
        bypassed = false;
        const Params gotByp = dehum_preset::parse(byp, &bypassed);
        check(bypassed, "bypass round-trips");
        check(gotByp == got, "and leaves the parameters alone");

        // A version-2 preset from before Bypass (and with Dry/Wet at 0, once
        // a bypass of its own): bypass off, and fully wet.
        dsp_preset_impl v2;
        {
            dsp_preset_builder b;
            b << (t_uint32)2;
            b << p.sensitivity << p.bandwidth << p.searchTo << p.frequency
              << p.rumbleHz << 0.0f;
            b << (t_uint32)p.harmonics << (t_uint32)1;
            b.finish(dehum_preset::guid(), v2);
        }
        bypassed = true;
        const Params gotV2 = dehum_preset::parse(v2, &bypassed);
        check(!bypassed, "a version-2 preset without Bypass reads it as off");
        check(gotV2 == got, "and an older Dry/Wet 0 is ignored: fully wet");

        // A version-1 preset, from before delta existed, loads with it off.
        dsp_preset_impl v1;
        {
            dsp_preset_builder b;
            b << (t_uint32)1;
            b << p.sensitivity << p.bandwidth << p.searchTo << p.frequency
              << p.rumbleHz << p.dryWet;
            b << (t_uint32)p.harmonics;
            b.finish(dehum_preset::guid(), v1);
        }
        Params wantV1 = got;
        wantV1.delta = false;
        check(dehum_preset::parse(v1) == wantV1, "version-1 preset upgrades with delta off");

        // Frequency and Rumble both have an off value of 0 that sits outside
        // their live ranges; sanitize() must leave it alone rather than clamping
        // it up to the bottom of the range, or "auto" would become "pinned at
        // 10 Hz" on every save.
        Params off = Params::defaults();
        off.frequency = 0.0f;
        off.rumbleHz = 0.0f;
        dsp_preset_impl p2;
        dehum_preset::make(off, p2);
        const Params back = dehum_preset::parse(p2);
        checkNear(back.frequency, 0.0f, "frequency 0 survives as automatic");
        checkNear(back.rumbleHz,  0.0f, "rumble 0 survives as off");

        // A preset owned by something else, and a truncated one.
        dsp_preset_impl foreign;
        GUID other = dehum_preset::guid();
        other.Data1 ^= 1;
        foreign.set_owner(other);
        foreign.set_data("junk", 4);
        check(dehum_preset::parse(foreign) == Params::defaults(),
              "a foreign preset falls back to the defaults");

        dsp_preset_impl short_;
        dsp_preset_builder b;
        b << (t_uint32)dehum_preset::version << 0.5f;   // and nothing else
        b.finish(dehum_preset::guid(), short_);
        check(dehum_preset::parse(short_) == Params::defaults(),
              "a truncated preset falls back to the defaults");
    }

    // Deverb: every field off its default, a foreign preset and a truncated one.
    {
        using deverb::Params;
        Params p;
        p.strength = 0.3125f;
        p.maxCut   = 22.0f;
        p.slight   = true;
        p.echo     = false;
        p.delta    = true;
        dsp_preset_impl preset;
        deverb_preset::make(p, preset, true);
        bool bypassed = false;
        printf("deverb round-trip\n");
        check(deverb_preset::parse(preset, &bypassed) == p, "parameters");
        check(bypassed, "bypass");

        dsp_preset_impl foreign;
        GUID other = deverb_preset::guid();
        other.Data1 ^= 1;
        foreign.set_owner(other);
        foreign.set_data("junk", 4);
        check(deverb_preset::parse(foreign) == Params::defaults(), "a foreign preset falls back to the defaults");

        dsp_preset_impl short_;
        dsp_preset_builder b;
        b << (t_uint32)deverb_preset::version << 0.25f;
        b.finish(deverb_preset::guid(), short_);
        check(deverb_preset::parse(short_) == Params::defaults(), "a truncated preset falls back to the defaults");
    }

    // 9. And for the equaliser, which has the most fields of the four and four
    //    switches among them, which a builder writes as t_uint32 and a careless
    //    parser could read back as something else.
    {
        using paraeq::Params;
        Params p;
        p.hpFrequency  =   137.5f;
        p.hpSlope      =       2;
        p.lfGain       =    -7.25f;
        p.lfFrequency  =   213.0f;
        p.lfBell       =    true;
        p.lmfGain      =    11.5f;
        p.lmfFrequency =  1750.0f;
        p.lmfQ         =     3.25f;
        p.hmfGain      =    -4.75f;
        p.hmfFrequency =  3300.0f;
        p.hmfQ         =     0.75f;
        p.hfGain       =    17.0f;
        p.hfFrequency  = 11000.0f;
        p.hfBell       =    true;
        p.outputGain   =    -2.5f;
        p.bypass       =    true;
        p.sanitize();

        dsp_preset_impl preset;
        paraeq_preset::make(p, preset);
        const Params got = paraeq_preset::parse(preset);

        printf("paraeq round-trip\n");
        checkNear(got.hpFrequency,  p.hpFrequency,  "hpFrequency");
        checkNear(got.lfGain,       p.lfGain,       "lfGain");
        checkNear(got.lfFrequency,  p.lfFrequency,  "lfFrequency");
        checkNear(got.lmfGain,      p.lmfGain,      "lmfGain");
        checkNear(got.lmfFrequency, p.lmfFrequency, "lmfFrequency");
        checkNear(got.lmfQ,         p.lmfQ,         "lmfQ");
        checkNear(got.hmfGain,      p.hmfGain,      "hmfGain");
        checkNear(got.hmfFrequency, p.hmfFrequency, "hmfFrequency");
        checkNear(got.hmfQ,         p.hmfQ,         "hmfQ");
        checkNear(got.hfGain,       p.hfGain,       "hfGain");
        checkNear(got.hfFrequency,  p.hfFrequency,  "hfFrequency");
        checkNear(got.outputGain,   p.outputGain,   "outputGain");
        check(got.hpSlope == p.hpSlope, "hpSlope");
        check(got.lfBell  == p.lfBell,  "lfBell");
        check(got.hfBell  == p.hfBell,  "hfBell");
        check(got.bypass  == p.bypass,  "bypass");
        check(got == p, "every field together");

        // The switches are stored as integers, so what matters is that false
        // comes back false rather than as whatever byte happened to follow.
        Params allOff = Params::defaults();
        allOff.lfBell = false; allOff.hfBell = false; allOff.bypass = false;
        allOff.hpSlope = 0;
        dsp_preset_impl p2;
        paraeq_preset::make(allOff, p2);
        check(paraeq_preset::parse(p2) == allOff, "the switches survive being off");

        dsp_preset_impl foreign;
        GUID other = paraeq_preset::guid();
        other.Data1 ^= 1;
        foreign.set_owner(other);
        foreign.set_data("junk", 4);
        check(paraeq_preset::parse(foreign) == Params::defaults(),
              "a foreign preset falls back to the defaults");

        dsp_preset_impl short_;
        dsp_preset_builder b;
        b << (t_uint32)paraeq_preset::version << 0.5f;   // and nothing else
        b.finish(paraeq_preset::guid(), short_);
        check(paraeq_preset::parse(short_) == Params::defaults(),
              "a truncated preset falls back to the defaults");
    }

    if (g_failures == 0) { printf("\nOK\n"); return 0; }
    printf("\n%d failure(s)\n", g_failures);
    return 1;
}

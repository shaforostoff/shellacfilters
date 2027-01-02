/* ========================================
 *  foo_dsp_deverb - preset (de)serialisation
 * ======================================== */

#include "stdafx.h"
#include "deverb_preset.h"

using deverb::Params;

namespace deverb_preset {

GUID guid() {
    // {7D0A8E52-3C41-4B96-9E1F-5A27C86B40D3}
    static const GUID g =
        { 0x7d0a8e52, 0x3c41, 0x4b96, { 0x9e, 0x1f, 0x5a, 0x27, 0xc8, 0x6b, 0x40, 0xd3 } };
    return g;
}

void make(const Params & params, dsp_preset & out, bool bypass) {
    Params p = params;
    p.sanitize();
    dsp_preset_builder builder;
    builder << (t_uint32)version;
    builder << p.strength << p.maxCut;
    builder << (t_uint32)(p.slight ? 1 : 0) << (t_uint32)(p.echo ? 1 : 0) << (t_uint32)(p.delta ? 1 : 0)
            << (t_uint32)(bypass ? 1 : 0);
    builder.finish(guid(), out);
}

Params parse(const dsp_preset & in, bool * bypass) {
    Params p;
    bool bypassed = false;
    if (in.get_owner() == guid()) {
        try {
            dsp_preset_parser parser(in);
            t_uint32 ver = 0;
            parser >> ver;
            if (ver == (t_uint32)version) {
                Params tmp;
                t_uint32 slight = 0, echo = 0, delta = 0, byp = 0;
                parser >> tmp.strength >> tmp.maxCut >> slight >> echo >> delta >> byp;
                tmp.slight = slight != 0;
                tmp.echo = echo != 0;
                tmp.delta = delta != 0;
                p = tmp;
                bypassed = byp != 0;
            }
        } catch (...) {}
    }
    p.sanitize();
    if (bypass) *bypass = bypassed;
    return p;
}

} // namespace deverb_preset

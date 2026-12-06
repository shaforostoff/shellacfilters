/* ========================================
 *  foo_dsp_retune - preset (de)serialisation
 * ======================================== */

#include "stdafx.h"
#include "retune_preset.h"

#include <mutex>

using retune::Params;

namespace retune_preset {

GUID guid() {
    // {A781C839-7001-4287-A3BA-F9ED7843F4F9}
    static const GUID g =
        { 0xa781c839, 0x7001, 0x4287, { 0xa3, 0xba, 0xf9, 0xed, 0x78, 0x43, 0xf4, 0xf9 } };
    return g;
}

void make(const Params & params, dsp_preset & out) {
    Params p = params;
    p.sanitize();
    dsp_preset_builder builder;
    builder << (t_uint32)version;
    builder << p.percent;
    builder << p.stopSeconds << p.startSeconds;
    builder << (t_uint32)(p.fromTags ? 1 : 0);
    builder.finish(guid(), out);
}

Params parse(const dsp_preset & in) {
    Params p = Params::defaults();
    if (in.get_owner() == guid()) {
        try {
            dsp_preset_parser parser(in);
            t_uint32 ver = 0;
            parser >> ver;
            if (ver >= 1u && ver <= 4u) {
                // Into a scratch copy, so a stream that runs out half way
                // leaves the defaults rather than half a setting.
                Params tmp = Params::defaults();
                parser >> tmp.percent;
                if (ver >= 2u) parser >> tmp.stopSeconds >> tmp.startSeconds;
                if (ver == 2u) tmp.stopSeconds = Params::defaults().stopSeconds;
                if (ver >= 4u) {
                    t_uint32 fromTags = 0;
                    parser >> fromTags;
                    tmp.fromTags = fromTags != 0;
                }
                p = tmp;
            }
        } catch (...) {
            p = Params::defaults();
        }
    }
    p.sanitize();
    return p;
}

bool core_read(Params & out) {
    out = Params::defaults();
    dsp_config_manager::ptr api;
    if (!dsp_config_manager::tryGet(api)) return false;
    dsp_preset_impl preset;
    if (!api->core_query_dsp(guid(), preset)) return false;
    out = parse(preset);
    return true;
}

void core_write(const Params & params, bool insertIfAbsent) {
    dsp_config_manager::ptr api;
    if (!dsp_config_manager::tryGet(api)) return;

    dsp_preset_impl preset;
    make(params, preset);

    if (!insertIfAbsent) {
        dsp_preset_impl existing;
        if (!api->core_query_dsp(guid(), existing)) return;
    }

    // Replaces in place where it already sits. A first insertion goes last:
    // the restoration components ahead of it want the transfer at the speed
    // it was made at - Dehum's mains hum is at 50 or 60 Hz there and nowhere
    // else.
    api->core_enable_dsp(preset, dsp_config_manager::default_insert_last);
}

void core_remove() {
    dsp_config_manager::ptr api;
    if (dsp_config_manager::tryGet(api)) api->core_disable_dsp(guid());
}

float startPercent(const metadb_handle_ptr & track, bool fromTags) {
    if (!fromTags || !track.is_valid()) return 0.0f;
    metadb_info_container::ptr info;
    if (!track->get_info_ref(info) || !info.is_valid()) return 0.0f;
    return (float)retune::tagPercent(info->info().meta_get("RETUNE", 0));
}

namespace {
std::mutex        g_lastLock;
metadb_handle_ptr g_last;
}

metadb_handle_ptr lastTrack() {
    std::lock_guard<std::mutex> lock(g_lastLock);
    return g_last;
}

void setLastTrack(const metadb_handle_ptr & track) {
    std::lock_guard<std::mutex> lock(g_lastLock);
    g_last = track;
}

} // namespace retune_preset

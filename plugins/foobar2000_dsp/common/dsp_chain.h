/* ========================================
 *  dsp_chain.h - one DSP's preset in foobar2000's live DSP chain
 *
 *  Shared by the components with an element in the main window, ParaEQ and
 *  Retune. Include after stdafx.h. Main thread only, as everything on
 *  dsp_config_manager is.
 * ======================================== */

#ifndef FOO_DSP_COMMON_DSP_CHAIN_H
#define FOO_DSP_COMMON_DSP_CHAIN_H

namespace dsp_chain {

//! The preset the chain holds for `guid`; false if the DSP is not in it.
inline bool query(const GUID & guid, dsp_preset & out) {
    dsp_config_manager::ptr api;
    return dsp_config_manager::tryGet(api) && api->core_query_dsp(guid, out);
}

//! Replaces the DSP's preset in place, so the user's ordering against the
//! other components survives an edit. One that is not in the chain goes last
//! if `insertIfAbsent`, and is otherwise left out.
inline void write(const dsp_preset & preset, bool insertIfAbsent) {
    dsp_preset_impl existing;
    if (!insertIfAbsent && !query(preset.get_owner(), existing)) return;
    dsp_config_manager::ptr api;
    if (dsp_config_manager::tryGet(api))
        api->core_enable_dsp(preset, dsp_config_manager::default_insert_last);
}

inline void remove(const GUID & guid) {
    dsp_config_manager::ptr api;
    if (dsp_config_manager::tryGet(api)) api->core_disable_dsp(guid);
}

} // namespace dsp_chain

#endif // FOO_DSP_COMMON_DSP_CHAIN_H

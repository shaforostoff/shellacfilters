# ---------------------------------------------------------------------------
# foo_dsp_deverb - Windows only so far; the core itself is portable.
# ---------------------------------------------------------------------------

fb2k_component(foo_dsp_deverb "Deverb"
    SOURCES
        component.cpp
        deverb_core.cpp
        deverb_preset.cpp
        deverb_scout.cpp
        dsp_deverb.cpp

        deverb_core.h
        deverb_preset.h
        deverb_scout.h
        resource.h
        stdafx.h
        version.h

    WIN32_SOURCES
        config_dialog.cpp
        foo_dsp_deverb.rc
)

# ---------------------------------------------------------------------------
# foo_dsp_retune
# ---------------------------------------------------------------------------

fb2k_component(foo_dsp_retune "Retune"
    SOURCES
        component.cpp
        dsp_retune.cpp
        retune_core.cpp
        retune_output.cpp
        retune_preset.cpp
        retune_transport.cpp

        retune_core.h
        retune_output.h
        retune_preset.h
        retune_transport.h
        resource.h
        stdafx.h
        version.h

    # The speed control, the dialog round it and the Default UI element, all
    # GDI.
    WIN32_SOURCES
        config_dialog.cpp
        retune_panel.cpp
        ui_element.cpp
        foo_dsp_retune.rc

        retune_panel.h

    # The same control in Cocoa, for the configuration window and the layout
    # element.
    MAC_SOURCES
        retune_mac.mm
)

# SetWindowTheme, for the checkbox in the speed control.
if(WIN32)
    target_link_libraries(foo_dsp_retune PRIVATE uxtheme)
endif()

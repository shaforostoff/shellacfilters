# ---------------------------------------------------------------------------
# foo_dsp_paraeq
# ---------------------------------------------------------------------------

# msimg32 is not needed - everything is drawn with plain GDI so the component
# keeps loading on the oldest Windows the rest of the project supports.
fb2k_component(foo_dsp_paraeq "Parametric EQ"
    SOURCES
        component.cpp
        dsp_paraeq.cpp
        paraeq_calibrate.cpp
        paraeq_core.cpp
        paraeq_preset.cpp
        womic_capture.cpp
        womic_decoder.cpp

        calibrate_host.h
        calibrate_worker.h
        paraeq_calibrate.h
        paraeq_core.h
        paraeq_preset.h
        resource.h
        stdafx.h
        version.h
        womic_capture.h
        womic_decoder.h

    # The dialog, the curve editor it hosts and the UI element all draw with
    # GDI.
    WIN32_SOURCES
        calibrate_dialog.cpp
        config_dialog.cpp
        paraeq_editor.cpp
        ui_element.cpp
        wasapi_capture.cpp
        foo_dsp_paraeq.rc

        paraeq_editor.h
        wasapi_capture.h

    # The same editor in Cocoa, for the DSP's configuration window and the
    # layout element.
    MAC_SOURCES
        paraeq_editor_mac.mm
        config_view_mac.mm
        ui_element_mac.mm
        calibrate_window_mac.mm
        coreaudio_capture.cpp

        paraeq_editor_mac.h
        calibrate_window_mac.h
        coreaudio_capture.h
)

# The calibration window's microphone input is WASAPI, which is COM, on Windows,
# or a phone over Winsock.
if(WIN32)
    target_link_libraries(foo_dsp_paraeq PRIVATE ole32 ws2_32 iphlpapi)
else()
    # On macOS it is a HAL IOProc, and AVFoundation asks for the permission.
    target_link_libraries(foo_dsp_paraeq PRIVATE "-framework CoreAudio" "-framework AVFoundation")
endif()

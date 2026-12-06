/* ========================================
 *  foo_dsp_retune - the speed control, Windows
 *
 *  One owner-drawn child window holding everything the setting needs: a
 *  slider centred on 0 %, and beside it two fields that both show the value
 *  and take it typed - per cent of speed and cents of pitch. Used unchanged by
 *  the Preferences dialog and the Default UI element; what differs between
 *  them is the Host.
 *
 *  Mouse: drag the thumb, or press anywhere on the track to jump there and
 *  drag on; shift for a tenth of the speed; near 0 it snaps unless shift is
 *  held. Double-click or ctrl+click for 0 %. Wheel and arrow keys step 0.1 %,
 *  with shift 0.01 %, with ctrl one cent; page up and down 1 %; Home 0 %.
 *
 *  Fields: type a number and press Enter, or leave the field. A suffix wins
 *  over the field it is typed in - "44c" in the per cent field is 44 cents,
 *  "2.6%" in the cents field is 2.6 % - and a comma works as the decimal
 *  point. Escape puts back what was there; up and down step as on the slider.
 *
 *  Where the host says so, a Stop button too - the turntable's stop and start,
 *  see retune_transport.h - with the ramp times in the context menu.
 *
 *  And where the host hands it a key (setKeySteps), two buttons either side
 *  of the slider that set the speed putting the track on the nearest key
 *  below and the nearest above it: "Gm -3.72%" and "G#m +2.01%", or
 *  "G#m@435 +0.85%" where the keys are at A=435 for the year.
 *
 *  Where the host offers it, a "Retune based on tags" checkbox: each new
 *  track starts at the speed in its RETUNE tag (see retune::tagPercent).
 *
 *  Changes reach the host at most every 25 ms while a drag or a held key is
 *  under way, and at once when it ends.
 * ======================================== */

#ifndef FOO_DSP_RETUNE_PANEL_H
#define FOO_DSP_RETUNE_PANEL_H

#include <windows.h>

#include "retune_core.h"

namespace retune_panel {

enum Color { kColorBackground, kColorText, kColorSelection };

class Host {
public:
    virtual ~Host() {}

    //! The setting moved, in per cent.
    virtual void panelChanged(float percent) = 0;

    //! Whether Retune is in the DSP chain; when not, the control is drawn
    //! dimmed and offers a button to put it there.
    virtual bool panelEngaged() { return true; }
    virtual void panelEngage() {}

    //! A context menu entry that takes Retune out of the chain, where the
    //! host can do that.
    virtual bool panelCanRemove() { return false; }
    virtual void panelRemove() {}

    //! Theme. Refusing falls back to system colours and the GUI font.
    virtual bool  panelColor(Color, COLORREF &) { return false; }
    virtual HFONT panelFont() { return NULL; }

    //! Default UI layout editing: the control takes no input while it is on.
    virtual bool panelLayoutEditMode() { return false; }

    //! Whether to offer the Stop / Start button: in the main window, where
    //! there is playback to stop, not in a dialog editing a preset.
    virtual bool panelTransport() { return false; }

    //! The stop and start ramp times, for the context menu to show and set.
    virtual void panelRampTimes(float & stopSeconds, float & startSeconds) {
        stopSeconds = 1.0f; startSeconds = 0.7f;
    }
    virtual void panelSetRampTimes(float stopSeconds, float startSeconds) {
        (void)stopSeconds; (void)startSeconds;
    }

    //! Whether to offer "Retune based on tags", whether it is on, and the
    //! user ticking or clearing it.
    virtual bool panelOffersTags() { return false; }
    virtual bool panelFromTags() { return false; }
    virtual void panelSetFromTags(bool on) { (void)on; }
};

//! Parses what was typed into a field. `centsField` says what a bare number
//! means; a % or c / ct / cent / cents suffix overrides it. Returns false for
//! anything that is not one number. The result is not clamped.
bool parseValue(const wchar_t * text, bool centsField, double & percentOut);

class Panel {
public:
    explicit Panel(Host & host);
    ~Panel();

    HWND create(HWND parent, const RECT & rc, int id, float percent);
    HWND wnd() const { return m_wnd; }

    //! From outside - the chain changed. Ignored mid-drag; a field being
    //! typed in keeps what is typed.
    void  setPercent(float percent);
    float percent() const { return m_value; }

    void refreshTheme();     //!< colours or font changed
    void refreshEngaged();   //!< ask the host again whether it is in the chain
    void refreshEditMode();  //!< layout editing switched on or off
    void flushPush();        //!< anything held back by the throttle goes now
    void refreshTransport(); //!< the Stop / Start button's label and state
    void refreshFromTags();  //!< the checkbox, from the host

    //! The two settings that put the playing track on a key, or none
    //! (`have` false) for a track without a key and TUNING.
    void setKeySteps(bool have, const retune::KeyStep & down, const retune::KeyStep & up);

private:
    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    static void transportChanged(void * ctx);
    static LRESULT CALLBACK editProc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleEdit(HWND edit, UINT msg, WPARAM wp, LPARAM lp, bool & handled);

    void theme();
    void layout();
    void paint(HDC dc, const RECT & client);
    void updateFields(bool force);

    bool   editable() const;
    int    scale(int px) const;
    int    valueToX(double v) const;
    double unitsPerPixel() const;
    bool   onThumb(POINT pt) const;

    //! Sets the value from the user. `push`: hand it to the host (throttled).
    void setValue(double v, bool push);
    void step(int dir, bool fine, bool cents, bool coarse);
    void commitField(HWND edit);
    void contextMenu(POINT screen);
    void refreshKeyButtons();
    void schedulePush();

    Host &   m_host;
    HWND     m_wnd = NULL;
    HWND     m_editPct = NULL;
    HWND     m_editCents = NULL;
    HWND     m_button = NULL;
    HWND     m_transport = NULL;
    HWND     m_keyDown = NULL, m_keyUp = NULL;  //!< onto the key below / above
    HWND     m_fromTags = NULL;                 //!< Retune based on tags
    HWND     m_tip = NULL;                      //!< its tooltip
    bool     m_haveKeys = false;
    float    m_keyDownPct = 0.0f, m_keyUpPct = 0.0f;
    bool     m_listening = false;

    float    m_value = 0.0f;
    bool     m_engaged = true;

    // drag
    bool     m_dragging = false;
    int      m_lastX = 0;
    double   m_raw = 0.0;       //!< unsnapped drag position

    // throttle
    bool     m_dirty = false;
    bool     m_timer = false;
    DWORD    m_lastPush = 0;

    // theme
    COLORREF m_colBack = 0, m_colText = 0, m_colSel = 0, m_colDim = 0, m_colTrack = 0;
    HBRUSH   m_brBack = NULL;
    HFONT    m_font = NULL;
    int      m_dpi = 96;

    // geometry
    RECT     m_track = {};      //!< thumb travel, the line runs through its middle
    RECT     m_pctBox = {}, m_centsBox = {};
    POINT    m_pctUnit = {}, m_centsUnit = {};
    int      m_thumbR = 7;
};

} // namespace retune_panel

#endif // FOO_DSP_RETUNE_PANEL_H

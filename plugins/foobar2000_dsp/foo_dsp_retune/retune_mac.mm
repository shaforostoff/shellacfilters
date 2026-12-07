/* ========================================
 *  foo_dsp_retune - macOS: the speed control, the configuration view and
 *  the layout element
 *
 *  The counterpart of retune_panel.cpp, config_dialog.cpp and ui_element.cpp
 *  in one file, because each of the three is short here: AppKit has the
 *  slider and the text fields already, and what is left is the wiring.
 *
 *  The control: a slider from -20 % to +20 % with 0 in the middle, and two
 *  fields that show the setting and take it typed - per cent of speed and
 *  cents of pitch. Typing follows retune::parseValue: a bare number means the
 *  field it is in, a % or c suffix says otherwise, a comma is a decimal point.
 *  Return or leaving the field applies it, Escape puts back what was there,
 *  the up and down arrows step it - 0.1 % in the per cent field, one cent in
 *  the cents field, a tenth of either with shift. On the slider, shift holds
 *  off the snap to 0; double-click it for 0 %. Right-click for Reset, a
 *  semitone either way, and adding Retune to the chain or taking it out.
 *
 *  In the layout element there is a Stop button as well: the turntable's stop
 *  and start (retune_transport.h), with the ramp times in the right-click
 *  menu; two buttons onto the playing track's nearest key below and above,
 *  from its KEY and TUNING tags (retune_preset::keySteps); and the "Retune
 *  based on tags" checkbox. Each new track starts at 0 %, or with the
 *  checkbox ticked at the speed in its RETUNE tag.
 *
 *  The layout element answers to `retune` on a line of View -> Layout -> Edit
 *  Layout:
 *
 *      splitter horizontal style=thin
 *       playlist
 *       retune
 *       playback-controls
 *
 *  and makes the Windows element's three decisions (see ui_element.cpp): no
 *  setting of its own, copies kept level through the DSP chain, and a Retune
 *  that is not in the chain drawn dimmed with a button that puts it there.
 * ======================================== */

#include "stdafx.h"

#import <Cocoa/Cocoa.h>

#include "retune_preset.h"
#include "retune_transport.h"

#include <math.h>

using retune::Params;

namespace {

const NSTimeInterval kPushInterval = 0.025;

NSString * formatPercent(double v) {
    if (fabs(v) < 0.005) return @"0.00";
    return [NSString stringWithFormat:@"%+.2f", v];
}

NSString * formatCents(double v) {
    const double c = retune::centsOfPercent(v);
    if (fabs(c) < 0.05) return @"0.0";
    return [NSString stringWithFormat:@"%+.1f", c];
}

double clampValue(double v) {
    Params p = Params::defaults();
    p.percent = (float)v;
    p.sanitize();
    return p.percent;
}

//! One step of `v`: 0.1 % (fine 0.01 %), or in cents one cent (fine 0.1).
double stepped(double v, int dir, bool cents, bool fine) {
    if (cents) {
        const double s = fine ? 0.1 : 1.0;
        const double k = retune::centsOfPercent(v) / s;
        const double nk = dir > 0 ? floor(k + 1e-6) + 1.0 : ceil(k - 1e-6) - 1.0;
        return retune::percentOfCents(nk * s);
    }
    const double s = fine ? 0.01 : 0.1;
    const double k = v / s;
    const double nk = dir > 0 ? floor(k + 1e-6) + 1.0 : ceil(k - 1e-6) - 1.0;
    return nk * s;
}

bool shiftHeld() {
    return ([NSEvent modifierFlags] & NSEventModifierFlagShift) != 0;
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// The control
// ---------------------------------------------------------------------------

@protocol FooDspRetuneHost <NSObject>
- (void)retuneChanged:(float)percent;
- (BOOL)retuneEngaged;
- (void)retuneEngage;
- (BOOL)retuneCanRemove;
- (void)retuneRemove;
//! The Stop / Start button and its ramp times: the layout element only.
- (BOOL)retuneHasTransport;
- (float)retuneStopSeconds;
- (float)retuneStartSeconds;
- (void)retuneSetStopSeconds:(float)stopSeconds startSeconds:(float)startSeconds;
//! "Retune based on tags": whether to offer it, whether it is on, and the
//! user ticking or clearing it.
- (BOOL)retuneOffersTags;
- (BOOL)retuneFromTags;
- (void)retuneSetFromTags:(BOOL)on;
@end

@class FooDspRetuneView;
static void retune_transport_changed(void * ctx);

//! NSSlider with a double-click and a hook for the end of a drag, which is
//! when the throttled push should go at once. -mouseDown: runs the whole
//! tracking loop, so returning from it is the mouse coming up.
@interface FooDspRetuneSlider : NSSlider
@property (nonatomic, copy) void (^onDoubleClick)(void);
@property (nonatomic, copy) void (^onTrackingEnded)(void);
@end

@implementation FooDspRetuneSlider
- (void)mouseDown:(NSEvent *)event {
    if (event.clickCount == 2 && self.onDoubleClick) {
        self.onDoubleClick();
        return;
    }
    [super mouseDown:event];
    if (self.onTrackingEnded) self.onTrackingEnded();
}
@end

@interface FooDspRetuneView : NSView <NSTextFieldDelegate>
- (instancetype)initWithFrame:(NSRect)frame percent:(float)percent host:(id<FooDspRetuneHost>)host;
- (float)percent;
- (void)takePercent:(float)percent;
- (void)refreshEngaged;
- (void)refreshTransport;
- (void)refreshFromTags;
//! The two settings that put the playing track on a key, or none.
- (void)setKeySteps:(BOOL)have down:(const retune::KeyStep &)down up:(const retune::KeyStep &)up;
- (void)flushPush;
@end

@implementation FooDspRetuneView {
    __weak id<FooDspRetuneHost> _host;
    FooDspRetuneSlider * _slider;
    NSTextField *        _pct;
    NSTextField *        _cents;
    NSTextField *        _pctUnit;
    NSTextField *        _centsUnit;
    NSButton *           _add;
    NSButton *           _transport;
    NSButton *           _keyDown;
    NSButton *           _keyUp;
    NSButton *           _fromTags;
    BOOL                 _haveKeys;
    float                _keyDownPct, _keyUpPct;
    float                _value;
    BOOL                 _engaged;
    BOOL                 _dirty;
    BOOL                 _pending;
    NSTimeInterval       _lastPush;
}

- (instancetype)initWithFrame:(NSRect)frame percent:(float)percent host:(id<FooDspRetuneHost>)host {
    if ((self = [super initWithFrame:frame])) {
        _host = host;
        _value = (float)clampValue(percent);
        _engaged = [host retuneEngaged];

        _slider = [[FooDspRetuneSlider alloc] initWithFrame:NSZeroRect];
        _slider.minValue = retune::kMinPercent;
        _slider.maxValue = retune::kMaxPercent;
        _slider.doubleValue = _value;
        _slider.continuous = YES;
        _slider.numberOfTickMarks = 9;
        _slider.tickMarkPosition = NSTickMarkPositionBelow;
        _slider.allowsTickMarkValuesOnly = NO;
        _slider.target = self;
        _slider.action = @selector(sliderMoved:);
        _slider.toolTip = @"Speed and pitch together. Shift holds off the snap to 0; "
                          @"double-click for 0 %.";
        __weak FooDspRetuneView * weakSelf = self;
        _slider.onDoubleClick = ^{ [weakSelf setValue:0.0 push:YES]; [weakSelf flushPush]; };
        _slider.onTrackingEnded = ^{ [weakSelf flushPush]; };
        [self addSubview:_slider];

        _pct   = [self makeField:@"Speed change in per cent. Type a number; add c for cents."];
        _cents = [self makeField:@"Pitch change in cents. Type a number; add % for per cent."];
        _pctUnit   = [NSTextField labelWithString:@"%"];
        _centsUnit = [NSTextField labelWithString:@"cents"];
        _pctUnit.textColor = [NSColor secondaryLabelColor];
        _centsUnit.textColor = [NSColor secondaryLabelColor];
        [self addSubview:_pctUnit];
        [self addSubview:_centsUnit];

        _add = [NSButton buttonWithTitle:@"Add to DSP chain" target:self action:@selector(engage:)];
        [self addSubview:_add];

        if ([host retuneHasTransport]) {
            _transport = [NSButton buttonWithTitle:@"Start" target:self action:@selector(transportPressed:)];
            [_transport sizeToFit];
            _transport.title = @"Stop";
            _transport.toolTip = @"Brings the record to a stop as a turntable would, then pauses. "
                                 @"Press again, or play, to start it again; pressed during the stop, "
                                 @"it spins back up. Stopped or paused, it starts playback with the "
                                 @"record spinning up from a standstill.";
            [self addSubview:_transport];
            retune_transport::addListener(&retune_transport_changed, (__bridge void *)self);

            // Hidden until the host hands over a key.
            _keyDown = [NSButton buttonWithTitle:@"" target:self action:@selector(keyPressed:)];
            _keyUp   = [NSButton buttonWithTitle:@"" target:self action:@selector(keyPressed:)];
            _keyDown.toolTip = @"Slows the track onto the nearest key below, from its KEY and TUNING tags.";
            _keyUp.toolTip   = @"Speeds the track onto the nearest key above, from its KEY and TUNING tags.";
            _keyDown.hidden = YES;
            _keyUp.hidden = YES;
            [self addSubview:_keyDown];
            [self addSubview:_keyUp];
        }

        if ([host retuneOffersTags]) {
            _fromTags = [NSButton checkboxWithTitle:@"Retune based on tags"
                                             target:self action:@selector(fromTagsPressed:)];
            _fromTags.toolTip = @"Each new track starts at the speed in its RETUNE tag, for example "
                                @"\"-3.95% to A=440 (key Ab to G)\". foo_rubato can fill the RETUNE "
                                @"field. Changes under 1 % are left alone.";
            [_fromTags sizeToFit];
            [self addSubview:_fromTags];
        }

        [self refreshFields:YES];
        [self applyEngaged];
        [self arrange];
        [self refreshTransport];
        [self refreshFromTags];
    }
    return self;
}

- (void)dealloc {
    if (_transport) retune_transport::removeListener(&retune_transport_changed, (__bridge void *)self);
}

- (void)transportPressed:(id)sender {
    [self flushPush];
    retune_transport::toggle();
    [self refreshTransport];
}

- (void)refreshTransport {
    if (!_transport) return;
    NSString * title = retune_transport::stopping() ? @"Start" : @"Stop";
    if (![_transport.title isEqualToString:title]) _transport.title = title;
    _transport.enabled = _engaged && retune_transport::available();
}

- (void)refreshFromTags {
    if (!_fromTags) return;
    const NSControlStateValue want = [_host retuneFromTags] ? NSControlStateValueOn
                                                            : NSControlStateValueOff;
    if (_fromTags.state != want) _fromTags.state = want;
}

- (void)fromTagsPressed:(id)sender {
    [self flushPush];
    [_host retuneSetFromTags:![_host retuneFromTags]];
    [self refreshFromTags];
    [self refreshFields:YES];
}

- (void)setKeySteps:(BOOL)have down:(const retune::KeyStep &)down up:(const retune::KeyStep &)up {
    if (!_keyDown) return;
    NSString * tDown = @"", * tUp = @"";
    if (have) {
        _keyDownPct = (float)clampValue(down.percent);
        _keyUpPct   = (float)clampValue(up.percent);
        tDown = [NSString stringWithFormat:@"%s%s  %+.2f%%", retune::keyName(down.root, down.minor),
                                           down.a435 ? "@435" : "", (double)_keyDownPct];
        tUp   = [NSString stringWithFormat:@"%s%s  %+.2f%%", retune::keyName(up.root, up.minor),
                                           up.a435 ? "@435" : "", (double)_keyUpPct];
    }
    const BOOL changed = have != _haveKeys || ![_keyDown.title isEqualToString:tDown]
                                           || ![_keyUp.title isEqualToString:tUp];
    _haveKeys = have;
    if (!changed) return;
    _keyDown.title = tDown;
    _keyUp.title = tUp;
    _keyDown.hidden = !have;
    _keyUp.hidden = !have;
    [self arrange];
}

- (void)keyPressed:(NSButton *)sender {
    if (!_haveKeys) return;
    [self setValue:(sender == _keyUp ? _keyUpPct : _keyDownPct) push:YES];
    [self flushPush];
    [self refreshFields:YES];
}

- (NSTextField *)makeField:(NSString *)tip {
    NSTextField * f = [[NSTextField alloc] initWithFrame:NSZeroRect];
    f.alignment = NSTextAlignmentRight;
    f.bezeled = YES;
    f.bezelStyle = NSTextFieldRoundedBezel;
    f.editable = YES;
    f.selectable = YES;
    f.delegate = self;
    f.target = self;
    f.action = @selector(fieldCommitted:);
    f.toolTip = tip;
    f.cell.sendsActionOnEndEditing = YES;
    f.cell.scrollable = YES;
    [self addSubview:f];
    return f;
}

- (BOOL)isFlipped { return YES; }

- (void)resizeSubviewsWithOldSize:(NSSize)oldSize {
    [self arrange];
}

//! Width of a push button holding `title`.
- (CGFloat)buttonWidth:(NSString *)title {
    NSDictionary * a = @{ NSFontAttributeName: _keyDown.font ?: [NSFont systemFontOfSize:0] };
    return ceil([title sizeWithAttributes:a].width) + 28;
}

//! One row when there is room, otherwise stacked:
//!
//!   [Stop]  slider  [Add to DSP chain]  [field] %  [field] cents
//!   [x] Retune based on tags            [Gm -3.72%] [G#m +2.01%]
//!
//!   [field] %  [field] cents      [Add to DSP chain] [Stop]
//!   [Gm -3.72%] [G#m +2.01%]        [x] Retune based on tags
//!                    slider
- (void)arrange {
    const NSRect b = self.bounds;
    const CGFloat W = b.size.width, H = b.size.height;
    const CGFloat m = 8, gap = 4, sep = 12, fieldH = 22, pctW = 66, centsW = 66, sliderH = 26;
    [_pctUnit sizeToFit];
    [_centsUnit sizeToFit];
    [_add sizeToFit];
    const CGFloat uP = _pctUnit.frame.size.width, uC = _centsUnit.frame.size.width;
    const CGFloat blockW = pctW + gap + uP + sep + centsW + gap + uC;
    const CGFloat btnW = _engaged ? 0 : _add.frame.size.width;
    const CGFloat tw = _transport ? _transport.frame.size.width : 0;
    const CGFloat chkW = _fromTags ? _fromTags.frame.size.width : 0;
    const CGFloat btnH = _transport ? _transport.frame.size.height : _add.frame.size.height;

    // The key buttons sit under the two fields, each at least half their
    // width so the pair lines up with them.
    const CGFloat half = floor((blockW - gap) / 2);
    CGFloat kdW = 0, kuW = 0;
    if (_haveKeys) {
        kdW = MAX([self buttonWidth:_keyDown.title], half);
        kuW = MAX([self buttonWidth:_keyUp.title], half);
    }
    const CGFloat keysW = _haveKeys ? kdW + gap + kuW : 0;
    const CGFloat colW = MAX(keysW, blockW);
    const CGFloat colH = fieldH + ((_haveKeys || _fromTags) ? gap + btnH : 0);

    // One row or stacked is decided on the widest key labels there can be,
    // so the layout does not flip from one track to the next.
    CGFloat colWMax = colW;
    if (_keyDown) colWMax = MAX(colWMax, 2 * MAX([self buttonWidth:@"G#m@435  +8.88%"], half) + gap);
    CGFloat rowNeed = colWMax + (btnW ? btnW + sep : 0) + (tw ? tw + sep : 0) + sep + 120;
    if (chkW) rowNeed = MAX(rowNeed, colWMax + sep + chkW);
    const BOOL oneRow = (W - 2 * m >= rowNeed) || (H < colH + sliderH + 3 * m);

    CGFloat bx, by, sx, sw, sy, btx, bty, tx, ty, kdX, kuX, kY, cX, cY;
    if (oneRow) {
        const CGFloat colX = W - m - colW;
        const CGFloat colY = floor((H - colH) / 2);
        const CGFloat cy = _fromTags ? colY + fieldH / 2 : floor(H / 2);
        bx = W - m - blockW;
        by = colY;
        kY = colY + fieldH + gap;
        kuX = W - m - kuW;
        kdX = kuX - gap - kdW;
        btx = colX - sep - btnW;
        bty = cy - _add.frame.size.height / 2;
        tx = m;
        ty = cy - btnH / 2;
        cX = m;
        cY = kY;
        sx = tw ? m + tw + sep : m;
        sw = (btnW ? btx : colX) - sep - sx;
        sy = cy - sliderH / 2;
    } else {
        const CGFloat blockH = colH + sep + sliderH;
        const CGFloat y0 = MAX(m, floor((H - blockH) / 2));
        bx = m;
        by = y0;
        tx = W - m - tw;
        ty = y0 + (fieldH - btnH) / 2;
        btx = tx - (tw ? gap : 0) - btnW;
        bty = ty;
        kY = y0 + fieldH + gap;
        kdX = m;
        kuX = kdX + kdW + gap;
        cX = W - m - chkW;
        if (_haveKeys && cX < kuX + kuW + sep) cX = kuX + kuW + sep;
        cY = kY;
        sx = m;
        sw = W - 2 * m;
        sy = y0 + colH + sep;
    }
    if (sw < 40) sw = 40;

    _slider.frame = NSMakeRect(sx, sy, sw, sliderH);
    _pct.frame = NSMakeRect(bx, by, pctW, fieldH);
    const CGFloat ly = by + floor((fieldH - _pctUnit.frame.size.height) / 2);
    _pctUnit.frame = NSMakeRect(bx + pctW + gap, ly, uP, _pctUnit.frame.size.height);
    const CGFloat cx = bx + pctW + gap + uP + sep;
    _cents.frame = NSMakeRect(cx, by, centsW, fieldH);
    _centsUnit.frame = NSMakeRect(cx + centsW + gap, ly, uC, _centsUnit.frame.size.height);
    _add.hidden = _engaged;
    if (!_engaged) _add.frameOrigin = NSMakePoint(btx, bty);
    if (_transport) _transport.frameOrigin = NSMakePoint(tx, ty);
    if (_haveKeys) {
        _keyDown.frame = NSMakeRect(kdX, kY, kdW, btnH);
        _keyUp.frame   = NSMakeRect(kuX, kY, kuW, btnH);
    }
    if (_fromTags)
        _fromTags.frameOrigin = NSMakePoint(cX, cY + floor((btnH - _fromTags.frame.size.height) / 2));
}

// -- value --------------------------------------------------------------------

- (float)percent { return _value; }

- (void)setValue:(double)v push:(BOOL)push {
    const float nv = (float)clampValue(v);
    if (nv == _value) return;
    _value = nv;
    _slider.doubleValue = nv;
    [self refreshFields:NO];
    if (push) { _dirty = YES; [self schedulePush]; }
}

- (void)takePercent:(float)percent {
    // A drag in progress wins over what the chain says; so does a field
    // being typed in, which refreshFields: leaves alone.
    if ([NSEvent pressedMouseButtons] & 1) {
        NSEvent * e = [NSApp currentEvent];
        if (e.window == self.window && e.type == NSEventTypeLeftMouseDragged) return;
    }
    const float nv = (float)clampValue(percent);
    if (nv == _value) return;
    _value = nv;
    _slider.doubleValue = nv;
    [self refreshFields:NO];
}

- (void)refreshFields:(BOOL)force {
    if (force || _pct.currentEditor == nil) {
        NSString * s = formatPercent(_value);
        if (![_pct.stringValue isEqualToString:s]) _pct.stringValue = s;
    }
    if (force || _cents.currentEditor == nil) {
        NSString * s = formatCents(_value);
        if (![_cents.stringValue isEqualToString:s]) _cents.stringValue = s;
    }
}

// -- engaged --------------------------------------------------------------------

- (void)applyEngaged {
    const CGFloat a = _engaged ? 1.0 : 0.5;
    _slider.alphaValue = a;
    _pct.alphaValue = a;
    _cents.alphaValue = a;
}

- (void)refreshEngaged {
    const BOOL now = [_host retuneEngaged];
    if (now == _engaged) return;
    _engaged = now;
    [self applyEngaged];
    [self arrange];
    [self refreshTransport];
}

- (void)engage:(id)sender {
    [self flushPush];
    [_host retuneEngage];
    [self refreshEngaged];
}

// -- pushing to the host ----------------------------------------------------------

- (void)schedulePush {
    const NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
    const NSTimeInterval since = now - _lastPush;
    if (since >= kPushInterval) {
        [self flushPush];
    } else if (!_pending) {
        _pending = YES;
        [self performSelector:@selector(pushTimer) withObject:nil afterDelay:kPushInterval - since];
    }
}

- (void)pushTimer {
    _pending = NO;
    [self flushPush];
}

- (void)flushPush {
    if (_pending) {
        [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(pushTimer) object:nil];
        _pending = NO;
    }
    if (!_dirty) return;
    _dirty = NO;
    _lastPush = [NSDate timeIntervalSinceReferenceDate];
    [_host retuneChanged:_value];
}

- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    if (self.window == nil) [self flushPush];
}

// -- slider -----------------------------------------------------------------------

- (void)sliderMoved:(id)sender {
    double v = _slider.doubleValue;
    // Near 0 it snaps, so 0 can be found by hand; shift holds that off.
    if (!shiftHeld() && fabs(v) < 0.15) v = 0.0;
    v = floor(v * 100.0 + 0.5) / 100.0;
    [self setValue:v push:YES];
    _slider.doubleValue = _value;
}

- (void)scrollWheel:(NSEvent *)event {
    const CGFloat d = event.hasPreciseScrollingDeltas ? event.scrollingDeltaY / 10.0
                                                      : event.scrollingDeltaY;
    if (fabs(d) < 0.5) return;
    const bool opt = ([NSEvent modifierFlags] & NSEventModifierFlagOption) != 0;
    [self setValue:stepped(_value, d > 0 ? +1 : -1, opt, shiftHeld()) push:YES];
}

// -- fields -----------------------------------------------------------------------

- (void)commitField:(NSTextField *)f text:(NSString *)text {
    double v = 0.0;
    if (retune::parseValue(text.UTF8String, f == _cents, v)) {
        [self setValue:v push:YES];
        [self flushPush];
    }
    // Shows the setting as it now stands: clamped, rounded, or put back if
    // what was typed was not a number.
    [self refreshFields:YES];
}

- (void)fieldCommitted:(NSTextField *)sender {
    [self commitField:sender text:sender.stringValue];
}

- (BOOL)control:(NSControl *)control textView:(NSTextView *)textView doCommandBySelector:(SEL)sel {
    NSTextField * f = (NSTextField *)control;
    if (sel == @selector(cancelOperation:)) {
        [self refreshFields:YES];
        [textView selectAll:nil];
        return YES;
    }
    if (sel == @selector(moveUp:) || sel == @selector(moveDown:)) {
        [self commitField:f text:textView.string];
        const int dir = (sel == @selector(moveUp:)) ? +1 : -1;
        [self setValue:stepped(_value, dir, f == _cents, shiftHeld()) push:YES];
        [self refreshFields:YES];
        [textView selectAll:nil];
        return YES;
    }
    return NO;
}

// -- menu -------------------------------------------------------------------------

- (NSMenu *)menuForEvent:(NSEvent *)event {
    NSMenu * menu = [[NSMenu alloc] initWithTitle:@"Retune"];
    [menu addItemWithTitle:@"Reset to 0 %" action:@selector(menuReset:) keyEquivalent:@""].target = self;
    [menu addItemWithTitle:@"Up a semitone (+100 cents)" action:@selector(menuSemiUp:) keyEquivalent:@""].target = self;
    [menu addItemWithTitle:@"Down a semitone (-100 cents)" action:@selector(menuSemiDown:) keyEquivalent:@""].target = self;
    if (!_engaged) {
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItemWithTitle:@"Add to DSP chain" action:@selector(engage:) keyEquivalent:@""].target = self;
    } else if ([_host retuneCanRemove]) {
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItemWithTitle:@"Remove from DSP chain" action:@selector(menuRemove:) keyEquivalent:@""].target = self;
    }
    if (_transport) {
        static const float stopTimes[]  = { 1.0f, 2.0f, 3.0f, 4.0f, 6.0f, 8.0f };
        static const float startTimes[] = { 0.25f, 0.5f, 0.7f, 1.0f, 2.0f, 4.0f };
        const float curStop = [_host retuneStopSeconds], curStart = [_host retuneStartSeconds];
        NSMenu * stopMenu = [[NSMenu alloc] initWithTitle:@"Stop time"];
        NSMenu * startMenu = [[NSMenu alloc] initWithTitle:@"Start time"];
        for (float t : stopTimes) {
            NSMenuItem * it = [stopMenu addItemWithTitle:[NSString stringWithFormat:@"%g s", t]
                                                  action:@selector(menuStopTime:) keyEquivalent:@""];
            it.target = self;
            it.representedObject = @(t);
            it.state = fabsf(curStop - t) < 1e-3f ? NSControlStateValueOn : NSControlStateValueOff;
        }
        for (float t : startTimes) {
            NSMenuItem * it = [startMenu addItemWithTitle:[NSString stringWithFormat:@"%g s", t]
                                                   action:@selector(menuStartTime:) keyEquivalent:@""];
            it.target = self;
            it.representedObject = @(t);
            it.state = fabsf(curStart - t) < 1e-3f ? NSControlStateValueOn : NSControlStateValueOff;
        }
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItemWithTitle:@"Stop time" action:NULL keyEquivalent:@""].submenu = stopMenu;
        [menu addItemWithTitle:@"Start time" action:NULL keyEquivalent:@""].submenu = startMenu;
    }
    return menu;
}

- (void)menuStopTime:(NSMenuItem *)item {
    [self flushPush];
    [_host retuneSetStopSeconds:[item.representedObject floatValue]
                   startSeconds:[_host retuneStartSeconds]];
}

- (void)menuStartTime:(NSMenuItem *)item {
    [self flushPush];
    [_host retuneSetStopSeconds:[_host retuneStopSeconds]
                   startSeconds:[item.representedObject floatValue]];
}

- (void)menuReset:(id)sender { [self setValue:0.0 push:YES]; [self flushPush]; [self refreshFields:YES]; }

- (void)semitone:(double)dir {
    const double c = retune::centsOfPercent(_value) + 100.0 * dir;
    [self setValue:retune::percentOfCents(c) push:YES];
    [self flushPush];
    [self refreshFields:YES];
}
- (void)menuSemiUp:(id)sender   { [self semitone:+1]; }
- (void)menuSemiDown:(id)sender { [self semitone:-1]; }

- (void)menuRemove:(id)sender {
    [self flushPush];
    [_host retuneRemove];
    [self refreshEngaged];
}

@end

static void retune_transport_changed(void * ctx) {
    [(__bridge FooDspRetuneView *)ctx refreshTransport];
}

// ---------------------------------------------------------------------------
// The configuration view
// ---------------------------------------------------------------------------

@interface FooDspRetuneConfigController : NSViewController <FooDspRetuneHost>
- (instancetype)initWithCallback:(dsp_preset_edit_callback_v2::ptr)callback;
@end

@implementation FooDspRetuneConfigController {
    dsp_preset_edit_callback_v2::ptr _callback;
    Params                           _params;
    FooDspRetuneView *               _control;
}

- (instancetype)initWithCallback:(dsp_preset_edit_callback_v2::ptr)callback {
    if ((self = [super initWithNibName:nil bundle:nil])) {
        _callback = callback;
        dsp_preset_impl preset;
        _callback->get_preset(preset);
        _params = retune_preset::parse(preset);
    }
    return self;
}

- (void)loadView {
    const CGFloat w = 460, h = 80, margin = 12;
    NSView * root = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
    _control = [[FooDspRetuneView alloc] initWithFrame:NSInsetRect(root.bounds, margin, margin)
                                               percent:_params.percent
                                                  host:self];
    _control.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [root addSubview:_control];
    self.view = root;
    self.preferredContentSize = root.frame.size;
}

- (void)viewWillDisappear {
    // A value still being typed counts.
    [self.view.window makeFirstResponder:nil];
    [_control flushPush];
    [super viewWillDisappear];
}

- (void)retuneChanged:(float)percent {
    _params.percent = percent;   // the stop and start times ride along unchanged
    [self push];
}

- (void)push {
    dsp_preset_impl preset;
    retune_preset::make(_params, preset);
    _callback->set_preset(preset);
}

- (BOOL)retuneEngaged    { return YES; }
- (void)retuneEngage     {}
- (BOOL)retuneCanRemove  { return NO; }
- (void)retuneRemove     {}
- (BOOL)retuneHasTransport { return NO; }
- (float)retuneStopSeconds  { return _params.stopSeconds; }
- (float)retuneStartSeconds { return _params.startSeconds; }
- (void)retuneSetStopSeconds:(float)stopSeconds startSeconds:(float)startSeconds {}

//! Here the checkbox is only the setting: the speed stays where it is, and
//! the next track starts at its tag's.
- (BOOL)retuneOffersTags { return YES; }
- (BOOL)retuneFromTags   { return _params.fromTags; }
- (void)retuneSetFromTags:(BOOL)on {
    _params.fromTags = on;
    [self push];
}

@end

service_ptr retune_config_view(dsp_preset_edit_callback_v2::ptr callback) {
    FooDspRetuneConfigController * controller =
        [[FooDspRetuneConfigController alloc] initWithCallback:callback];
    return fb2k::wrapNSObject(controller);
}

// ---------------------------------------------------------------------------
// The layout element
// ---------------------------------------------------------------------------

@class FooDspRetuneElementController;

namespace {

//! The Windows element's identity: one element, two platforms.
GUID element_guid() {
    // {E3CF6372-2587-41D4-B82D-0B14DFBFF046}
    static const GUID g =
        { 0xe3cf6372, 0x2587, 0x41d4, { 0xb8, 0x2d, 0x0b, 0x14, 0xdf, 0xbf, 0xf0, 0x46 } };
    return g;
}

NSHashTable<FooDspRetuneElementController *> * live_elements() {
    static NSHashTable * table = [NSHashTable weakObjectsHashTable];
    return table;
}

//! The track playing now (or paused), if any.
metadb_handle_ptr now_playing() {
    metadb_handle_ptr track;
    if (!playback_control::get()->get_now_playing(track)) track.release();
    return track;
}

} // anonymous namespace

@interface FooDspRetuneElementController : NSViewController <FooDspRetuneHost>
- (void)chainChanged:(const Params &)params engaged:(bool)engaged;
- (void)trackChanged:(const metadb_handle_ptr &)track;
@end

@implementation FooDspRetuneElementController {
    FooDspRetuneView * _control;
    Params             _params;
    bool               _engaged;
}

- (instancetype)init {
    if ((self = [super initWithNibName:nil bundle:nil])) {
        _params = Params::defaults();
        _engaged = retune_preset::core_read(_params);
    }
    return self;
}

- (void)loadView {
    _control = [[FooDspRetuneView alloc] initWithFrame:NSMakeRect(0, 0, 420, 64)
                                               percent:_params.percent
                                                  host:self];
    self.view = _control;
    [live_elements() addObject:self];
    [self trackChanged:now_playing()];
}

//! A new track playing, its tags edited, or playback stopped (null).
- (void)trackChanged:(const metadb_handle_ptr &)track {
    retune::KeyStep down, up;
    const bool have = retune_preset::keySteps(track, down, up);
    [_control setKeySteps:have down:down up:up];
}

- (BOOL)retuneOffersTags { return YES; }
- (BOOL)retuneFromTags   { return _params.fromTags; }

//! On: the playing track goes to its tag's speed now, as a new one would.
//! Off: the speed stays where it is, and the next track starts at 0 %.
- (void)retuneSetFromTags:(BOOL)on {
    _params.percent = [_control percent];
    _params.fromTags = on;
    if (on) _params.percent = retune_preset::startPercent(now_playing(), true);
    _params.sanitize();
    [_control takePercent:_params.percent];
    retune_preset::core_write(_params, false);
}

- (void)dealloc {
    [live_elements() removeObject:self];
}

- (void)retuneChanged:(float)percent {
    _params.percent = percent;
    _params.sanitize();
    // Not inserted: a move on a Retune that is out of the chain is kept for
    // when the button puts it back.
    retune_preset::core_write(_params, false);
}

- (BOOL)retuneEngaged { return _engaged; }

- (void)retuneEngage {
    _params.percent = [_control percent];
    retune_preset::core_write(_params, true);
    _engaged = true;
}

- (BOOL)retuneCanRemove { return YES; }

- (void)retuneRemove {
    retune_preset::core_remove();
    _engaged = false;
}

- (BOOL)retuneHasTransport { return YES; }
- (float)retuneStopSeconds  { return _params.stopSeconds; }
- (float)retuneStartSeconds { return _params.startSeconds; }

//! Into the chain like any other move, and kept for later when Retune is not
//! in it.
- (void)retuneSetStopSeconds:(float)stopSeconds startSeconds:(float)startSeconds {
    _params.percent = [_control percent];
    _params.stopSeconds = stopSeconds;
    _params.startSeconds = startSeconds;
    _params.sanitize();
    retune_preset::core_write(_params, false);
}

- (void)chainChanged:(const Params &)params engaged:(bool)engaged {
    _engaged = engaged;
    if (engaged) {
        _params = params;
        [_control takePercent:params.percent];
    }
    [_control refreshEngaged];
    [_control refreshFromTags];
}

@end

namespace {

class retune_element_mac : public ui_element_mac {
public:
    service_ptr instantiate(service_ptr arg) override {
        FooDspRetuneElementController * controller = [[FooDspRetuneElementController alloc] init];
        return fb2k::wrapNSObject(controller);
    }

    bool match_name(const char * name) override {
        if (name == NULL) return false;
        static const char * const names[] = {
            "retune", "Retune", "foo_dsp_retune", "varispeed", "speed"
        };
        for (const char * n : names) {
            if (pfc::stricmp_ascii(name, n) == 0) return true;
        }
        return false;
    }

    fb2k::stringRef get_name() override { return fb2k::makeString("Retune"); }

    GUID get_guid() override { return element_guid(); }
};

FB2K_SERVICE_FACTORY(retune_element_mac);

class retune_chain_watch_mac : public dsp_config_callback {
public:
    void on_core_settings_change(const dsp_chain_config & chain) override {
        NSHashTable * table = live_elements();
        if (table.count == 0) return;
        Params p = Params::defaults();
        bool engaged = false;
        for (t_size i = 0; i < chain.get_count(); ++i) {
            if (chain.get_item(i).get_owner() == retune_preset::guid()) {
                p = retune_preset::parse(chain.get_item(i));
                engaged = true;
                break;
            }
        }
        for (FooDspRetuneElementController * c in table.allObjects) {
            [c chainChanged:p engaged:engaged];
        }
    }
};

FB2K_SERVICE_FACTORY(retune_chain_watch_mac);

//! The Windows element's retune_key_watch (ui_element.cpp): each new track
//! starts at its own speed, and the key buttons follow the playing track.
class retune_key_watch_mac : public play_callback_static {
public:
    unsigned get_flags() override {
        return flag_on_playback_starting | flag_on_playback_new_track | flag_on_playback_stop
             | flag_on_playback_edited;
    }

    //! Playback started anew: its first track is a new one, even the last
    //! track played again.
    void on_playback_starting(play_control::t_track_command, bool) override {
        retune_preset::setLastTrack(metadb_handle_ptr());
    }

    void on_playback_new_track(metadb_handle_ptr track) override {
        retune_preset::setLastTrack(track);
        retune_preset::applyStartSpeed(track);
        tell(track);
    }
    void on_playback_edited(metadb_handle_ptr track) override { tell(track); }
    void on_playback_stop(play_control::t_stop_reason reason) override {
        if (reason != play_control::stop_reason_starting_another) tell(metadb_handle_ptr());
    }

    void on_playback_seek(double) override {}
    void on_playback_pause(bool) override {}
    void on_playback_dynamic_info(const file_info &) override {}
    void on_playback_dynamic_info_track(const file_info &) override {}
    void on_playback_time(double) override {}
    void on_volume_change(float) override {}

private:
    static void tell(const metadb_handle_ptr & track) {
        for (FooDspRetuneElementController * c in live_elements().allObjects) {
            [c trackChanged:track];
        }
    }
};

FB2K_SERVICE_FACTORY(retune_key_watch_mac);

} // anonymous namespace

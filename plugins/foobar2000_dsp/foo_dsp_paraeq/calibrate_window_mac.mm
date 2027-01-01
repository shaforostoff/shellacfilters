/* ========================================
 *  foo_dsp_paraeq - room calibration window, macOS
 *
 *  See calibrate_window_mac.h, and calibrate_dialog.cpp, which this follows
 *  step for step: for as long as the window is open the equaliser's output
 *  tap is open and a worker thread keeps the last 20 to 30 s of it
 *  (foobar2000's buffer plus 8 s, see historyFor()); Start opens the chosen
 *  microphone on the same thread, and every two seconds of microphone signal
 *  is looked for in that history and, when found, added to the measurement.
 *
 *  The window polls the worker five times a second for a snapshot rather than
 *  being posted to, so the worker never waits on the UI and closing the
 *  window never races a message in flight.
 *
 *  What macOS adds is permission. foobar2000 declares the microphone in its
 *  Info.plist, so it may ask; until the user has said yes, a device delivers
 *  silence rather than an error, which would read as a microphone that hears
 *  nothing. So Start asks first and says plainly when the answer was no. A
 *  phone on the network (womic_capture.h) is not a microphone to macOS and
 *  needs no such permission.
 * ======================================== */

#include "stdafx.h"

#import <AVFoundation/AVFoundation.h>
#import <Cocoa/Cocoa.h>

#include "calibrate_window_mac.h"
#include "coreaudio_capture.h"
#include "paraeq_calibrate.h"
#include "paraeq_core.h"
#include "womic_capture.h"
#include "womic_decoder.h"

#include <math.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using paraeq_calib::Peak;
using paraeq_calib::Result;

namespace {

//! The microphone last used, so that it is preselected next time. A phone
//! found on the network is kPhoneId and its address, and is looked for again
//! when the window opens. The Windows build's GUID: the setting means the
//! same, and each platform keeps its own configuration.
const GUID guid_cfg_device = { 0x7c3e9a51, 0x2d84, 0x4f6b, { 0x9b, 0x1e, 0x5a, 0x0c, 0x8d, 0x47, 0xe2, 0xf3 } };
cfg_string cfg_device(guid_cfg_device, "");

const std::string kPhoneId = "womic:";

bool is_phone(const std::string & id) { return id.compare(0, kPhoneId.size(), kPhoneId) == 0; }

std::string phone_address(const std::string & id) { return id.substr(kPhoneId.size()); }

//! The chosen microphone: a device of this computer, or a phone.
class Mic {
public:
    bool open(const std::string & id, const std::atomic<bool> & cancel, std::string & error)
    {
        close();
        if (!is_phone(id)) return m_device.open(id, error);
        std::wstring why;
        womic_capture::Capture::Decode decode = womic_decoder(why);
        if (decode && m_phone.open(phone_address(id), std::move(decode), cancel, why)) return true;
        error = pfc::stringcvt::string_utf8_from_wide(why.c_str()).get_ptr();
        return false;
    }
    void close() { m_device.close(); m_phone.close(); }
    bool isOpen() const { return m_device.isOpen() || m_phone.isOpen(); }
    double rate() const { return m_phone.isOpen() ? m_phone.rate() : m_device.rate(); }
    unsigned channels() const { return m_phone.isOpen() ? m_phone.channels() : m_device.channels(); }
    bool read(std::vector<float> & out, std::string & error)
    {
        if (m_phone.isOpen()) {
            std::wstring why;
            if (m_phone.read(out, why)) return true;
            error = pfc::stringcvt::string_utf8_from_wide(why.c_str()).get_ptr();
            return false;
        }
        if (m_device.read(out)) return true;
        error = "The microphone stopped delivering audio (unplugged?).";
        return false;
    }

private:
    coreaudio_capture::Capture m_device;
    womic_capture::Capture     m_phone;
};

//! The delay is taken to be at least foobar2000's buffer less this, which
//! leaves room for a buffer that is not quite full and loses at most a block
//! or two after a seek, while it refills.
const double kSeekMarginSec = 1.0;

class Worker {
public:
    struct Snapshot {
        Result      result;
        double      historySec = 0.0;
        unsigned    outRate = 0;
        bool        capturing = false;
        double      micRate = 0.0;
        unsigned    micChannels = 0;
        std::string error;
        unsigned    serial = 0;     //!< bumps when the result changes
    };

    //! `bufferSec` is foobar2000's output buffer, which sets how much output
    //! is kept to search.
    explicit Worker(double bufferSec)
        : m_historySec(paraeq_calib::historyFor(bufferSec)),
          m_minLagSec(bufferSec - kSeekMarginSec)
    {
        paraeq_calib::tap::open();
        m_thread = std::thread([this] { run(); });
    }

    ~Worker()
    {
        {
            std::lock_guard<std::mutex> lock(m_lock);
            m_quit = true;
            m_cancel = true;
        }
        m_wake.notify_all();
        m_thread.join();
        paraeq_calib::tap::close();
    }

    void start(const std::string & id)
    {
        std::lock_guard<std::mutex> lock(m_lock);
        m_deviceId = id;
        m_want = true;
        m_cancel = false;
        ++m_request;
        m_snap.error.clear();
        m_wake.notify_all();
    }

    void stop()
    {
        std::lock_guard<std::mutex> lock(m_lock);
        m_want = false;
        m_cancel = true;
        ++m_request;
        m_wake.notify_all();
    }

    //! An error from the UI side - a refused permission - shown as the
    //! worker's own would be.
    void fail(const std::string & error)
    {
        std::lock_guard<std::mutex> lock(m_lock);
        m_snap.error = error;
    }

    void snapshot(Snapshot & out)
    {
        std::lock_guard<std::mutex> lock(m_lock);
        out = m_snap;
    }

private:
    void run()
    {
        // Created here rather than as a member: it holds several megabytes of
        // transform buffers, and only this thread touches it.
        std::unique_ptr<paraeq_calib::Analyzer> an(new paraeq_calib::Analyzer(m_historySec));
        an->setMinLag(m_minLagSec);
        Mic cap;
        std::vector<paraeq_calib::tap::Segment> segs;
        std::vector<float> mic;
        unsigned seen = 0;
        unsigned outRate = 0;

        for (;;) {
            bool want;
            unsigned request;
            std::string id;
            {
                std::unique_lock<std::mutex> lock(m_lock);
                m_wake.wait_for(lock, std::chrono::milliseconds(20),
                                [this, seen] { return m_quit || m_request != seen; });
                if (m_quit) break;
                want = m_want;
                request = m_request;
                id = m_deviceId;
            }

            std::string error;
            bool changed = false;
            if (request != seen) {
                seen = request;
                cap.close();
                if (want) {
                    an->resetMeasurement();
                    changed = true;
                    if (!cap.open(id, m_cancel, error)) cap.close();
                }
            }

            segs.clear();
            paraeq_calib::tap::drain(segs);
            for (size_t i = 0; i < segs.size(); ++i) {
                an->feedOutput(segs[i].samples.data(), segs[i].samples.size(), segs[i].rate);
                outRate = segs[i].rate;
            }

            if (cap.isOpen()) {
                mic.clear();
                if (!cap.read(mic, error)) {
                    cap.close();
                } else if (!mic.empty() && an->feedMic(mic.data(), mic.size(), cap.rate())) {
                    changed = true;
                }
            }

            std::lock_guard<std::mutex> lock(m_lock);
            if (changed) {
                m_snap.result = an->result();
                ++m_snap.serial;
            }
            m_snap.historySec  = an->historySec();
            m_snap.outRate     = outRate;
            m_snap.capturing   = cap.isOpen();
            m_snap.micRate     = cap.rate();
            m_snap.micChannels = cap.channels();
            // A start or stop since is newer than what went wrong before it.
            if (!error.empty() && m_request == seen) { m_snap.error = error; m_want = false; }
        }

        cap.close();
        an.reset();
    }

    const double            m_historySec;
    const double            m_minLagSec;
    std::thread             m_thread;
    std::mutex              m_lock;
    std::condition_variable m_wake;
    std::atomic<bool> m_cancel{false};      //!< cuts short a phone being connected
    bool        m_quit = false;
    bool        m_want = false;
    unsigned    m_request = 0;
    std::string m_deviceId;
    Snapshot    m_snap;
};

//! foobar2000's configured output buffer, in seconds; 0 if it cannot say.
//! That is the most the DSP chain runs ahead of what is heard, not how far
//! ahead it is now - after a seek or at the start of playback it is less -
//! so it sizes the history and is shown, and the search still covers all of it.
double output_buffer_sec()
{
    try {
        const double b = output_manager::get()->getCoreConfig().m_buffer_length;
        return (b > 0.0 && b < 60.0) ? b : 0.0;
    } catch (...) {
        return 0.0;
    }
}

NSString * hz(double f)
{
    return f >= 1000.0 ? [NSString stringWithFormat:@"%.2f kHz", f / 1000.0]
                       : [NSString stringWithFormat:@"%.0f Hz", f];
}

NSString * ns(const std::string & s)
{
    NSString * r = [NSString stringWithUTF8String:s.c_str()];
    return r ? r : @"";
}

const double kPlotLoHz = paraeq_calib::kGridLoHz;
const double kPlotHiHz = paraeq_calib::kGridHiHz;
const double kPlotDb = 15.0;

const CGFloat kW = 660.0, kH = 596.0, kM = 16.0, kRow = 28.0, kGap = 8.0;
const CGFloat kStatusH = 76.0, kResultH = 52.0;

} // anonymous namespace

// ---------------------------------------------------------------------------
// The plot
// ---------------------------------------------------------------------------

@interface FooDspParaEQCalibratePlot : NSView
@property (nonatomic) const Result * result;    //!< owned by the window
@property (nonatomic) int selected;             //!< option, or -1
@end

@implementation FooDspParaEQCalibratePlot

- (BOOL)isFlipped { return YES; }

- (void)drawRect:(NSRect)dirty {
    const NSRect full = self.bounds;
    NSColor * bg = [NSColor textBackgroundColor];
    NSColor * fg = [NSColor textColor];
    NSColor * grid = [fg colorWithAlphaComponent:0.25];
    [bg setFill];
    NSRectFill(full);

    NSFont * font = [NSFont systemFontOfSize:[NSFont smallSystemFontSize]];
    NSDictionary * text = @{ NSFontAttributeName: font, NSForegroundColorAttributeName: fg };
    const CGFloat lineH = ceil(font.ascender - font.descender + font.leading);
    const CGFloat padL = 34.0, padB = lineH + 3.0, padT = 4.0, padR = 6.0;
    const NSRect pr = NSMakeRect(padL, padT, full.size.width - padL - padR, full.size.height - padT - padB);
    if (pr.size.width <= 10.0 || pr.size.height <= 10.0) return;

    auto xOf = [&](double f) {
        return NSMinX(pr) + pr.size.width * log(f / kPlotLoHz) / log(kPlotHiHz / kPlotLoHz);
    };
    auto yOf = [&](double db) {
        db = std::max(-kPlotDb, std::min(kPlotDb, db));
        return NSMinY(pr) + pr.size.height * (kPlotDb - db) / (2.0 * kPlotDb);
    };
    auto line = [&](CGFloat x0, CGFloat y0, CGFloat x1, CGFloat y1) {
        NSBezierPath * p = [NSBezierPath bezierPath];
        [p moveToPoint:NSMakePoint(x0, y0)];
        [p lineToPoint:NSMakePoint(x1, y1)];
        [p setLineWidth:1.0];
        [p stroke];
    };

    // The band's range, shaded.
    [[[NSColor systemBlueColor] colorWithAlphaComponent:0.10] setFill];
    NSRectFillUsingOperation(NSMakeRect(xOf(paraeq_calib::kSearchLoHz), NSMinY(pr),
                                        xOf(paraeq_calib::kSearchHiHz) - xOf(paraeq_calib::kSearchLoHz),
                                        pr.size.height), NSCompositingOperationSourceOver);

    [grid setStroke];
    const double ticks[] = { 100, 200, 300, 500, 1000, 2000, 3000 };
    for (double f : ticks) {
        const CGFloat x = floor(xOf(f)) + 0.5;
        line(x, NSMinY(pr), x, NSMaxY(pr));
        NSString * label = f >= 1000.0 ? [NSString stringWithFormat:@"%.0fk", f / 1000.0]
                                       : [NSString stringWithFormat:@"%.0f", f];
        const NSSize sz = [label sizeWithAttributes:text];
        [label drawAtPoint:NSMakePoint(x - sz.width / 2.0, NSMaxY(pr) + 1.0) withAttributes:text];
    }
    for (int db = -10; db <= 10; db += 5) {
        const CGFloat y = floor(yOf(db)) + 0.5;
        line(NSMinX(pr), y, NSMaxX(pr), y);
        NSString * label = [NSString stringWithFormat:db > 0 ? @"+%d" : @"%d", db];
        const NSSize sz = [label sizeWithAttributes:text];
        [label drawAtPoint:NSMakePoint(NSMinX(pr) - 3.0 - sz.width, y - sz.height / 2.0) withAttributes:text];
    }

    const Result * r = self.result;
    const size_t n = r ? r->frequency.size() : 0;
    if (n > 1) {
        [NSGraphicsContext saveGraphicsState];
        NSRectClip(pr);
        auto curve = [&](NSColor * c, CGFloat width, const double * extra, const std::vector<double> & v) {
            NSBezierPath * p = [NSBezierPath bezierPath];
            for (size_t i = 0; i < n; ++i) {
                const NSPoint pt = NSMakePoint(xOf(r->frequency[i]), yOf(v[i] + (extra ? extra[i] : 0.0)));
                if (i == 0) [p moveToPoint:pt]; else [p lineToPoint:pt];
            }
            [p setLineWidth:width];
            [p setLineJoinStyle:NSLineJoinStyleRound];
            [c setStroke];
            [p stroke];
        };

        curve([NSColor systemGrayColor], 1.0, nullptr, r->trendDb);
        if (r->ready() && self.selected >= 0 && self.selected < r->options) {
            // What the room would sound like with the selected option applied.
            const Peak & sel = r->option[self.selected];
            const double fs = 48000.0;
            const paraeq::Biquad b = paraeq::design(paraeq::kPeaking, sel.frequency, sel.q, sel.gainDb, fs);
            std::vector<double> bell(n);
            for (size_t i = 0; i < n; ++i) bell[i] = paraeq::magnitudeDb(b, r->frequency[i], fs);
            curve([NSColor systemGreenColor], 1.0, bell.data(), r->responseDb);

            // Every option marked, the selected one solid.
            NSColor * red = [NSColor systemRedColor];
            NSDictionary * redText = @{ NSFontAttributeName: font, NSForegroundColorAttributeName: red };
            for (int k = 0; k < r->options; ++k) {
                const CGFloat x = floor(xOf(r->option[k].frequency)) + 0.5;
                NSBezierPath * p = [NSBezierPath bezierPath];
                [p moveToPoint:NSMakePoint(x, NSMinY(pr))];
                [p lineToPoint:NSMakePoint(x, NSMaxY(pr))];
                [p setLineWidth:1.0];
                if (k != self.selected) {
                    const CGFloat dash[] = { 2.0, 2.0 };
                    [p setLineDash:dash count:2 phase:0.0];
                }
                [red setStroke];
                [p stroke];
                [[NSString stringWithFormat:@"%d", k + 1]
                    drawAtPoint:NSMakePoint(x + 2.0, NSMaxY(pr) - lineH - 2.0) withAttributes:redText];
            }
        }
        curve([NSColor systemBlueColor], 2.0, nullptr, r->responseDb);
        [NSGraphicsContext restoreGraphicsState];
    } else {
        NSDictionary * dim = @{ NSFontAttributeName: font,
                                NSForegroundColorAttributeName: [NSColor secondaryLabelColor] };
        // A line either side of the grid's 0 dB, which would strike one out.
        NSString * above = @"The room's response appears here";
        NSString * below = @"after a few seconds of matched music.";
        const NSSize a = [above sizeWithAttributes:dim], b = [below sizeWithAttributes:dim];
        [above drawAtPoint:NSMakePoint(NSMidX(pr) - a.width / 2.0, NSMidY(pr) - 3.0 - a.height) withAttributes:dim];
        [below drawAtPoint:NSMakePoint(NSMidX(pr) - b.width / 2.0, NSMidY(pr) + 3.0) withAttributes:dim];
    }

    // Legend.
    {
        NSString * s = @"blue: room   grey: trend   green: with the cut";
        const NSSize sz = [s sizeWithAttributes:text];
        [s drawAtPoint:NSMakePoint(NSMaxX(pr) - 4.0 - sz.width, NSMinY(pr) + 2.0) withAttributes:text];
    }

    [grid setStroke];
    NSBezierPath * frame = [NSBezierPath bezierPathWithRect:NSInsetRect(pr, 0.5, 0.5)];
    [frame setLineWidth:1.0];
    [frame stroke];
}

@end

// ---------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------

@implementation FooDspParaEQCalibrateWindow {
    __weak id<FooDspParaEQCalibrateHost> _host;
    std::unique_ptr<Worker> _worker;
    std::vector<coreaudio_capture::Device> _devices;    //!< what the microphone list holds
    womic_capture::Search _search;
    BOOL     _pickPhone;            //!< select the phone the search finds
    Worker::Snapshot _snap;
    unsigned _drawnSerial;
    double   _bufferSec;
    BOOL     _running;
    BOOL     _asking;               //!< waiting on the permission prompt
    std::vector<std::string> _choices;   //!< what the options list holds
    NSTimer * _timer;

    NSPopUpButton * _device;
    NSButton *      _start;
    NSTextField *   _address;
    NSTextField *   _findStatus;
    NSButton *      _find;
    NSTextField *   _status;
    FooDspParaEQCalibratePlot * _plot;
    NSTextField *   _resultText;
    NSPopUpButton * _choice;
    NSButton *      _apply;
}

- (instancetype)initWithHost:(id<FooDspParaEQCalibrateHost>)host {
    NSWindow * w = [[NSWindow alloc]
        initWithContentRect:NSMakeRect(0, 0, kW, kH)
                  styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
                    backing:NSBackingStoreBuffered
                      defer:YES];
    if ((self = [super initWithWindow:w])) {
        _host = host;
        _drawnSerial = ~0u;
        w.title = @"Calibrate Reverb cut to the room";
        w.releasedWhenClosed = NO;
        w.contentMinSize = NSMakeSize(600.0, 456.0);
        w.delegate = self;
        [self buildContent];
    }
    return self;
}

- (NSTextField *)wrappingLabel {
    NSTextField * t = [NSTextField wrappingLabelWithString:@""];
    t.selectable = YES;
    return t;
}

- (void)buildContent {
    NSView * root = self.window.contentView;

    // Top row: the microphone and Start.
    const CGFloat top = kH - kM - kRow;
    NSTextField * label = [NSTextField labelWithString:@"Microphone:"];
    [label sizeToFit];
    label.frame = NSMakeRect(kM, top + (kRow - label.frame.size.height) / 2.0, label.frame.size.width, label.frame.size.height);
    label.autoresizingMask = NSViewMinYMargin;
    [root addSubview:label];

    _start = [NSButton buttonWithTitle:@"Start" target:self action:@selector(startStop:)];
    _start.frame = NSMakeRect(kW - kM - 90.0, top, 90.0, kRow);
    _start.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
    [root addSubview:_start];

    const CGFloat dx = NSMaxX(label.frame) + kGap;
    _device = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(dx, top, NSMinX(_start.frame) - kGap - dx, kRow)
                                         pullsDown:NO];
    _device.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
    // A choice made during the search is not overruled by it.
    _device.target = self;
    _device.action = @selector(deviceChanged:);
    [root addSubview:_device];

    // A phone running the WO Mic app. The address is only for a network the
    // search does not reach, so its box shows when a search does not find
    // the phone at once.
    const CGFloat phoneTop = top - kGap - kRow;
    NSTextField * phone = [NSTextField labelWithString:@"WO Mic (Smartphone):"];
    [phone sizeToFit];
    phone.frame = NSMakeRect(kM, phoneTop + (kRow - phone.frame.size.height) / 2.0, phone.frame.size.width, phone.frame.size.height);
    phone.autoresizingMask = NSViewMinYMargin;
    [root addSubview:phone];

    _find = [NSButton buttonWithTitle:@"Find phone" target:self action:@selector(findPhone:)];
    _find.frame = NSMakeRect(kW - kM - 110.0, phoneTop, 110.0, kRow);
    _find.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
    [root addSubview:_find];

    _address = [NSTextField textFieldWithString:@""];
    [_address sizeToFit];
    _address.frame = NSMakeRect(NSMaxX(phone.frame) + kGap, phoneTop + (kRow - _address.frame.size.height) / 2.0,
                                120.0, _address.frame.size.height);
    _address.autoresizingMask = NSViewMinYMargin;
    // Return is Find phone; leaving the box is not.
    _address.target = self;
    _address.action = @selector(findPhone:);
    _address.cell.sendsActionOnEndEditing = NO;
    _address.hidden = YES;
    [root addSubview:_address];

    _findStatus = [NSTextField wrappingLabelWithString:@""];
    _findStatus.selectable = NO;
    _findStatus.font = [NSFont systemFontOfSize:[NSFont smallSystemFontSize]];
    _findStatus.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
    [root addSubview:_findStatus];

    // Status, under it.
    _status = [self wrappingLabel];
    _status.frame = NSMakeRect(kM, phoneTop - kGap - kStatusH, kW - 2 * kM, kStatusH);
    _status.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
    [root addSubview:_status];

    // Bottom row: the options, Apply and Close.
    NSButton * close = [NSButton buttonWithTitle:@"Close" target:self action:@selector(closeWindow:)];
    close.frame = NSMakeRect(kW - kM - 90.0, kM, 90.0, kRow);
    close.autoresizingMask = NSViewMinXMargin | NSViewMaxYMargin;
    close.keyEquivalent = @"\033";
    [root addSubview:close];

    _apply = [NSButton buttonWithTitle:@"Apply to Reverb cut" target:self action:@selector(apply:)];
    _apply.frame = NSMakeRect(NSMinX(close.frame) - kGap - 170.0, kM, 170.0, kRow);
    _apply.autoresizingMask = NSViewMinXMargin | NSViewMaxYMargin;
    [root addSubview:_apply];

    _choice = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(kM, kM, NSMinX(_apply.frame) - kGap - kM, kRow)
                                         pullsDown:NO];
    _choice.autoresizingMask = NSViewWidthSizable | NSViewMaxYMargin;
    _choice.target = self;
    _choice.action = @selector(choiceChanged:);
    [root addSubview:_choice];

    // The result above it, and the plot taking what is left.
    _resultText = [self wrappingLabel];
    _resultText.frame = NSMakeRect(kM, kM + kRow + kGap, kW - 2 * kM, kResultH);
    _resultText.autoresizingMask = NSViewWidthSizable | NSViewMaxYMargin;
    [root addSubview:_resultText];

    const CGFloat plotBottom = NSMaxY(_resultText.frame) + kGap;
    const CGFloat plotTop = NSMinY(_status.frame) - kGap;
    _plot = [[FooDspParaEQCalibratePlot alloc]
        initWithFrame:NSMakeRect(kM, plotBottom, kW - 2 * kM, plotTop - plotBottom)];
    _plot.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    _plot.result = &_snap.result;
    _plot.selected = -1;
    [root addSubview:_plot];
}

- (void)showOver:(NSWindow *)parent {
    if (!_worker) {
        _bufferSec = output_buffer_sec();
        _worker.reset(new Worker(_bufferSec));
        [self fillDevices];
        [self setRunning:NO];
        _address.hidden = YES;
        [self showFindStatus:@"Start the app, then press Find phone."];
        // Unasked only for somebody who uses a phone.
        const std::string last = cfg_device.get().c_str();
        if (is_phone(last)) [self searchFor:phone_address(last)];
        [self updateText];
        __weak FooDspParaEQCalibrateWindow * weakSelf = self;
        _timer = [NSTimer scheduledTimerWithTimeInterval:0.2 repeats:YES block:^(NSTimer *) {
            [weakSelf tick];
        }];
        if (parent) {
            const NSRect pf = parent.frame;
            NSRect f = self.window.frame;
            f.origin.x = NSMidX(pf) - f.size.width / 2.0;
            f.origin.y = NSMaxY(pf) - f.size.height - 40.0;
            [self.window setFrame:f display:NO];
        } else {
            [self.window center];
        }
    }
    [self.window makeKeyAndOrderFront:nil];
}

- (void)shutdown {
    [_timer invalidate];
    _timer = nil;
    _search.stop();
    _find.enabled = YES;
    _worker.reset();        // joins the thread and closes the tap
    _running = NO;
    if (self.window.visible) [self.window orderOut:nil];
}

- (void)windowWillClose:(NSNotification *)note {
    [self shutdown];
}

- (void)closeWindow:(id)sender {
    [self.window performClose:sender];
}

- (void)fillDevices {
    std::string defaultId;
    coreaudio_capture::listDevices(_devices, defaultId);
    const std::string remembered = cfg_device.get().c_str();
    int sel = -1, def = -1;
    for (size_t i = 0; i < _devices.size(); ++i) {
        if (_devices[i].id == remembered) sel = (int)i;
        if (_devices[i].id == defaultId) def = (int)i;
    }
    if (sel < 0) sel = def;
    [self showDevices:sel];
}

//! Puts _devices in the list, with `sel`, or the first, selected.
- (void)showDevices:(int)sel {
    [_device removeAllItems];
    for (size_t i = 0; i < _devices.size(); ++i) {
        // Titles are not unique keys for a popup; add then retitle.
        [_device addItemWithTitle:[NSString stringWithFormat:@"%zu", i]];
        [[_device lastItem] setTitle:ns(_devices[i].name)];
    }
    if (!_devices.empty()) [_device selectItemAtIndex:sel < 0 ? 0 : sel];
    _start.enabled = !_asking && (_running || !_devices.empty());
    _device.enabled = !_running && !_devices.empty();
}

- (void)deviceChanged:(id)sender {
    _pickPhone = NO;
}

- (void)findPhone:(id)sender {
    if (!_worker || !_find.enabled) return;
    NSString * text = [_address.stringValue
        stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    const std::string address = text.UTF8String;
    if (!address.empty() && !womic_capture::isAddress(address))
        [self showFindStatus:@"Type it like 192.168.1.20."];
    else
        [self searchFor:address];
}

//! Beside the address box, or in its place while that is hidden; one line or
//! two, level with the row.
- (void)showFindStatus:(NSString *)text {
    _findStatus.stringValue = text;
    const NSRect row = _find.frame;
    const CGFloat x = _address.hidden ? NSMinX(_address.frame) : NSMaxX(_address.frame) + kGap;
    const CGFloat w = NSMinX(row) - kGap - x;
    const CGFloat h = std::min(kRow, ceil([_findStatus.cell cellSizeForBounds:NSMakeRect(0, 0, w, 1000.0)].height));
    _findStatus.frame = NSMakeRect(x, NSMidY(row) - h / 2.0, w, h);
}

- (void)searchFor:(const std::string &)address {
    _pickPhone = YES;
    _search.start(address);
    [self showFindStatus:@"Searching the network..."];
    _findStatus.toolTip = nil;
    _find.enabled = NO;
}

//! Puts the phones a search found in the microphone list, in place of those
//! of an earlier one.
- (void)listPhones:(const std::vector<std::string> &)found {
    const NSInteger old = _device.indexOfSelectedItem;
    std::string selected;
    if (old >= 0 && old < (NSInteger)_devices.size()) selected = _devices[(size_t)old].id;

    // The one in use stays: the phone may not answer a second caller.
    _devices.erase(std::remove_if(_devices.begin(), _devices.end(), [&](const coreaudio_capture::Device & d) {
        return is_phone(d.id) && !(self->_running && d.id == selected); }), _devices.end());
    int first = -1;
    for (const std::string & address : found) {
        const coreaudio_capture::Device d = { kPhoneId + address, "WO Mic phone (" + address + ")" };
        if (_running && d.id == selected) continue;
        if (first < 0) first = (int)_devices.size();
        _devices.push_back(d);
    }

    int sel = -1;
    for (size_t i = 0; i < _devices.size(); ++i)
        if (_devices[i].id == selected) sel = (int)i;
    if (_pickPhone && !_running && !_asking && first >= 0) sel = first;
    [self showDevices:sel];

    // It then stays, so that what was typed is not lost.
    if (found.empty()) _address.hidden = NO;
    [self showFindStatus:found.empty() ? @"Not found. Start the app, or type its address." :
                         found.size() == 1 ? @"Found." : @"Found several: see the list."];
    // macOS 15 keeps the local network from an application until the user has
    // agreed, and a refusal looks like a network with nobody on it.
    if (@available(macOS 15.0, *)) {
        if (found.empty()) {
            [self showFindStatus:@"Not found. Start the app, allow Local Network, or type the address."];
            _findStatus.toolTip = @"foobar2000 must be allowed in System Settings, Privacy & Security, Local Network.";
        }
    }
    _find.enabled = YES;
}

- (void)setRunning:(BOOL)on {
    _running = on;
    _start.title = on ? @"Stop" : @"Start";
    _device.enabled = !on && !_devices.empty();
}

- (void)tick {
    if (!_worker) return;
    std::vector<std::string> found;
    if (_search.take(found)) {
        [self listPhones:found];
    } else if (_search.takeSlow()) {
        // It goes on behind the box, for a phone that is asleep; Find phone
        // then starts over, with what was typed.
        _address.hidden = NO;
        [self showFindStatus:@"Not found yet, still looking. Or type its address."];
        _find.enabled = YES;
    }
    _worker->snapshot(_snap);
    if (_running && !_snap.capturing && !_snap.error.empty()) [self setRunning:NO];
    [self updateText];
    if (_snap.serial != _drawnSerial) {
        _drawnSerial = _snap.serial;
        _plot.needsDisplay = YES;
    }
}

- (int)chosen {
    const Result & r = _snap.result;
    if (!r.ready()) return -1;
    int sel = (int)_choice.indexOfSelectedItem;
    if (sel < 0 || sel >= r.options) sel = 0;
    return sel;
}

- (void)updateText {
    const Worker::Snapshot & s = _snap;
    const Result & r = s.result;
    NSMutableString * status = [NSMutableString string];

    if (s.historySec < 0.5)
        [status appendString:@"No output from Parametric EQ yet - start playback with it in the active DSP chain."];
    else
        [status appendFormat:@"Output: %.0f s kept, %u Hz", s.historySec, s.outRate];
    if (_bufferSec > 0.0) [status appendFormat:@"%@foobar2000 buffer %.1f s.", s.historySec < 0.5 ? @" " : @"; ", _bufferSec];
    else if (s.historySec >= 0.5) [status appendString:@"."];

    if (_asking) {
        [status appendString:@"\nWaiting for permission to use the microphone..."];
    } else if (!s.error.empty()) {
        [status appendFormat:@"\n%@", ns(s.error)];
    } else if (s.capturing) {
        [status appendFormat:@" Microphone: %.0f Hz, %u ch", s.micRate, s.micChannels];
        if (r.blocks > 0) [status appendFormat:@", %.0f dBFS%@.", r.micDb, r.micClipped ? @" - CLIPPING, turn it down" : @""];
        else [status appendString:@"."];
        // First whether the microphone is lined up with the output at all;
        // nothing else means anything until it is.
        if (r.lockedLagSec >= 0.0)
            [status appendFormat:@"\nAligned: delay %.2f s, %d recent blocks agree.", r.lockedLagSec, r.agreeing];
        else if (r.matched > 0)
            [status appendString:@"\nAligning: a match, waiting for more to agree."];
        else if (r.blocks >= 8)
            [status appendString:@"\nNOT ALIGNED: the microphone does not hear this output. Is foobar2000 the one "
                                  "playing, through Parametric EQ, and loud enough at the microphone?"];
        else if (r.blocks > 0)
            [status appendString:@"\nAligning: listening for the output in the microphone..."];
        [status appendFormat:@"\nMeasured: %d of %d blocks (%.0f s)", r.matched, r.blocks,
                             r.matched * (double)paraeq_calib::kBlock / paraeq_calib::kRate];
        if (r.lagSec < 0.0 && r.blocks > 0 && r.lockedLagSec >= 0.0)
            [status appendString:@"; the last one was not - music too quiet, talking, or a pause?"];
        else [status appendString:@"."];
    } else if (r.blocks > 0) {
        [status appendFormat:@"\nStopped. Measured %d of %d blocks.", r.matched, r.blocks];
    }
    if (![_status.stringValue isEqualToString:status]) _status.stringValue = status;

    NSMutableString * result = [NSMutableString string];
    if (r.ready() && r.sure) {
        const Peak & p = r.option[0];
        [result appendFormat:@"Suggested Reverb cut: %@, Q %.1f, %.1f dB - the room's main bump, %.1f dB tall.",
                             hz(p.frequency), p.q, p.gainDb, p.heightDb];
        if (r.peaks > 1) {
            [result appendString:@"\nSmaller bumps:"];
            for (int i = 1; i < r.peaks; ++i)
                [result appendFormat:@"%@ %@ +%.1f dB", i > 1 ? @"," : @"", hz(r.peak[i].frequency), r.peak[i].heightDb];
        }
    } else if (r.ready()) {
        [result appendFormat:@"Not sure which bump is the room's main one: %d candidates, tallest first. "
                              "Try each by ear - pick one, Apply, listen.", r.options];
    } else if (r.matched >= paraeq_calib::kMinBlocks) {
        [result appendString:@"No bump between 200 Hz and 3 kHz stands out: this room needs no Reverb cut."];
    } else if (s.capturing) {
        const int need = (int)((paraeq_calib::kMinBlocks - r.matched) * (double)paraeq_calib::kBlock / paraeq_calib::kRate + 0.5);
        [result appendFormat:@"Keep walking: about %d s more of matched music before a suggestion.", need];
    }
    if (![_resultText.stringValue isEqualToString:result]) _resultText.stringValue = result;

    // The options list. Refilled only when it changes, keeping the user's
    // pick by position, so a choice is not lost every time a block lands.
    std::vector<std::string> items;
    if (r.ready())
        for (int i = 0; i < r.options; ++i)
            items.push_back([[NSString stringWithFormat:@"%d: %@, Q %.1f, %.1f dB", i + 1, hz(r.option[i].frequency),
                                                        r.option[i].q, r.option[i].gainDb] UTF8String]);
    if (items != _choices) {
        int sel = (int)_choice.indexOfSelectedItem;
        [_choice removeAllItems];
        for (size_t i = 0; i < items.size(); ++i) {
            [_choice addItemWithTitle:[NSString stringWithFormat:@"%zu", i]];
            [[_choice lastItem] setTitle:ns(items[i])];
        }
        if (sel < 0 || sel >= (int)items.size()) sel = 0;
        if (!items.empty()) [_choice selectItemAtIndex:sel];
        _choices.swap(items);
        _plot.needsDisplay = YES;
    }
    _choice.enabled = r.ready();
    _apply.enabled = r.ready();
    _plot.selected = [self chosen];
}

- (void)beginCapture {
    const NSInteger sel = _device.indexOfSelectedItem;
    if (!_worker || sel < 0 || sel >= (NSInteger)_devices.size()) return;
    _pickPhone = NO;        // starting one is a choice too
    cfg_device = _devices[(size_t)sel].id.c_str();
    _worker->start(_devices[(size_t)sel].id);
    [self setRunning:YES];
}

- (void)startStop:(id)sender {
    if (!_worker || _asking) return;
    if (_running) {
        _worker->stop();
        [self setRunning:NO];
        return;
    }
    const NSInteger sel = _device.indexOfSelectedItem;
    if (sel >= 0 && sel < (NSInteger)_devices.size() && is_phone(_devices[(size_t)sel].id)) {
        [self beginCapture];
        return;
    }
    // Asking needs the host to have said why in its Info.plist - without it
    // macOS ends the process rather than ask - so only then; a host without
    // it is tried as is, and a microphone that stays silent says so below.
    NSString * why = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"NSMicrophoneUsageDescription"];
    const AVAuthorizationStatus st = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
    if (st == AVAuthorizationStatusDenied || st == AVAuthorizationStatusRestricted) {
        _worker->fail("foobar2000 is not allowed to use the microphone. Allow it in System Settings, "
                      "Privacy & Security, Microphone, then restart foobar2000.");
        [self tick];
        return;
    }
    if (st == AVAuthorizationStatusNotDetermined && why != nil) {
        _asking = YES;
        _start.enabled = NO;
        [self updateText];
        __weak FooDspParaEQCalibrateWindow * weakSelf = self;
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL granted) {
            dispatch_async(dispatch_get_main_queue(), ^{
                [weakSelf permissionAnswered:granted];
            });
        }];
        return;
    }
    [self beginCapture];
}

- (void)permissionAnswered:(BOOL)granted {
    _asking = NO;
    _start.enabled = !_devices.empty();
    if (!_worker) return;
    if (granted) {
        [self beginCapture];
    } else {
        _worker->fail("foobar2000 was not allowed to use the microphone. Allow it in System Settings, "
                      "Privacy & Security, Microphone, then restart foobar2000.");
        [self tick];
    }
}

- (void)apply:(id)sender {
    const int sel = [self chosen];
    if (sel < 0) return;
    const Peak & p = _snap.result.option[sel];
    [_host calibrationApplyFrequency:p.frequency q:p.q gainDb:p.gainDb];
}

- (void)choiceChanged:(id)sender {
    _plot.selected = [self chosen];
    _plot.needsDisplay = YES;
}

@end

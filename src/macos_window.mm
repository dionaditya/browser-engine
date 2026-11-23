// The native macOS window host.
//
// nordwind is an engine, not a browser: it has no window chrome of its own. This
// file is the smallest honest window a host can put around it — an NSWindow with
// a custom NSView that draws the engine's frame and forwards AppKit input into
// the same Session the HTTP live view uses (host.h). Native scrolling, clicks,
// drag selection, keyboard and text entry all reach the engine as real events,
// so a page behaves here exactly as it does under --serve in a browser tab.
//
// Built only when APPLE (CMake adds this TU as Objective-C++ and defines
// NW_HAVE_COCOA). Layout is in CSS px = points; on Retina the frame is painted
// at width*backingScaleFactor device pixels and drawn into the same point rect,
// so text is sharp at 2x without any layout change.
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>

#include "host.h"
#include "server.h"
#include "window.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace nordwind;

// ---------------------------------------------------------------------------
// The page view: one CGImage per painted frame, plus input forwarding.
// ---------------------------------------------------------------------------
@interface NWPageView : NSView
@property(nonatomic, assign) NativeView* page;
@property(nonatomic, assign) CGImageRef frameImage;  // owned; drawn in drawRect:

// NB: not called `frame` — NSView already has one (its rect), and a second
// `frame` property on a subclass shadows it and breaks drawing.
@property(nonatomic, assign) CGFloat framePointsW;  // CSS px (points)
@property(nonatomic, assign) CGFloat framePointsH;
@property(nonatomic, assign) BOOL dragActive;
@property(nonatomic, assign) NSPoint dragStart;
@property(nonatomic, assign) BOOL dragMoved;
// Scrolling at Retina resolution costs ~4x a 1x frame (measured: 129ms vs 504ms
// on getbootstrap.com at 1280x900), so a wheel tick paints at 1x and the full
// backing scale is restored once the scroll stops. Layout never changes — only
// the device pixels of the frame.
@property(nonatomic, assign) BOOL lowResScroll;
@property(nonatomic, assign) NSTimeInterval lastScroll;
@property(nonatomic, assign) CGFloat fullScale;
// Page time comes from the display link's timestamps, not from a fixed step: a
// frame that is late or dropped must advance the clock by the real elapsed
// time, or animations run slow and then jump.
@property(nonatomic, assign) CFTimeInterval lastTick;
// Cost of the last tick (JS + layout + paint), used to back the display link off
// to a rate this engine can actually keep up with.
@property(nonatomic, assign) double frameCostMs;
- (void)setFrameImage;
- (void)restoreScaleIfIdle;
- (void)tick:(CFTimeInterval)now;
- (void)displayLinkFired:(id)link;
@end

// The CSS cursor kind the engine resolved for a point, as an AppKit cursor.
// Without this the pointer stayed an arrow over every link and text field: the
// engine already answered cursor_at() (the live view uses it for img.style.cursor)
// but nothing asked it in the native window.
static NSCursor* nw_cursor(int kind) {
    switch (kind) {
        case kCursorPointer: return [NSCursor pointingHandCursor];
        case kCursorText: return [NSCursor IBeamCursor];
        case kCursorCrosshair: return [NSCursor crosshairCursor];
        case kCursorMove: return [NSCursor openHandCursor];
        case kCursorGrab: return [NSCursor openHandCursor];
        case kCursorGrabbing: return [NSCursor closedHandCursor];
        case kCursorNotAllowed: return [NSCursor operationNotAllowedCursor];
        case kCursorColResize: return [NSCursor resizeLeftRightCursor];
        case kCursorRowResize: return [NSCursor resizeUpDownCursor];
        case kCursorVerticalText: return [NSCursor IBeamCursorForVerticalLayout];
        case kCursorCell: return [NSCursor crosshairCursor];
        case kCursorWait: case kCursorProgress: return [NSCursor arrowCursor];
        case kCursorZoomIn: case kCursorZoomOut: return [NSCursor crosshairCursor];
        default: return [NSCursor arrowCursor];
    }
}

@implementation NWPageView {
    NSTrackingArea* _tracking;
    int _lastCursor;
}

- (BOOL)isFlipped { return YES; }          // top-left origin, like the engine
- (BOOL)isOpaque { return YES; }           // drawRect: fills the whole bounds
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)e { (void)e; return YES; }

- (void)dealloc {
    if (_frameImage) CGImageRelease(_frameImage);
    if (_tracking) [_tracking release];
    [super dealloc];
}

// A CGImage over the engine's buffer. The buffer is invalidated by the next
// render, and drawing happens later (drawRect:), so this copies: one memcpy of
// a viewport frame is far cheaper than decoding a PNG per frame.
- (void)setFrameImage {
    int w = 0, h = 0, stride = 0;
    const unsigned char* px = view_pixels(_page, &w, &h, &stride);
    CGImageRef next = NULL;
    if (px && w > 0 && h > 0) {
        NSData* copy = [NSData dataWithBytes:px length:(NSUInteger)stride * (NSUInteger)h];
        CGDataProviderRef provider =
            CGDataProviderCreateWithCFData((CFDataRef)copy);
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        // cairo ARGB32 is premultiplied ARGB in host byte order: on little-endian
        // that is exactly kCGImageAlphaPremultipliedFirst|kCGBitmapByteOrder32Little.
        next = CGImageCreate((size_t)w, (size_t)h, 8, 32, (size_t)stride, space,
                             kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little,
                             provider, NULL, false, kCGRenderingIntentDefault);
        CGColorSpaceRelease(space);
        CGDataProviderRelease(provider);
    }
    CGImageRef old = _frameImage;
    _frameImage = next;
    if (old) CGImageRelease(old);
    int css_w = 0, css_h = 0;
    view_frame_size(_page, &css_w, &css_h);
    _framePointsW = (CGFloat)css_w;
    // The frame is only as tall as the page when the page is shorter than the
    // viewport; the rest of the window stays white (drawRect: fills first).
    _framePointsH = (CGFloat)css_h;
    [self setNeedsDisplay:YES];
}

// Paint after every input that changed the frame, so the click the user just
// made is visible in this run loop pass (no polling, no tearing).
- (void)repaintIfChanged:(BOOL)changed {
    if (!changed) return;
    [self setFrameImage];
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    [[NSColor whiteColor] setFill];
    NSRectFill(self.bounds);
    if (!_frameImage) return;
    CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
    const CGFloat h = _framePointsH;
    CGContextSaveGState(ctx);
    // The view is flipped (y down) and CGImage drawing is y-up: flip back for
    // the image only, or every frame is drawn upside down.
    CGContextTranslateCTM(ctx, 0, h);
    CGContextScaleCTM(ctx, 1.0, -1.0);
    CGContextSetInterpolationQuality(ctx, kCGInterpolationNone);
    CGContextDrawImage(ctx, CGRectMake(0, 0, _framePointsW, h), _frameImage);
    CGContextRestoreGState(ctx);
}

// --- input -----------------------------------------------------------------

- (NSPoint)pagePoint:(NSEvent*)e {
    // convertPoint gives view coordinates; the view is flipped, so y already
    // grows downward and needs no inversion. Clamp inside the frame: a click in
    // the white area below a short page must not hit-test page coordinates.
    NSPoint p = [self convertPoint:[e locationInWindow] fromView:nil];
    const int w = (int)_framePointsW, h = (int)_framePointsH;
    if (p.x < 0) p.x = 0;
    if (p.y < 0) p.y = 0;
    if (w > 0 && p.x > w - 1) p.x = w - 1;
    if (h > 0 && p.y > h - 1) p.y = h - 1;
    return p;
}

- (void)mouseDown:(NSEvent*)e {
    [self.window makeFirstResponder:self];
    _dragStart = [self pagePoint:e];
    _dragActive = YES;
    _dragMoved = NO;
}

- (void)mouseDragged:(NSEvent*)e {
    if (!_dragActive) return;
    const NSPoint p = [self pagePoint:e];
    if (std::fabs(p.x - _dragStart.x) > 4 || std::fabs(p.y - _dragStart.y) > 4) {
        _dragMoved = YES;
        [self repaintIfChanged:view_drag(_page, (float)_dragStart.x, (float)_dragStart.y,
                                         (float)p.x, (float)p.y)];
    }
}

- (void)mouseUp:(NSEvent*)e {
    if (!_dragActive) return;
    _dragActive = NO;
    const NSPoint p = [self pagePoint:e];
    if (_dragMoved) {
        [self repaintIfChanged:view_drag(_page, (float)_dragStart.x, (float)_dragStart.y,
                                         (float)p.x, (float)p.y)];
    } else {
        [self repaintIfChanged:view_click(_page, (float)p.x, (float)p.y)];
    }
}

- (void)mouseMoved:(NSEvent*)e {
    const NSPoint p = [self pagePoint:e];
    [self repaintIfChanged:view_move(_page, (float)p.x, (float)p.y)];
    const int kind = view_cursor(_page, (float)p.x, (float)p.y);
    if (kind != _lastCursor) {
        _lastCursor = kind;
        [nw_cursor(kind) set];
    }
}

- (void)updateTrackingAreas {
    if (_tracking) {
        [self removeTrackingArea:_tracking];
        [_tracking release];
        _tracking = nil;
    }
    NSTrackingAreaOptions opts = NSTrackingMouseMoved | NSTrackingActiveInKeyWindow |
                                 NSTrackingInVisibleRect | NSTrackingMouseEnteredAndExited;
    _tracking = [[NSTrackingArea alloc] initWithRect:[self visibleRect]
                                             options:opts
                                               owner:self
                                            userInfo:nil];
    [self addTrackingArea:_tracking];
    [super updateTrackingAreas];
}

// Scrolling is the engine's own scroll offset (a paint-time change), not an
// NSScrollView: the page is a single painted frame, so the wheel moves the
// engine and repaints rather than translating a layer. That keeps sticky
// headers and scroll ports correct.
- (void)scrollWheel:(NSEvent*)e {
    CGFloat dy = e.hasPreciseScrollingDeltas ? e.scrollingDeltaY : e.scrollingDeltaY * 10.0;
    if (dy == 0) return;
    _lastScroll = [NSDate timeIntervalSinceReferenceDate];
    // The frame is painted at the display's own scale, always. The old
    // fast-scroll path dropped to 1x while the wheel moved and restored 2x when
    // it stopped — but a 1x↔2x switch re-rasterises every glyph, and this
    // engine's first frame at a new scale does not match the frames after it, so
    // each wheel tick re-spaced the page's text. A slower, stable frame is worth
    // more than a 4x cheaper one (measured: 137ms vs 509ms on getbootstrap).
    // AppKit reports a positive delta when content should move down (scroll up).
    [self repaintIfChanged:view_scroll(_page, (float)(-dy))];
}

// Called from the frame timer: once the wheel has been quiet for 200ms, put the
// backing scale back and repaint that one frame sharp.
- (void)restoreScaleIfIdle {
    if (!_lowResScroll) return;
    if ([NSDate timeIntervalSinceReferenceDate] - _lastScroll < 0.2) return;
    _lowResScroll = NO;
    view_set_scale(_page, _fullScale);
    [self repaintIfChanged:view_render(_page)];
}

// One frame of page time, driven by the display link (see run_native_window).
// Everything a real engine does per frame is here, in this order:
//
//   * page time advances by the *elapsed* time since the last tick, taken from
//     the display link's target timestamps — never by a fixed 33ms. A tick that
//     arrives late, or a tick the run loop dropped, must not slow the page's
//     clock down (WWDC21 "Optimize for variable refresh rate displays": use
//     targetTimestamp deltas, because callbacks do get skipped);
//   * nothing is rendered when the page has no queued work — Gecko's
//     nsRefreshDriver suspends when it has no refresh observers, and Chromium
//     only produces a frame when there is damage. An NSTimer that repainted
//     every 1/30s regardless was the jitter: a full 1280x900 repaint costs
//     ~130ms here (509ms at 2x), so the window spent its whole life painting
//     the same image and the run loop never got to process the click;
//   * the frame is only handed to the view when its pixels differ.
- (void)tick:(CFTimeInterval)now {
    if (!_page) return;
    if (!(self.window.occlusionState & NSWindowOcclusionStateVisible)) {
        _lastTick = now;   // hidden: keep the clock from jumping when shown again
        return;
    }
    double dt = _lastTick > 0 ? (now - _lastTick) : (1.0 / 60.0);
    _lastTick = now;
    if (dt <= 0) dt = 1.0 / 60.0;
    if (dt > 0.1) dt = 0.1;   // a long stall is one late frame, not five seconds

    const CFTimeInterval t0 = CACurrentMediaTime();
    [self restoreScaleIfIdle];
    const bool ran = view_tick(_page, (float)(dt * 1000.0));
    if (ran) [self setFrameImage];
    _frameCostMs = (CACurrentMediaTime() - t0) * 1000.0;
    // NW_DEBUG_TICK=1: one line per frame that actually did work. If the window
    // keeps repainting on an idle page, this is what proves it and what shows
    // the paint cost that starves input.
    if (ran && std::getenv("NW_DEBUG_TICK"))
        std::fprintf(stderr, "nordwind: tick dt=%.1fms work=%.1fms (painted)\n", dt * 1000.0,
                     _frameCostMs);
}

- (void)displayLinkFired:(id)link {
    // The display link gives the time the *next* frame is composited; page time
    // follows that stamp, not the time the callback happened to run (a callback
    // can start a few ms into the interval, and skipped callbacks mean the delta
    // is two intervals, not one).
    CFTimeInterval target = CACurrentMediaTime();
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
    if ([link respondsToSelector:@selector(targetTimestamp)])
        target = [(CADisplayLink*)link targetTimestamp];
#else
    (void)link;
#endif
    [self tick:target];
}

static NSString* NWKeyName(NSEvent* e) {
    const unichar c = [[e charactersIgnoringModifiers] length]
                          ? [[e charactersIgnoringModifiers] characterAtIndex:0]
                          : 0;
    const unsigned short code = e.keyCode;
    switch (code) {
        case 36: case 76: return @"Enter";
        case 48: return @"Tab";
        case 53: return @"Escape";
        case 51: return @"Backspace";
        case 117: return @"Delete";
        case 123: return @"ArrowLeft";
        case 124: return @"ArrowRight";
        case 125: return @"ArrowDown";
        case 126: return @"ArrowUp";
        case 115: return @"Home";
        case 119: return @"End";
        case 116: return @"PageUp";
        case 121: return @"PageDown";
        default: break;
    }
    if (c == ' ') return @" ";
    return nil;
}

- (int)mods:(NSEvent*)e {
    const NSEventModifierFlags f = e.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask;
    int mods = 0;
    if (f & NSEventModifierFlagShift) mods |= 1;
    if (f & NSEventModifierFlagControl) mods |= 2;
    if (f & NSEventModifierFlagOption) mods |= 4;
    if (f & NSEventModifierFlagCommand) mods |= 8;
    return mods;
}

- (void)keyDown:(NSEvent*)e {
    NSString* named = NWKeyName(e);
    if (named) {
        [self repaintIfChanged:view_key(_page, [named UTF8String], [self mods:e])];
        return;
    }
    NSString* text = [e characters];
    if ([text length] == 0) { [super keyDown:e]; return; }
    // Control/meta combinations are shortcuts, not text.
    if (([self mods:e] & (2 | 8)) != 0) { [super keyDown:e]; return; }
    [self repaintIfChanged:view_type(_page, [text UTF8String])];
}

- (void)flagsChanged:(NSEvent*)e {
    (void)e;   // modifiers travel with the next key event
}

- (BOOL)performKeyEquivalent:(NSEvent*)e {
    if ((e.modifierFlags & NSEventModifierFlagCommand) != 0) {
        NSString* key = [[e charactersIgnoringModifiers] lowercaseString];
        if ([key isEqualToString:@"c"]) {
            const std::string sel = view_selection(_page);
            if (!sel.empty()) {
                NSPasteboard* pb = [NSPasteboard generalPasteboard];
                [pb clearContents];
                [pb setString:[NSString stringWithUTF8String:sel.c_str()]
                      forType:NSPasteboardTypeString];
                return YES;
            }
        } else if ([key isEqualToString:@"q"]) {
            [NSApp terminate:nil];
            return YES;
        } else if ([key isEqualToString:@"r"]) {
            view_reload(_page, view_url(_page));
            [self setFrameImage];
            return YES;
        }
    }
    return [super performKeyEquivalent:e];
}

@end

// ---------------------------------------------------------------------------
// Window glue
// ---------------------------------------------------------------------------
@interface NWWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) NativeView* page;
@property(nonatomic, assign) NWPageView* view;
@end

@implementation NWWindowDelegate

// Resize is a re-flow (media queries, percentages), not a rescale: the engine
// lays the page out again at the new width.
- (void)windowDidResize:(NSNotification*)note {
    (void)note;
    if (!_page) return;
    NSWindow* win = (NSWindow*)note.object;
    const NSRect content = win.contentView.bounds;
    const int nw = (int)std::lround(content.size.width);
    const int nh = (int)std::lround(content.size.height);
    // AppKit sends this for a lot of things that do not change the size (a title
    // change, a screen move, the first layout pass). Re-flowing on each of them
    // is a stalled window on a 4.6k-rule page, so only a real size change does
    // any work.
    int ow = 0, oh = 0;
    view_size(_page, &ow, &oh);
    if (std::getenv("NW_DEBUG_WINDOW"))
        std::fprintf(stderr, "nordwind: resize %dx%d (had %dx%d)\n", nw, nh, ow, oh);
    if (nw == ow && nh == oh) return;
    view_set_scale(_page, win.backingScaleFactor);
    if (_view) _view.fullScale = win.backingScaleFactor;
    view_resize(_page, nw, nh);
    [_view setFrameImage];
    NSString* title = [NSString stringWithUTF8String:view_title(_page).c_str()];
    if ([title length]) [((NSWindow*)note.object) setTitle:title];
}

// Moving the window to a display with a different backing scale (or the user
// changing the resolution) is a *device pixel* change, not a re-flow: the view
// must ask the engine for a frame at the new scale or every glyph stays at the
// old one. AppKit reports it here and nowhere else.
- (void)windowDidChangeBackingProperties:(NSNotification*)note {
    (void)note;
    if (!_page) return;
    NSWindow* win = (NSWindow*)note.object;
    const CGFloat scale = win.backingScaleFactor;
    // This notification also fires for things that do not touch the scale (a
    // colour-space change, a screen move at the same scale). Re-rendering the
    // whole viewport for those is a visible hitch for nothing.
    if (_view && std::fabs(_view.fullScale - scale) < 0.01) return;
    view_set_scale(_page, (float)scale);
    if (_view) {
        _view.fullScale = scale;
        _view.lowResScroll = NO;
        _view.lastTick = 0;   // re-prime the clock at the new cadence
        [_view setFrameImage];
    }
}

// Hidden or minimised: stop producing frames entirely (the display link keeps
// firing; NSView's own link suspends itself off-screen, ours must not paint).
- (void)windowDidChangeOcclusionState:(NSNotification*)note {
    (void)note;
    if (_view) _view.lastTick = 0;
}

- (BOOL)windowShouldClose:(NSWindow*)sender {
    (void)sender;
    [NSApp terminate:nil];
    return YES;
}

@end

// A minimal main menu so Cmd+Q/Cmd+C work in an app launched from a shell.
static void NWInstallMenu(void) {
    NSMenu* bar = [[NSMenu alloc] init];
    NSMenuItem* appItem = [[NSMenuItem alloc] init];
    [bar addItem:appItem];
    NSMenu* appMenu = [[NSMenu alloc] init];
    [appMenu addItemWithTitle:@"Quit nordwind" action:@selector(terminate:) keyEquivalent:@"q"];
    [appItem setSubmenu:appMenu];
    NSMenuItem* editItem = [[NSMenuItem alloc] init];
    [bar addItem:editItem];
    NSMenu* editMenu = [[NSMenu alloc] initWithTitle:@"Edit"];
    [editMenu addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [editItem setSubmenu:editMenu];
    [NSApp setMainMenu:bar];
}

namespace nordwind {

int run_native_window(const ViewConfig& cfg) {
    int rc = 0;
    @autoreleasepool {
        [NSApplication sharedApplication];
        // A plain executable (not a .app bundle) still gets a dock icon and can
        // take focus with this policy.
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        NWInstallMenu();

        NativeView* page = view_open_lazy(cfg.url, cfg.width, cfg.height);
        if (!view_error(page).empty())
            std::fprintf(stderr, "nordwind: %s\n", view_error(page).c_str());

        const NSRect frame = NSMakeRect(0, 0, (CGFloat)cfg.width, (CGFloat)cfg.height);
        NWPageView* view = [[NWPageView alloc] initWithFrame:frame];
        view.page = page;

        const NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:frame
                                                       styleMask:style
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        [window setTitle:[NSString stringWithUTF8String:
                                      (view_title(page).empty() ? cfg.url : view_title(page)).c_str()]];
        [window setContentView:view];
        [window setMinSize:NSMakeSize(320, 240)];
        [window setContentMinSize:NSMakeSize(320, 240)];
        [window setAcceptsMouseMovedEvents:YES];   // hover needs mouseMoved:
        [window center];

        NWWindowDelegate* delegate = [[NWWindowDelegate alloc] init];
        delegate.page = page;
        delegate.view = view;
        [window setDelegate:delegate];

        view_set_scale(page, [window backingScaleFactor]);
        view.fullScale = [window backingScaleFactor];
        // First paint, then let the page's own script run one frame so content
        // that builds itself on load is in the first image the user sees.
        [view repaintIfChanged:view_render(page)];
        [view repaintIfChanged:view_tick(page, 16.0f)];

        [window makeKeyAndOrderFront:nil];
        [window makeFirstResponder:view];
        [NSApp activateIgnoringOtherApps:YES];

        // Page time. AppKit's own guidance (WWDC21, and the AppKit display-link
        // API that replaced CVDisplayLink in macOS 14) is that a render loop
        // follows the display, not a wall timer: an NSTimer drifts out of phase
        // with vsync and its callbacks get dropped under load, which is what
        // makes custom drawing hitch. NSView's display link also tracks the
        // display the view is on and suspends itself while it is off-screen.
        // Only work the page has queued costs anything: an idle page ticks for
        // free because view_tick answers from the cache.
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
        id frameLink = nil;
        if (@available(macOS 14.0, *)) {
            CADisplayLink* dl = [view displayLinkWithTarget:view selector:@selector(displayLinkFired:)];
            if (dl) {
                dl.preferredFrameRateRange = CAFrameRateRangeMake(30.0f, 120.0f, 60.0f);
                [dl addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
                frameLink = dl;
            }
        }
#else
        id frameLink = nil;
#endif
        // Pre-macOS 14 there is no AppKit display link. A 60 Hz common-mode
        // timer is not vsync-locked, but the tick derives page time from the
        // clock (never a fixed step) and only paints when something changed, so
        // it costs cadence accuracy, not correctness.
        NSTimer* fallback = nil;
        if (frameLink == nil) {
            fallback = [NSTimer timerWithTimeInterval:1.0 / 60.0
                                              repeats:YES
                                                block:^(NSTimer* t) {
                                                  (void)t;
                                                  [view tick:CACurrentMediaTime()];
                                                }];
            [[NSRunLoop mainRunLoop] addTimer:fallback forMode:NSRunLoopCommonModes];
        }
        (void)fallback;
        (void)frameLink;

        std::printf("nordwind: native window %dx%d -> %s\n", cfg.width, cfg.height,
                    cfg.url.c_str());
        std::fflush(stdout);

        [NSApp run];   // returns only after terminate:

        // No teardown: [NSApp run] only returns from terminate:, i.e. on the way
        // out. The process exits here, and a queued draw must never see a closed
        // page handle.
        (void)fallback;
        (void)frameLink;
        (void)delegate;
        (void)page;
        rc = 0;
    }
    return rc;
}

}  // namespace nordwind

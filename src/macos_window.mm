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
- (void)setFrameImage;
- (void)restoreScaleIfIdle;
@end

@implementation NWPageView {
    NSTrackingArea* _tracking;
}

- (BOOL)isFlipped { return YES; }          // top-left origin, like the engine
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
    // Fast-scroll path: 1x while the wheel is moving, restored when it stops
    // (checked by the frame timer).
    if (_fullScale > 1.01) {
        view_set_scale(_page, 1.0f);
        _lowResScroll = YES;
    }
    _lastScroll = [NSDate timeIntervalSinceReferenceDate];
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
    view_set_scale(_page, win.backingScaleFactor);
    if (_view) _view.fullScale = win.backingScaleFactor;
    view_resize(_page, (int)std::lround(content.size.width),
                (int)std::lround(content.size.height));
    [_view setFrameImage];
    NSString* title = [NSString stringWithUTF8String:view_title(_page).c_str()];
    if ([title length]) [((NSWindow*)note.object) setTitle:title];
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

        NativeView* page = view_open(cfg.url, cfg.width, cfg.height);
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

        // Page time. Only queued work (timers, rAF, observers) makes this cost
        // anything; an idle page ticks for free and view_tick returns false.
        NSTimer* clock = [NSTimer scheduledTimerWithTimeInterval:1.0 / 30.0
                                                         repeats:YES
                                                           block:^(NSTimer* t) {
                                                             (void)t;
                                                             [view restoreScaleIfIdle];
                                                             // Read the frame height again: a
                                                             // mutation can make the page taller
                                                             // or shorter.
                                                             [view repaintIfChanged:view_tick(page, 33.0f)];
                                                           }];
        (void)clock;

        std::printf("nordwind: native window %dx%d -> %s\n", cfg.width, cfg.height,
                    cfg.url.c_str());
        std::fflush(stdout);

        [NSApp run];   // returns only after terminate:

        // No teardown: [NSApp run] only returns from terminate:, i.e. on the way
        // out. The process exits here, and a queued draw must never see a closed
        // page handle.
        (void)clock;
        (void)delegate;
        (void)page;
        rc = 0;
    }
    return rc;
}

}  // namespace nordwind

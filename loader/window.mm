// Host window: SDL3 + CAMetalLayer handed to ANGLE.
#include "common.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Cocoa/Cocoa.h>
#include <thread>
#include <algorithm>
#include <chrono>
#include <string>

HostWindow g_window;
static SDL_Window* g_sdlWindow;
static SDL_MetalView g_view;
static std::atomic<bool> g_quit{false};
static NSWindow* g_nsWindow;

// Traffic lights fade out while you play with the keyboard and fade back in when
// the mouse moves.
static bool g_buttonsShown = true;
static Uint64 g_lastMouseMove = 0;
static void set_window_buttons(bool show) {
    if (!g_nsWindow || show == g_buttonsShown) return;
    g_buttonsShown = show;
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext* ctx) {
        ctx.duration = show ? 0.15 : 0.4;
        for (NSWindowButton b : {NSWindowCloseButton, NSWindowMiniaturizeButton, NSWindowZoomButton})
            [g_nsWindow standardWindowButton:b].animator.alphaValue = show ? 1.0 : 0.0;
    } completionHandler:nil];
}

static void update_size() {
    int w, h;
    SDL_GetWindowSizeInPixels(g_sdlWindow, &w, &h);
    g_window.widthPx = w;
    g_window.heightPx = h;
    g_window.scale = SDL_GetWindowPixelDensity(g_sdlWindow);
    if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(g_sdlWindow)))
        if (m->refresh_rate > 0) g_window.refreshHz = m->refresh_rate;
}

bool window_create(int w, int h) {
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO)) {
        LOGE("SDL_Init: %s", SDL_GetError());
        return false;
    }
    // CR_NOFOCUS=1 (used by test scripts): don't steal keyboard focus from the user
    SDL_WindowFlags extra = 0;
    if (getenv("CR_NOFOCUS")) {
        SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
        extra |= SDL_WINDOW_NOT_FOCUSABLE;
    }
    g_sdlWindow = SDL_CreateWindow("Crossy Road", w, h, SDL_WINDOW_METAL | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_RESIZABLE | extra);
    if (!g_sdlWindow) { LOGE("SDL_CreateWindow: %s", SDL_GetError()); return false; }
    // Game content under the traffic lights: transparent, full-size-content titlebar.
    if (NSWindow* nsw = (__bridge NSWindow*)SDL_GetPointerProperty(SDL_GetWindowProperties(g_sdlWindow), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr)) {
        nsw.styleMask |= NSWindowStyleMaskFullSizeContentView;
        nsw.titlebarAppearsTransparent = YES;
        nsw.titleVisibility = NSWindowTitleHidden;
        nsw.backgroundColor = NSColor.blackColor;
        g_nsWindow = nsw;
    }
    g_view = SDL_Metal_CreateView(g_sdlWindow);
    CAMetalLayer* layer = (__bridge CAMetalLayer*)SDL_Metal_GetLayer(g_view);
    g_window.metalLayer = (__bridge void*)layer;
    update_size();
    LOGI("window %dx%d px (scale %.2f, %.0f Hz), layer %p", g_window.widthPx.load(), g_window.heightPx.load(), g_window.scale.load(), g_window.refreshHz.load(), g_window.metalLayer);
    return true;
}

void window_request_quit() {
    g_quit = true;
    SDL_Event e{};
    e.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&e);
}

void window_share(const std::string& path, const std::string& subject, const std::string& text) {
    // Captured by value: the block runs later, on the main thread (AppKit requirement).
    std::string p = path, s = subject, t = text;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            NSMutableArray* items = [NSMutableArray array];
            if (!p.empty()) {
                // The game reuses one file for every share, so hand out a private copy
                // that a slow share target can still read after the next one.
                NSFileManager* fm = NSFileManager.defaultManager;
                NSString* src = [fm stringWithFileSystemRepresentation:p.c_str() length:p.size()];
                NSString* dir = [NSTemporaryDirectory() stringByAppendingPathComponent:[@"share-" stringByAppendingString:NSUUID.UUID.UUIDString]];
                NSString* dst = [dir stringByAppendingPathComponent:src.lastPathComponent];
                NSError* err = nil;
                if ([fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:&err] && [fm copyItemAtPath:src toPath:dst error:&err])
                    [items addObject:[NSURL fileURLWithPath:dst]];
                else
                    LOGW("share: can't copy %s: %s", p.c_str(), err.localizedDescription.UTF8String);
            }
            NSString* message = [NSString stringWithUTF8String:(t.empty() ? s : t).c_str()];
            if (message.length) [items addObject:message];
            NSView* view = g_nsWindow.contentView;
            if (!items.count || !view) { LOGW("share: nothing to share"); return; }

            // Anchor to the cursor (the share button), or the window's centre if the
            // share was triggered from the keyboard with the mouse elsewhere.
            NSPoint at = [view convertPoint:g_nsWindow.mouseLocationOutsideOfEventStream fromView:nil];
            if (!NSPointInRect(at, view.bounds)) at = NSMakePoint(NSMidX(view.bounds), NSMidY(view.bounds));
            static NSSharingServicePicker* picker; // must outlive the menu (no ARC here)
            [picker release];
            picker = [[NSSharingServicePicker alloc] initWithItems:items];
            LOGI("share: showing menu with %lu item(s) at %.0f,%.0f", (unsigned long)items.count, at.x, at.y);
            [picker showRelativeToRect:NSMakeRect(at.x, at.y, 1, 1) ofView:view preferredEdge:NSRectEdgeMaxY];
        }
    });
}

// Android MotionEvent actions
enum { ACTION_DOWN = 0, ACTION_UP = 1, ACTION_MOVE = 2 };

// SDL keycode -> android.view.KeyEvent keycode. The game reads the legacy
// Input.GetKey, which Unity feeds from injected KeyEvents.
static int android_keycode(SDL_Keycode k) {
    if (k >= SDLK_A && k <= SDLK_Z) return 29 + (k - SDLK_A);
    if (k >= SDLK_0 && k <= SDLK_9) return 7 + (k - SDLK_0);
    switch (k) {
    case SDLK_UP: return 19; case SDLK_DOWN: return 20; case SDLK_LEFT: return 21; case SDLK_RIGHT: return 22;
    case SDLK_SPACE: return 62; case SDLK_RETURN: return 66; case SDLK_ESCAPE: return 111; case SDLK_BACKSPACE: return 67;
    case SDLK_TAB: return 61; case SDLK_LSHIFT: return 59; case SDLK_RSHIFT: return 60; case SDLK_LCTRL: return 113;
    case SDLK_RCTRL: return 114; case SDLK_LALT: return 57; case SDLK_RALT: return 58; case SDLK_COMMA: return 55;
    case SDLK_PERIOD: return 56; case SDLK_MINUS: return 69; case SDLK_EQUALS: return 70; case SDLK_SLASH: return 76;
    }
    return 0;
}

// CR_SDLKEYS="sec:+w;sec:-w" pushes real SDL key events (testing the full path)
static void start_sdl_key_script() {
    const char* spec0 = getenv("CR_SDLKEYS");
    if (!spec0) return;
    std::string spec = spec0;
    std::thread([spec] {
        auto start = std::chrono::steady_clock::now();
        size_t pos = 0;
        while (pos < spec.size()) {
            size_t end = spec.find(';', pos);
            std::string item = spec.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
            pos = end == std::string::npos ? spec.size() : end + 1;
            double t; char sign; char name[32];
            if (sscanf(item.c_str(), "%lf:%c%31s", &t, &sign, name) != 3) continue;
            std::this_thread::sleep_until(start + std::chrono::milliseconds((int64_t)(t * 1000)));
            SDL_Event e{};
            e.type = sign == '+' ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            e.key.key = SDL_GetKeyFromName(name);
            e.key.down = sign == '+';
            e.key.timestamp = SDL_GetTicksNS();
            SDL_PushEvent(&e);
        }
    }).detach();
}

// Trackpad scrolls carry gesture phases, so they map 1:1 onto a touch: fingers
// down = ACTION_DOWN, fingers lifted = ACTION_UP. macOS momentum events are
// dropped; the game's own fling inertia continues from the release velocity
// (feeding momentum as a held drag made it stall at lift-off, then lurch on).
// Returns true if the event was consumed (SDL then never sees it).
static bool g_mouseDown = false;
static bool handle_phased_scroll(NSEvent* ev) {
    if (ev.phase == NSEventPhaseNone && ev.momentumPhase == NSEventPhaseNone) return false; // plain mouse wheel
    static bool touching = false;
    static float tx, ty;
    if (ev.momentumPhase != NSEventPhaseNone) return true;
    float s = g_window.scale;
    NSEventPhase p = ev.phase;
    if (p & NSEventPhaseBegan) {
        if (g_mouseDown) return true;
        float mx, my;
        SDL_GetMouseState(&mx, &my);
        tx = mx * s; ty = my * s;
        touching = true;
        jni_post_touch(ACTION_DOWN, 0, tx, ty, SDL_GetTicksNS());
    }
    if (!touching) return true;
    float sign = ev.directionInvertedFromDevice ? 1.0f : -1.0f; // always follow the fingers
    const float k = 1.8f * s;                                   // trackpad points -> touch pixels
    float dx = ev.scrollingDeltaX * sign * k, dy = ev.scrollingDeltaY * sign * k;
    if (dx || dy) {
        tx += dx; ty += dy;
        jni_post_touch(ACTION_MOVE, 0, tx, ty, SDL_GetTicksNS());
    }
    if (p & (NSEventPhaseEnded | NSEventPhaseCancelled)) {
        touching = false;
        jni_post_touch(ACTION_UP, 0, tx, ty, SDL_GetTicksNS());
    }
    return true;
}

void window_run_event_loop() {
    start_sdl_key_script();
    [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskScrollWheel handler:^NSEvent*(NSEvent* ev) {
        return handle_phased_scroll(ev) ? nil : ev;
    }];
    bool& mouseDown = g_mouseDown;
    // Plain mouse wheels (no gesture phases) become a touch drag starting at the
    // cursor; the drag ends after a short pause in wheel events.
    bool scrolling = false;
    float sx = 0, sy = 0;
    Uint64 lastWheel = 0;
    // CR_RESIZE="sec:w,h" resizes the window once (testing)
    double resizeAt = -1; int rw = 0, rh = 0;
    if (const char* r = getenv("CR_RESIZE")) sscanf(r, "%lf:%d,%d", &resizeAt, &rw, &rh);
    Uint64 start = SDL_GetTicks();
    while (!g_quit) {
        if (resizeAt >= 0 && (SDL_GetTicks() - start) / 1000.0 > resizeAt) {
            SDL_SetWindowSize(g_sdlWindow, rw, rh);
            resizeAt = -1;
        }
        SDL_Event e;
        bool got = SDL_WaitEventTimeout(&e, scrolling ? 10 : 50);
        if (g_buttonsShown && SDL_GetTicks() - g_lastMouseMove > 2000) {
            float mx, my;
            SDL_GetMouseState(&mx, &my);
            if (my > 40) set_window_buttons(false); // keep them while hovering the title bar
        }
        if (scrolling && SDL_GetTicks() - lastWheel > 120) {
            jni_post_touch(ACTION_UP, 0, sx, sy);
            scrolling = false;
        }
        if (!got) continue;
        float s = g_window.scale;
        switch (e.type) {
        case SDL_EVENT_QUIT:
            g_quit = true;
            break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            update_size();
            jni_on_resize();
            break;
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
        case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
            update_size(); // refresh rate
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            if (e.button.button == SDL_BUTTON_LEFT) {
                mouseDown = true;
                jni_post_touch(ACTION_DOWN, 0, e.button.x * s, e.button.y * s, e.button.timestamp);
            }
            break;
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (e.button.button == SDL_BUTTON_LEFT && mouseDown) {
                mouseDown = false;
                jni_post_touch(ACTION_UP, 0, e.button.x * s, e.button.y * s, e.button.timestamp);
            }
            break;
        case SDL_EVENT_MOUSE_WHEEL: {
            if (mouseDown) break;
            float dir = e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.0f : 1.0f;
            const float k = 18.0f * s; // pixels per wheel unit
            if (!scrolling) {
                sx = e.wheel.mouse_x * s; sy = e.wheel.mouse_y * s;
                jni_post_touch(ACTION_DOWN, 0, sx, sy, e.wheel.timestamp);
                scrolling = true;
            }
            sx += e.wheel.x * dir * k;
            sy -= e.wheel.y * dir * k;
            jni_post_touch(ACTION_MOVE, 0, sx, sy, e.wheel.timestamp);
            lastWheel = SDL_GetTicks();
            break;
        }
        case SDL_EVENT_MOUSE_MOTION:
            g_lastMouseMove = SDL_GetTicks();
            set_window_buttons(true);
            if (mouseDown) jni_post_touch(ACTION_MOVE, 0, e.motion.x * s, e.motion.y * s, e.motion.timestamp);
            break;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP: {
            if (e.key.repeat) break;
            if (e.type == SDL_EVENT_KEY_DOWN) g_lastMouseMove = std::min<Uint64>(g_lastMouseMove, SDL_GetTicks() - 1700);
            if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_F && (e.key.mod & SDL_KMOD_GUI)) {
                SDL_SetWindowFullscreen(g_sdlWindow, !(SDL_GetWindowFlags(g_sdlWindow) & SDL_WINDOW_FULLSCREEN));
                break;
            }
            int kc = android_keycode(e.key.key);
            if (kc) jni_post_key(e.type == SDL_EVENT_KEY_DOWN ? 0 : 1, kc, e.key.timestamp);
            // Escape also acts as Android "back" (closes menus)
            if (e.key.key == SDLK_ESCAPE) jni_post_key(e.type == SDL_EVENT_KEY_DOWN ? 0 : 1, 4, e.key.timestamp);
            break;
        }
        }
    }
    jni_save_prefs();
    SDL_Quit();
    _exit(0);
}

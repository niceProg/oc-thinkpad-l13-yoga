#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <dlfcn.h>
#include <math.h>
#include <signal.h>
#include <spawn.h>
#include <time.h>
#include <unistd.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/hid/IOHIDManager.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ApplicationServices/ApplicationServices.h>

extern char **environ;

typedef void (*CoreDockSendNotificationFn)(CFStringRef, void *);
static CoreDockSendNotificationFn g_dock_notify = NULL;

#define WACOM_VID 0x056a
#define WACOM_PID 0x51f6

#define TOUCH_MAX_X 11752.0
#define TOUCH_MAX_Y 6608.0

#define PEN_MAX_X   29376.0
#define PEN_MAX_Y   16524.0
#define PEN_MAX_P   4095.0

typedef struct {
    bool tip_down;
    uint16_t id;
    double x;
    double y;
} TouchSlot;

static int g_debug = 0;
static int g_seize = 1;
static volatile sig_atomic_t g_running = 1;

static CFRunLoopRef g_runloop = NULL;
static CGEventSourceRef g_event_src = NULL;

// Screen bounds & rotation (refreshed periodically in case resolution/flip changes)
static CGRect g_bounds = { {0, 0}, {1920, 1080} };
static int g_rotation = 0;
static double g_last_bounds_check = 0;

// Pen state
static bool g_pen_in_range = false;
static bool g_pen_tip_down = false;
static bool g_pen_barrel_down = false;
static double g_pen_last_seen = 0;
static CGPoint g_pen_last_pt = {0, 0};

// Touch state
static bool g_touch_down = false;
static bool g_touch_pending = false;
static double g_touch_pending_time = 0;
static CGPoint g_touch_pending_pt = {0, 0};
static uint16_t g_touch_primary_id = 0;
static CGPoint g_touch_last_pt = {0, 0};
static int g_click_count = 0;
static double g_last_click_time = 0;
static CGPoint g_last_click_pt = {0, 0};

#define TOUCH_CLICK_DELAY_SEC 0.095
#define TOUCH_DRAG_COMMIT_PX  22.0

// 2-finger scroll state
static bool g_scroll_active = false;
static double g_scroll_last_x = 0;
static double g_scroll_last_y = 0;

// 3/4/5-finger gesture state
static bool g_gesture_active = false;
static bool g_gesture_fired = false;
static int g_gesture_peak_fingers = 0;
static int g_gesture_last_count = 0;
static double g_gesture_start_x = 0;
static double g_gesture_start_y = 0;
static double g_gesture_start_r = 0;

// Rate-limited debug counters
static uint64_t g_pen_dbg = 0;
static uint64_t g_touch_dbg = 0;

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void refresh_bounds(double t) {
    if (t - g_last_bounds_check > 0.5) {
        CGDirectDisplayID d = CGMainDisplayID();
        g_bounds = CGDisplayBounds(d);
        g_rotation = (int)llround(CGDisplayRotation(d));
        g_last_bounds_check = t;
    }
}

static CGPoint map_norm_to_screen(double nx, double ny) {
    if (nx < 0.0) nx = 0.0; else if (nx > 1.0) nx = 1.0;
    if (ny < 0.0) ny = 0.0; else if (ny > 1.0) ny = 1.0;
    if (g_rotation == 180) {
        nx = 1.0 - nx;
        ny = 1.0 - ny;
    }
    CGPoint pt = {
        g_bounds.origin.x + nx * g_bounds.size.width,
        g_bounds.origin.y + ny * g_bounds.size.height
    };
    return pt;
}

static double clamp01(double v) {
    if (v < 0.0) return 0.0;
    if (v > 1.0) return 1.0;
    return v;
}

static void post_mouse_event(CGEventType type, CGPoint pt, CGMouseButton btn,
                             int64_t click_state, bool is_tablet,
                             double pressure, double tilt_x, double tilt_y) {
    CGEventRef ev = CGEventCreateMouseEvent(g_event_src, type, pt, btn);
    if (!ev) return;

    if (click_state > 0) {
        CGEventSetIntegerValueField(ev, kCGMouseEventClickState, click_state);
    }

    if (is_tablet) {
        CGEventSetIntegerValueField(ev, kCGMouseEventSubtype, kCGEventMouseSubtypeTabletPoint);
        CGEventSetDoubleValueField(ev, kCGMouseEventPressure, clamp01(pressure));
        CGEventSetDoubleValueField(ev, kCGTabletEventPointPressure, clamp01(pressure));
        CGEventSetDoubleValueField(ev, kCGTabletEventTiltX, tilt_x);
        CGEventSetDoubleValueField(ev, kCGTabletEventTiltY, tilt_y);
        CGEventSetIntegerValueField(ev, kCGTabletEventPointX, (int64_t)pt.x);
        CGEventSetIntegerValueField(ev, kCGTabletEventPointY, (int64_t)pt.y);
    }

    CGEventPost(kCGHIDEventTap, ev);
    CFRelease(ev);
}

static void post_scroll_phase(int32_t dy, int32_t dx, int64_t phase) {
    CGEventRef ev = CGEventCreateScrollWheelEvent2(g_event_src, kCGScrollEventUnitPixel, 2, dy, dx, 0);
    if (!ev) return;
    CGEventSetIntegerValueField(ev, kCGScrollWheelEventIsContinuous, 1);
    CGEventSetIntegerValueField(ev, kCGScrollWheelEventScrollPhase, phase);
    CGEventPost(kCGHIDEventTap, ev);
    CFRelease(ev);
}

static void end_scroll_if_active(void) {
    if (g_scroll_active) {
        post_scroll_phase(0, 0, 4); // kCGScrollPhaseEnded
        g_scroll_active = false;
    }
}

static void dock_notify(CFStringRef notif) {
    if (!g_dock_notify) {
        g_dock_notify = (CoreDockSendNotificationFn)dlsym(RTLD_DEFAULT, "CoreDockSendNotification");
    }
    if (g_dock_notify) {
        g_dock_notify(notif, NULL);
    }
}

static void post_key_combo(CGKeyCode key, CGEventFlags flags, bool is_arrow) {
    CGEventFlags full_flags = flags;
    if (is_arrow) {
        full_flags |= (kCGEventFlagMaskSecondaryFn | kCGEventFlagMaskNumericPad);
    }

    // Send explicit modifier key-down events so macOS symbolic hotkeys & App Switcher recognize them
    CGEventRef mod_ctrl_d  = (flags & kCGEventFlagMaskControl) ? CGEventCreateKeyboardEvent(g_event_src, 59, true)  : NULL;
    CGEventRef mod_shift_d = (flags & kCGEventFlagMaskShift)   ? CGEventCreateKeyboardEvent(g_event_src, 56, true)  : NULL;
    CGEventRef mod_cmd_d   = (flags & kCGEventFlagMaskCommand) ? CGEventCreateKeyboardEvent(g_event_src, 55, true)  : NULL;
    if (mod_ctrl_d)  { CGEventSetFlags(mod_ctrl_d, flags);  CGEventPost(kCGHIDEventTap, mod_ctrl_d);  CFRelease(mod_ctrl_d); }
    if (mod_shift_d) { CGEventSetFlags(mod_shift_d, flags); CGEventPost(kCGHIDEventTap, mod_shift_d); CFRelease(mod_shift_d); }
    if (mod_cmd_d)   { CGEventSetFlags(mod_cmd_d, flags);   CGEventPost(kCGHIDEventTap, mod_cmd_d);   CFRelease(mod_cmd_d); }

    usleep(8000);

    CGEventRef down = CGEventCreateKeyboardEvent(g_event_src, key, true);
    CGEventRef up   = CGEventCreateKeyboardEvent(g_event_src, key, false);
    if (down && up) {
        CGEventSetFlags(down, full_flags);
        CGEventSetFlags(up, full_flags);
        CGEventPost(kCGHIDEventTap, down);
        usleep(12000);
        CGEventPost(kCGHIDEventTap, up);
    }
    if (down) CFRelease(down);
    if (up) CFRelease(up);

    usleep(8000);

    CGEventRef mod_cmd_u   = (flags & kCGEventFlagMaskCommand) ? CGEventCreateKeyboardEvent(g_event_src, 55, false) : NULL;
    CGEventRef mod_shift_u = (flags & kCGEventFlagMaskShift)   ? CGEventCreateKeyboardEvent(g_event_src, 56, false) : NULL;
    CGEventRef mod_ctrl_u  = (flags & kCGEventFlagMaskControl) ? CGEventCreateKeyboardEvent(g_event_src, 59, false) : NULL;
    if (mod_cmd_u)   { CGEventSetFlags(mod_cmd_u, 0);   CGEventPost(kCGHIDEventTap, mod_cmd_u);   CFRelease(mod_cmd_u); }
    if (mod_shift_u) { CGEventSetFlags(mod_shift_u, 0); CGEventPost(kCGHIDEventTap, mod_shift_u); CFRelease(mod_shift_u); }
    if (mod_ctrl_u)  { CGEventSetFlags(mod_ctrl_u, 0);  CGEventPost(kCGHIDEventTap, mod_ctrl_u);  CFRelease(mod_ctrl_u); }
}

static void toggle_flip_screen_async(void) {
    pid_t pid;
    char *argv[] = { "/Users/wisnuyumnayudhanta/WacomL13Driver/flip_screen", NULL };
    posix_spawn(&pid, argv[0], NULL, NULL, argv, environ);
}

static void compute_centroid_and_radius(const TouchSlot *pts, int count,
                                        double *out_x, double *out_y, double *out_r) {
    double sx = 0.0, sy = 0.0;
    for (int i = 0; i < count; i++) {
        sx += pts[i].x;
        sy += pts[i].y;
    }
    double cx = sx / count;
    double cy = sy / count;
    double sr = 0.0;
    for (int i = 0; i < count; i++) {
        double dx = pts[i].x - cx;
        double dy = pts[i].y - cy;
        sr += sqrt(dx * dx + dy * dy);
    }
    *out_x = cx;
    *out_y = cy;
    *out_r = sr / count;
}

static void trigger_gesture(int fingers, double dx, double dy, double dr) {
    const double swipe_thresh = 70.0;
    const double pinch_thresh = 55.0;
    const char *label = NULL;

    bool is_pinch = fabs(dr) > pinch_thresh && fabs(dr) > fabs(dx) && fabs(dr) > fabs(dy);
    bool is_horiz = fabs(dx) > swipe_thresh && fabs(dx) >= fabs(dy);
    bool is_vert  = fabs(dy) > swipe_thresh && fabs(dy) > fabs(dx);

    if (fingers >= 5) {
        if (is_pinch && dr < 0) {
            label = "5F pinch-in -> Launchpad";
            dock_notify(CFSTR("com.apple.launchpad.toggle"));
        } else if (is_pinch && dr > 0) {
            label = "5F pinch-out -> Show Desktop";
            dock_notify(CFSTR("com.apple.showdesktop.awake"));
        } else if (is_vert && dy < 0) {
            label = "5F swipe-up -> Mission Control";
            dock_notify(CFSTR("com.apple.expose.awake"));
        } else if (is_vert && dy > 0) {
            label = "5F swipe-down -> Show Desktop";
            dock_notify(CFSTR("com.apple.showdesktop.awake"));
        } else if (is_horiz) {
            label = "5F swipe-horiz -> Flip Screen (0/180)";
            toggle_flip_screen_async();
        }
    } else if (fingers == 4) {
        if (is_pinch && dr < 0) {
            label = "4F pinch-in -> Launchpad";
            dock_notify(CFSTR("com.apple.launchpad.toggle"));
        } else if (is_pinch && dr > 0) {
            label = "4F pinch-out -> Show Desktop";
            dock_notify(CFSTR("com.apple.showdesktop.awake"));
        } else if (is_vert && dy < 0) {
            label = "4F swipe-up -> Mission Control";
            dock_notify(CFSTR("com.apple.expose.awake"));
        } else if (is_vert && dy > 0) {
            label = "4F swipe-down -> Show Desktop";
            dock_notify(CFSTR("com.apple.showdesktop.awake"));
        } else if (is_horiz && dx < 0) {
            label = "4F swipe-left -> Next App";
            post_key_combo(48, kCGEventFlagMaskCommand, false); // Cmd+Tab
        } else if (is_horiz && dx > 0) {
            label = "4F swipe-right -> Prev App";
            post_key_combo(48, kCGEventFlagMaskCommand | kCGEventFlagMaskShift, false); // Cmd+Shift+Tab
        }
    } else if (fingers == 3) {
        if (is_vert && dy < 0) {
            label = "3F swipe-up -> Mission Control";
            dock_notify(CFSTR("com.apple.expose.awake"));
        } else if (is_vert && dy > 0) {
            label = "3F swipe-down -> App Expose";
            dock_notify(CFSTR("com.apple.expose.front.awake"));
        } else if (is_horiz && dx < 0) {
            label = "3F swipe-left -> Next Space";
            post_key_combo(124, kCGEventFlagMaskControl, true); // Ctrl+Right
        } else if (is_horiz && dx > 0) {
            label = "3F swipe-right -> Prev Space";
            post_key_combo(123, kCGEventFlagMaskControl, true); // Ctrl+Left
        }
    }

    if (label) {
        g_gesture_fired = true;
        printf("[GESTURE] %s (dx=%.1f dy=%.1f dr=%.1f)\n", label, dx, dy, dr);
        fflush(stdout);
    }
}

static void release_all_buttons(void) {
    if (g_pen_tip_down) {
        post_mouse_event(kCGEventLeftMouseUp, g_pen_last_pt, kCGMouseButtonLeft, 1, true, 0.0, 0.0, 0.0);
        g_pen_tip_down = false;
    }
    if (g_pen_barrel_down) {
        post_mouse_event(kCGEventRightMouseUp, g_pen_last_pt, kCGMouseButtonRight, 1, true, 0.0, 0.0, 0.0);
        g_pen_barrel_down = false;
    }
    if (g_touch_down) {
        post_mouse_event(kCGEventLeftMouseUp, g_touch_last_pt, kCGMouseButtonLeft, 1, false, 0.0, 0.0, 0.0);
        g_touch_down = false;
    }
}

static int64_t next_click_state(double t, CGPoint pt) {
    double dx = pt.x - g_last_click_pt.x;
    double dy = pt.y - g_last_click_pt.y;
    if ((t - g_last_click_time) <= 0.45 && (dx * dx + dy * dy) <= (16.0 * 16.0)) {
        g_click_count = (g_click_count < 3) ? (g_click_count + 1) : 1;
    } else {
        g_click_count = 1;
    }
    g_last_click_time = t;
    g_last_click_pt = pt;
    return (int64_t)g_click_count;
}

static void handle_pen_report(const uint8_t *buf, CFIndex len, double t) {
    // Report ID 0x06:
    // [0] reportID (0x06)
    // [1] flags: bit0=TipSwitch, bit1=BarrelSwitch, bit2=Eraser, bit3=Invert, bit4=SecondaryBarrel, bit5=InRange
    // [2..3] X (uint16 LE, 0..29376)
    // [4..5] Y (uint16 LE, 0..16524)
    // [6..7] TipPressure (uint16 LE, 0..4095)
    // [16] X_Tilt (int8, -90..90) if len >= 18
    // [17] Y_Tilt (int8, -90..90) if len >= 18
    if (len < 8) return;

    uint8_t flags = buf[1];
    bool tip      = (flags & 0x01) != 0;
    bool barrel   = (flags & 0x02) != 0;
    bool in_range = (flags & 0x20) != 0;

    uint16_t raw_x = (uint16_t)(buf[2] | (buf[3] << 8));
    uint16_t raw_y = (uint16_t)(buf[4] | (buf[5] << 8));
    uint16_t raw_p = (uint16_t)(buf[6] | (buf[7] << 8));

    double tilt_x = 0.0, tilt_y = 0.0;
    if (len >= 18) {
        tilt_x = (double)((int8_t)buf[16]) / 90.0;
        tilt_y = (double)((int8_t)buf[17]) / 90.0;
    }

    // Some pens also indicate contact cleanly via pressure > small threshold
    bool effective_tip = tip || (in_range && raw_p > 15);
    double pressure = (double)raw_p / PEN_MAX_P;

    CGPoint pt = map_norm_to_screen((double)raw_x / PEN_MAX_X, (double)raw_y / PEN_MAX_Y);

    if (g_debug && ((g_pen_dbg++ % 15 == 0) || tip != g_pen_tip_down || barrel != g_pen_barrel_down)) {
        printf("[PEN] len=%ld flags=0x%02x inRange=%d tip=%d barrel=%d raw=(%u,%u) p=%u -> (%.1f,%.1f)\n",
               (long)len, flags, in_range, effective_tip, barrel, raw_x, raw_y, raw_p, pt.x, pt.y);
        fflush(stdout);
    }

    if (!in_range && !effective_tip) {
        if (g_pen_tip_down) {
            post_mouse_event(kCGEventLeftMouseUp, g_pen_last_pt, kCGMouseButtonLeft, 1, true, 0.0, tilt_x, tilt_y);
            g_pen_tip_down = false;
        }
        if (g_pen_barrel_down) {
            post_mouse_event(kCGEventRightMouseUp, g_pen_last_pt, kCGMouseButtonRight, 1, true, 0.0, tilt_x, tilt_y);
            g_pen_barrel_down = false;
        }
        g_pen_in_range = false;
        return;
    }

    // Palm rejection: cancel any active finger touch when pen enters range
    if (g_touch_down) {
        post_mouse_event(kCGEventLeftMouseUp, g_touch_last_pt, kCGMouseButtonLeft, 1, false, 0.0, 0.0, 0.0);
        g_touch_down = false;
    }
    g_touch_pending = false;
    g_scroll_active = false;
    g_gesture_active = false;
    g_gesture_fired = false;
    g_gesture_peak_fingers = 0;
    g_gesture_last_count = 0;

    g_pen_in_range = true;
    g_pen_last_seen = t;
    g_pen_last_pt = pt;

    // Handle side button (right-click)
    if (barrel && !g_pen_barrel_down) {
        if (g_pen_tip_down) {
            post_mouse_event(kCGEventLeftMouseUp, pt, kCGMouseButtonLeft, 1, true, 0.0, tilt_x, tilt_y);
            g_pen_tip_down = false;
        }
        post_mouse_event(kCGEventRightMouseDown, pt, kCGMouseButtonRight, 1, true, pressure, tilt_x, tilt_y);
        g_pen_barrel_down = true;
        return;
    } else if (!barrel && g_pen_barrel_down) {
        post_mouse_event(kCGEventRightMouseUp, pt, kCGMouseButtonRight, 1, true, 0.0, tilt_x, tilt_y);
        g_pen_barrel_down = false;
        return;
    }

    if (g_pen_barrel_down) {
        post_mouse_event(kCGEventRightMouseDragged, pt, kCGMouseButtonRight, 1, true, pressure, tilt_x, tilt_y);
        return;
    }

    // Handle pen tip (left-click + drag)
    if (effective_tip && !g_pen_tip_down) {
        int64_t cs = next_click_state(t, pt);
        post_mouse_event(kCGEventLeftMouseDown, pt, kCGMouseButtonLeft, cs, true, pressure, tilt_x, tilt_y);
        g_pen_tip_down = true;
    } else if (effective_tip && g_pen_tip_down) {
        post_mouse_event(kCGEventLeftMouseDragged, pt, kCGMouseButtonLeft, g_click_count, true, pressure, tilt_x, tilt_y);
    } else if (!effective_tip && g_pen_tip_down) {
        post_mouse_event(kCGEventLeftMouseUp, pt, kCGMouseButtonLeft, g_click_count, true, 0.0, tilt_x, tilt_y);
        g_pen_tip_down = false;
    } else {
        post_mouse_event(kCGEventMouseMoved, pt, kCGMouseButtonLeft, 0, true, 0.0, tilt_x, tilt_y);
    }
}

static void handle_touch_report(const uint8_t *buf, CFIndex len, double t) {
    // Verified live on 056a:51f6:
    // [0] reportID (0x0c)
    // [1] padding (0x00)
    // [2] contact count
    // [3 + i*7] slot i (7 bytes each, up to 5 slots in len=40):
    //   +0: flags (bit0 = TipSwitch, bit2 = Confidence)
    //   +1..2: ContactID (uint16 LE)
    //   +3..4: X (uint16 LE, 0..11752)
    //   +5..6: Y (uint16 LE, 0..6608)
    if (len < 10) return;

    // Palm rejection while pen is active (plus 250ms grace window)
    if (g_pen_in_range || (t - g_pen_last_seen) < 0.25) {
        if (g_touch_down) {
            post_mouse_event(kCGEventLeftMouseUp, g_touch_last_pt, kCGMouseButtonLeft, 1, false, 0.0, 0.0, 0.0);
            g_touch_down = false;
        }
        g_scroll_active = false;
        return;
    }

    int max_slots = (int)((len - 3) / 7);
    if (max_slots > 5) max_slots = 5;

    TouchSlot active[5];
    int active_count = 0;

    for (int i = 0; i < max_slots; i++) {
        const uint8_t *s = buf + 3 + (i * 7);
        uint8_t flags = s[0];
        bool tip = (flags & 0x01) != 0;
        bool conf = (flags & 0x04) != 0;
        if (!tip || !conf) continue;

        uint16_t cid = (uint16_t)(s[1] | (s[2] << 8));
        uint16_t rx  = (uint16_t)(s[3] | (s[4] << 8));
        uint16_t ry  = (uint16_t)(s[5] | (s[6] << 8));

        CGPoint pt = map_norm_to_screen((double)rx / TOUCH_MAX_X, (double)ry / TOUCH_MAX_Y);
        active[active_count].tip_down = true;
        active[active_count].id = cid;
        active[active_count].x = pt.x;
        active[active_count].y = pt.y;
        active_count++;
    }

    if (g_debug && ((g_touch_dbg++ % 15 == 0) || (active_count > 0) != g_touch_down)) {
        printf("[TOUCH] reported=%u active=%d", buf[2], active_count);
        if (active_count > 0) {
            printf(" p0=(%.1f,%.1f id=%u)", active[0].x, active[0].y, active[0].id);
        }
        printf("\n");
        fflush(stdout);
    }

    // Reset gesture lock only when all fingers lift
    if (active_count == 0) {
        g_gesture_active = false;
        g_gesture_fired = false;
        g_gesture_peak_fingers = 0;
        g_gesture_last_count = 0;
        end_scroll_if_active();
        if (g_touch_pending) {
            // Quick single-finger tap (< 95ms): fire clean tap click on release
            g_touch_pending = false;
            post_mouse_event(kCGEventMouseMoved, g_touch_pending_pt, kCGMouseButtonLeft, 0, false, 0.0, 0.0, 0.0);
            int64_t cs = next_click_state(t, g_touch_pending_pt);
            post_mouse_event(kCGEventLeftMouseDown, g_touch_pending_pt, kCGMouseButtonLeft, cs, false, 0.0, 0.0, 0.0);
            post_mouse_event(kCGEventLeftMouseUp, g_touch_pending_pt, kCGMouseButtonLeft, cs, false, 0.0, 0.0, 0.0);
        } else if (g_touch_down) {
            post_mouse_event(kCGEventLeftMouseUp, g_touch_last_pt, kCGMouseButtonLeft, g_click_count, false, 0.0, 0.0, 0.0);
            g_touch_down = false;
        }
        return;
    }

    // 3 / 4 / 5 fingers -> macOS gestures (Mission Control, Spaces, Expose, Apps, Launchpad, Show Desktop)
    if (active_count >= 3 || g_gesture_active) {
        g_touch_pending = false;
        if (g_touch_down) {
            post_mouse_event(kCGEventLeftMouseUp, g_touch_last_pt, kCGMouseButtonLeft, 1, false, 0.0, 0.0, 0.0);
            g_touch_down = false;
        }
        end_scroll_if_active();

        if (active_count >= 3 && !g_gesture_fired) {
            double cx = 0.0, cy = 0.0, cr = 0.0;
            compute_centroid_and_radius(active, active_count, &cx, &cy, &cr);

            if (!g_gesture_active || active_count != g_gesture_last_count) {
                // Re-anchor baseline when finger count stabilizes/changes so centroid doesn't jump
                g_gesture_active = true;
                g_gesture_last_count = active_count;
                if (active_count > g_gesture_peak_fingers) g_gesture_peak_fingers = active_count;
                g_gesture_start_x = cx;
                g_gesture_start_y = cy;
                g_gesture_start_r = cr;
            } else {
                double dx = cx - g_gesture_start_x;
                double dy = cy - g_gesture_start_y;
                double dr = cr - g_gesture_start_r;
                trigger_gesture(g_gesture_peak_fingers, dx, dy, dr);
            }
        }
        return;
    }

    // 2 fingers -> smooth continuous pixel scroll with phase (native Launchpad/Spaces paging)
    if (active_count == 2) {
        // Cancel pending 1-finger tap so Launchpad/background doesn't receive a stray click!
        g_touch_pending = false;
        if (g_touch_down) {
            post_mouse_event(kCGEventLeftMouseUp, g_touch_last_pt, kCGMouseButtonLeft, 1, false, 0.0, 0.0, 0.0);
            g_touch_down = false;
        }
        double mx = 0.5 * (active[0].x + active[1].x);
        double my = 0.5 * (active[0].y + active[1].y);
        if (!g_scroll_active) {
            g_scroll_active = true;
            g_scroll_last_x = mx;
            g_scroll_last_y = my;
            post_scroll_phase(0, 0, 1); // kCGScrollPhaseBegan
        } else {
            int32_t dx = (int32_t)lround((mx - g_scroll_last_x) * 2.0);
            int32_t dy = (int32_t)lround((my - g_scroll_last_y) * 2.0);
            if (dx != 0 || dy != 0) {
                post_scroll_phase(dy, dx, 2); // kCGScrollPhaseChanged
            }
            g_scroll_last_x = mx;
            g_scroll_last_y = my;
        }
        return;
    } else {
        end_scroll_if_active();
    }

    // 1 finger -> click & drag (with 55ms delay so 2/3/4/5-finger gestures don't trigger stray clicks)
    if (active_count == 1) {
        CGPoint pt = { active[0].x, active[0].y };
        if (!g_touch_down) {
            if (!g_touch_pending) {
                g_touch_pending = true;
                g_touch_pending_time = t;
                g_touch_pending_pt = pt;
                g_touch_primary_id = active[0].id;
                g_touch_last_pt = pt;
                return;
            }
            double ddx = pt.x - g_touch_pending_pt.x;
            double ddy = pt.y - g_touch_pending_pt.y;
            bool moved = (ddx * ddx + ddy * ddy) >= (TOUCH_DRAG_COMMIT_PX * TOUCH_DRAG_COMMIT_PX);
            if ((t - g_touch_pending_time) >= TOUCH_CLICK_DELAY_SEC || moved) {
                g_touch_pending = false;
                g_touch_last_pt = pt;
                // Move first so hover targets (tabs, buttons) receive enter before click
                post_mouse_event(kCGEventMouseMoved, g_touch_pending_pt, kCGMouseButtonLeft, 0, false, 0.0, 0.0, 0.0);
                int64_t cs = next_click_state(t, g_touch_pending_pt);
                post_mouse_event(kCGEventLeftMouseDown, g_touch_pending_pt, kCGMouseButtonLeft, cs, false, 0.0, 0.0, 0.0);
                g_touch_down = true;
                if (moved) {
                    post_mouse_event(kCGEventLeftMouseDragged, pt, kCGMouseButtonLeft, cs, false, 0.0, 0.0, 0.0);
                }
            }
        } else {
            g_touch_last_pt = pt;
            post_mouse_event(kCGEventLeftMouseDragged, pt, kCGMouseButtonLeft, g_click_count, false, 0.0, 0.0, 0.0);
        }
    }
}

static void on_report(void *ctx, IOReturn result, void *sender,
                      IOHIDReportType type, uint32_t reportID,
                      uint8_t *report, CFIndex reportLength) {
    (void)ctx; (void)sender; (void)type;
    if (result != kIOReturnSuccess || reportLength <= 0) return;

    double t = now_sec();
    refresh_bounds(t);

    if (reportID == 0x06) {
        handle_pen_report(report, reportLength, t);
    } else if (reportID == 0x0c) {
        handle_touch_report(report, reportLength, t);
    }
}

static void on_match(void *ctx, IOReturn result, void *sender, IOHIDDeviceRef device) {
    (void)ctx; (void)result; (void)sender;
    CFStringRef prod = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDProductKey));
    char name[256] = "(unknown)";
    if (prod) CFStringGetCString(prod, name, sizeof(name), kCFStringEncodingUTF8);
    printf("Connected: %s (0x%04x:0x%04x), display=%.0fx%.0f, seize=%d\n",
           name, WACOM_VID, WACOM_PID, g_bounds.size.width, g_bounds.size.height, g_seize);
    fflush(stdout);

    static uint8_t buffer[256];
    IOHIDDeviceRegisterInputReportCallback(device, buffer, sizeof(buffer), on_report, NULL);
}

static void on_remove(void *ctx, IOReturn result, void *sender, IOHIDDeviceRef device) {
    (void)ctx; (void)result; (void)sender; (void)device;
    release_all_buttons();
    printf("Device disconnected; waiting for reconnect...\n");
    fflush(stdout);
}

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
    if (g_runloop) CFRunLoopStop(g_runloop);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--debug") == 0) g_debug = 1;
        else if (strcmp(argv[i], "--no-seize") == 0) g_seize = 0;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    g_bounds = CGDisplayBounds(CGMainDisplayID());
    g_last_bounds_check = now_sec();
    g_event_src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    g_runloop = CFRunLoopGetCurrent();

    IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    int vid = WACOM_VID, pid = WACOM_PID;
    CFNumberRef vidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &vid);
    CFNumberRef pidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &pid);
    const void *keys[] = { CFSTR(kIOHIDVendorIDKey), CFSTR(kIOHIDProductIDKey) };
    const void *vals[] = { vidNum, pidNum };
    CFDictionaryRef match = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    IOHIDManagerSetDeviceMatching(mgr, match);
    IOHIDManagerRegisterDeviceMatchingCallback(mgr, on_match, NULL);
    IOHIDManagerRegisterDeviceRemovalCallback(mgr, on_remove, NULL);
    IOHIDManagerScheduleWithRunLoop(mgr, g_runloop, kCFRunLoopDefaultMode);

    IOOptionBits opts = g_seize ? kIOHIDOptionsTypeSeizeDevice : kIOHIDOptionsTypeNone;
    IOReturn r = IOHIDManagerOpen(mgr, opts);
    if (r != kIOReturnSuccess) {
        fprintf(stderr, "IOHIDManagerOpen(opts=%u) failed: 0x%x\n", (unsigned)opts, r);
        if (r == (IOReturn)0xe00002e2) {
            fprintf(stderr, "Grant Input Monitoring to this binary / Terminal in System Settings.\n");
        } else if (g_seize) {
            fprintf(stderr, "Retrying without seize...\n");
            g_seize = 0;
            r = IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone);
        }
        if (r != kIOReturnSuccess) return 1;
    }

    printf("Wacom L13 Driver running (Ctrl+C to stop)...\n");
    fflush(stdout);

    CFRunLoopRun();

    release_all_buttons();
    CFRelease(match);
    CFRelease(vidNum);
    CFRelease(pidNum);
    IOHIDManagerClose(mgr, g_seize ? kIOHIDOptionsTypeSeizeDevice : kIOHIDOptionsTypeNone);
    CFRelease(mgr);
    if (g_event_src) CFRelease(g_event_src);
    printf("Stopped cleanly.\n");
    return 0;
}

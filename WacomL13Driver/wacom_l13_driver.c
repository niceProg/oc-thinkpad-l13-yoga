#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <signal.h>
#include <time.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/hid/IOHIDManager.h>
#include <CoreGraphics/CoreGraphics.h>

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

// Screen bounds (refreshed periodically in case resolution/rotation changes)
static CGRect g_bounds = { {0, 0}, {1920, 1080} };
static double g_last_bounds_check = 0;

// Pen state
static bool g_pen_in_range = false;
static bool g_pen_tip_down = false;
static bool g_pen_barrel_down = false;
static double g_pen_last_seen = 0;
static CGPoint g_pen_last_pt = {0, 0};

// Touch state
static bool g_touch_down = false;
static uint16_t g_touch_primary_id = 0;
static CGPoint g_touch_last_pt = {0, 0};
static int g_click_count = 0;
static double g_last_click_time = 0;
static CGPoint g_last_click_pt = {0, 0};

// 2-finger scroll state
static bool g_scroll_active = false;
static double g_scroll_last_x = 0;
static double g_scroll_last_y = 0;

// Rate-limited debug counters
static uint64_t g_pen_dbg = 0;
static uint64_t g_touch_dbg = 0;

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void refresh_bounds(double t) {
    if (t - g_last_bounds_check > 1.0) {
        g_bounds = CGDisplayBounds(CGMainDisplayID());
        g_last_bounds_check = t;
    }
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

static void post_scroll(int32_t dy, int32_t dx) {
    CGEventRef ev = CGEventCreateScrollWheelEvent2(g_event_src, kCGScrollEventUnitPixel, 2, dy, dx, 0);
    if (!ev) return;
    CGEventPost(kCGHIDEventTap, ev);
    CFRelease(ev);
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

    CGPoint pt = {
        g_bounds.origin.x + clamp01((double)raw_x / PEN_MAX_X) * g_bounds.size.width,
        g_bounds.origin.y + clamp01((double)raw_y / PEN_MAX_Y) * g_bounds.size.height
    };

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
    g_scroll_active = false;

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

        active[active_count].tip_down = true;
        active[active_count].id = cid;
        active[active_count].x = g_bounds.origin.x + clamp01((double)rx / TOUCH_MAX_X) * g_bounds.size.width;
        active[active_count].y = g_bounds.origin.y + clamp01((double)ry / TOUCH_MAX_Y) * g_bounds.size.height;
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

    // 2 fingers -> smooth pixel scroll
    if (active_count >= 2) {
        if (g_touch_down) {
            post_mouse_event(kCGEventLeftMouseUp, g_touch_last_pt, kCGMouseButtonLeft, 1, false, 0.0, 0.0, 0.0);
            g_touch_down = false;
        }
        double mx = 0.5 * (active[0].x + active[1].x);
        double my = 0.5 * (active[0].y + active[1].y);
        if (g_scroll_active) {
            int32_t dx = (int32_t)lround((mx - g_scroll_last_x) * 1.5);
            int32_t dy = (int32_t)lround((my - g_scroll_last_y) * 1.5);
            if (dx != 0 || dy != 0) {
                post_scroll(dy, dx);
            }
        }
        g_scroll_active = true;
        g_scroll_last_x = mx;
        g_scroll_last_y = my;
        return;
    } else {
        g_scroll_active = false;
    }

    // 1 finger -> click & drag
    if (active_count == 1) {
        CGPoint pt = { active[0].x, active[0].y };
        if (!g_touch_down) {
            g_touch_primary_id = active[0].id;
            g_touch_last_pt = pt;
            // Move first so hover targets (tabs, buttons) receive enter before click
            post_mouse_event(kCGEventMouseMoved, pt, kCGMouseButtonLeft, 0, false, 0.0, 0.0, 0.0);
            int64_t cs = next_click_state(t, pt);
            post_mouse_event(kCGEventLeftMouseDown, pt, kCGMouseButtonLeft, cs, false, 0.0, 0.0, 0.0);
            g_touch_down = true;
        } else {
            g_touch_last_pt = pt;
            post_mouse_event(kCGEventLeftMouseDragged, pt, kCGMouseButtonLeft, g_click_count, false, 0.0, 0.0, 0.0);
        }
    } else {
        if (g_touch_down) {
            post_mouse_event(kCGEventLeftMouseUp, g_touch_last_pt, kCGMouseButtonLeft, g_click_count, false, 0.0, 0.0, 0.0);
            g_touch_down = false;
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

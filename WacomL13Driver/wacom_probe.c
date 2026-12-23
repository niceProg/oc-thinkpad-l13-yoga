#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/hid/IOHIDManager.h>
#include <CoreGraphics/CoreGraphics.h>

static uint64_t g_count = 0;

static void print_hex(const uint8_t *buf, CFIndex len) {
    for (CFIndex i = 0; i < len; i++) {
        printf("%02x ", buf[i]);
    }
}

static void on_report(void *ctx, IOReturn result, void *sender,
                      IOHIDReportType type, uint32_t reportID,
                      uint8_t *report, CFIndex reportLength) {
    (void)ctx;
    (void)sender;
    if (result != kIOReturnSuccess) {
        printf("[ERR] result=0x%x id=0x%02x len=%ld\n", result, reportID, (long)reportLength);
        return;
    }
    g_count++;
    if (g_count <= 120 || (g_count % 25 == 0)) {
        printf("[%llu] id=0x%02x len=%ld: ", (unsigned long long)g_count, reportID, (long)reportLength);
        print_hex(report, reportLength);
        printf("\n");
        fflush(stdout);
    }
}

static void try_get_feat(IOHIDDeviceRef device, uint32_t rid, const char *label) {
    uint8_t feat[260];
    memset(feat, 0, sizeof(feat));
    feat[0] = (uint8_t)rid;
    CFIndex featLen = sizeof(feat);
    IOReturn r = IOHIDDeviceGetReport(device, kIOHIDReportTypeFeature, rid, feat, &featLen);
    if (r == kIOReturnSuccess) {
        printf("Feature 0x%02x (%s) len=%ld: ", rid, label, (long)featLen);
        print_hex(feat, featLen < 32 ? featLen : 32);
        printf("\n");
    } else {
        printf("Feature 0x%02x (%s) failed: 0x%x\n", rid, label, r);
    }
}

static void on_match(void *ctx, IOReturn result, void *sender, IOHIDDeviceRef device) {
    (void)ctx; (void)result; (void)sender;
    CFStringRef prod = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDProductKey));
    char name[256] = "(unknown)";
    if (prod) CFStringGetCString(prod, name, sizeof(name), kCFStringEncodingUTF8);
    printf("Matched HID device: %s\n", name);

    try_get_feat(device, 0x0e, "DeviceMode");
    try_get_feat(device, 0x0a, "ContactCountMax");
    try_get_feat(device, 0x02, "WacomMode02");
    try_get_feat(device, 0x04, "WacomInfo04");

    // Also check if --set-mode is requested via ctx
    int set_mode = *(int *)ctx;
    if (set_mode) {
        // Standard HID Digitizer DeviceMode report: {0x0e, 0x02 (Multi-input/HID), 0x00}
        uint8_t mode_rep[3] = {0x0e, 0x02, 0x00};
        IOReturn sr = IOHIDDeviceSetReport(device, kIOHIDReportTypeFeature, 0x0e, mode_rep, 3);
        printf("Set Feature 0x0e {0e, 02, 00} => 0x%x\n", sr);
        try_get_feat(device, 0x0e, "DeviceMode after set");
    }

    static uint8_t buffer[256];
    IOHIDDeviceRegisterInputReportCallback(device, buffer, sizeof(buffer), on_report, NULL);
    printf("Listening for raw reports...\n");
    fflush(stdout);
}

static void on_timer(CFRunLoopTimerRef timer, void *info) {
    (void)timer; (void)info;
    printf("\nDone. Total reports received: %llu\n", (unsigned long long)g_count);
    CFRunLoopStop(CFRunLoopGetCurrent());
}

int main(int argc, char **argv) {
    int seconds = 15;
    int seize = 0;
    int set_mode = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--seize") == 0) seize = 1;
        else if (strcmp(argv[i], "--set-mode") == 0) set_mode = 1;
        else seconds = atoi(argv[i]);
    }
    if (seconds < 1) seconds = 15;

    CGRect bounds = CGDisplayBounds(CGMainDisplayID());
    printf("Main display bounds: %.0fx%.0f\n", bounds.size.width, bounds.size.height);

    IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    int vid = 0x056a, pid = 0x51f6;
    CFNumberRef vidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &vid);
    CFNumberRef pidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &pid);
    const void *keys[] = { CFSTR(kIOHIDVendorIDKey), CFSTR(kIOHIDProductIDKey) };
    const void *vals[] = { vidNum, pidNum };
    CFDictionaryRef match = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    IOHIDManagerSetDeviceMatching(mgr, match);
    IOHIDManagerRegisterDeviceMatchingCallback(mgr, on_match, &set_mode);
    IOHIDManagerScheduleWithRunLoop(mgr, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);

    IOOptionBits opts = seize ? kIOHIDOptionsTypeSeizeDevice : kIOHIDOptionsTypeNone;
    IOReturn r = IOHIDManagerOpen(mgr, opts);
    printf("IOHIDManagerOpen(opts=%u) => 0x%x\n", (unsigned)opts, r);
    if (r == (IOReturn)0xe00002e2) {
        printf("Permission denied! Grant Input Monitoring to Terminal.\n");
        return 1;
    }

    CFRunLoopTimerRef t = CFRunLoopTimerCreate(kCFAllocatorDefault,
                                               CFAbsoluteTimeGetCurrent() + seconds,
                                               0, 0, 0, on_timer, NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), t, kCFRunLoopDefaultMode);
    CFRunLoopRun();

    CFRelease(t);
    CFRelease(match);
    CFRelease(vidNum);
    CFRelease(pidNum);
    IOHIDManagerClose(mgr, opts);
    CFRelease(mgr);
    return 0;
}

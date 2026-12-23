#include <stdio.h>
#include <string.h>
#include <math.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOGraphicsTypes.h>

#ifndef kIOFBSetTransform
#define kIOFBSetTransform 0x00000400
#endif

static io_service_t get_main_fb_service(CGDirectDisplayID display) {
    // On Intel macOS framebuffers (AppleIntelFramebuffer@0), IOServiceMatching matches the active internal panel
    io_iterator_t iter = 0;
    CFMutableDictionaryRef matching = IOServiceMatching("AppleIntelFramebuffer");
    if (!matching) matching = IOServiceMatching("IOFramebuffer");
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) != kIOReturnSuccess) {
        return 0;
    }

    io_service_t service = 0;
    io_service_t found = 0;
    int target_index = (int)CGDisplayUnitNumber(display);
    while ((service = IOIteratorNext(iter)) != 0) {
        CFNumberRef idx = IORegistryEntryCreateCFProperty(service, CFSTR("IOFramebufferOpenGLIndex"), kCFAllocatorDefault, 0);
        int val = -1;
        if (idx) {
            CFNumberGetValue(idx, kCFNumberIntType, &val);
            CFRelease(idx);
        }
        if (val == target_index) {
            found = service;
            break;
        }
        if (!found && val == 0) {
            found = service;
        } else {
            IOObjectRelease(service);
        }
    }
    IOObjectRelease(iter);
    return found;
}

int main(int argc, char **argv) {
    CGDirectDisplayID main_id = CGMainDisplayID();
    int cur = (int)llround(CGDisplayRotation(main_id));

    if (argc >= 2 && strcmp(argv[1], "status") == 0) {
        printf("rotation=%d\n", cur);
        return 0;
    }

    int target = (cur == 180) ? 0 : 180;
    if (argc >= 2) {
        if (strcmp(argv[1], "normal") == 0 || strcmp(argv[1], "0") == 0) target = 0;
        else if (strcmp(argv[1], "flip") == 0 || strcmp(argv[1], "180") == 0) target = 180;
    }

    io_service_t fb = get_main_fb_service(main_id);
    if (!fb) {
        fprintf(stderr, "Could not find Intel framebuffer service.\n");
        return 1;
    }

    uint32_t rot_flag = (target == 180) ? kIOScaleRotate180 : kIOScaleRotate0;
    uint32_t options  = (uint32_t)(kIOFBSetTransform | (rot_flag << 16));
    IOReturn r = IOServiceRequestProbe(fb, options);
    IOObjectRelease(fb);

    if (r != kIOReturnSuccess) {
        fprintf(stderr, "Flip to %d deg failed (IOServiceRequestProbe returned 0x%x).\n", target, r);
        return 1;
    }

    printf("Screen flipped: %d -> %d deg\n", cur, target);
    return 0;
}

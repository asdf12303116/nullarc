// User-session brightness for PhxAMDFB. Build with the installer in tools/launchd.
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

// Use the same DisplayServices path as tools/iosurf/dsbright.c and Control Center.
static int (*getBrightness)(CGDirectDisplayID, float *);
static int (*setBrightness)(CGDirectDisplayID, float);

static CGDirectDisplayID internalPanel(void) {
    CGDirectDisplayID displays[8];
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(8, displays, &count) != kCGErrorSuccess) return 0;
    for (uint32_t i = 0; i < count; i++) {
        if (CGDisplayIsBuiltin(displays[i])) return displays[i];
    }
    return 0;
}

// Use the driver only to detect changes. A fade, a mode switch and the stale
// 'brightness' parameter are all unsuitable sources for a saved slider value.
static int panelLevel(bool initialCapture) {
    io_service_t fb = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxAMDFB"));
    if (!fb) return -1;
    id diag = CFBridgingRelease(IORegistryEntryCreateCFProperty(
        fb, CFSTR("PhxFBBacklightDiag"), kCFAllocatorDefault, 0));
    IOObjectRelease(fb);
    int user, active, power, dim;
    if (![diag isKindOfClass:NSString.class] ||
        sscanf([diag UTF8String], "user=%d active=%d pwr=%d dim=%d", &user, &active, &power, &dim) != 4 ||
        user < 1 || user > 1024) return -1;
    if (initialCapture && !power && user > 1) return user;
    return power && !dim && active == user ? user : -1;
}

static bool valid(float level) {
    return isfinite(level) && level > 0 && level <= 1;
}

static int run(NSString *path, NSString *boot) {
    NSDictionary *state = [NSDictionary dictionaryWithContentsOfFile:path];
    float saved = [state[@"level"] isKindOfClass:NSNumber.class] ? [state[@"level"] floatValue] : 0;
    bool pending = valid(saved) && ![boot isEqual:state[@"boot"]];
    unsigned attempts = 0;
    int previous = -1;
    for (;; sleep(2)) {
        @autoreleasepool {
            struct stat console;
            if (stat("/dev/console", &console) || console.st_uid != getuid()) continue;
            CGDirectDisplayID panel = internalPanel();
            const bool capture = !valid(saved);
            if (!panel || (!capture && (!CGDisplayIsActive(panel) || CGDisplayIsAsleep(panel)))) {
                previous = -1;
                continue;
            }
            int current = panelLevel(capture);
            // Require two matching samples. Avoid probing CoreBrightness on every tick.
            if (previous != current) {
                previous = current;
                continue;
            }
            if (current < 1 || (!pending && !capture && current == lroundf(saved * 1024))) continue;
            float value = 0;
            if (getBrightness(panel, &value) || !valid(value) || lroundf(value * 1024) != current) continue;

            // Firmware hands the panel over at full brightness. Respect a user
            // adjustment or a native restore that got here before the agent.
            if (pending && current == 1024 && lroundf(saved * 1024) != 1024) {
                if (attempts >= 3 || !CGDisplayIsActive(panel) || CGDisplayIsAsleep(panel)) continue;
                attempts++;
                int rc = setBrightness(panel, saved);
                fprintf(stderr, "restore %.6f, result %d\n", saved, rc);
                previous = -1;
                // Confirm via both the slider and driver on the next stable sample.
                continue;
            }
            NSDictionary *record = @{@"level": @(value), @"boot": boot};
            if (![record writeToFile:path atomically:YES]) {
                fprintf(stderr, "Cannot save brightness\n");
                return 1;
            }
            saved = value;
            pending = false;
            fprintf(stderr, "saved %.6f (%d/1024)\n", saved, current);
        }
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 2 || geteuid() == 0) return 2;
        char session[64] = {};
        size_t size = sizeof session;
        if (sysctlbyname("kern.bootsessionuuid", session, &size, NULL, 0) || !session[0]) return 1;
        void *ds = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_NOW);
        if (!ds) return 1;
        getBrightness = dlsym(ds, "DisplayServicesGetBrightness");
        setBrightness = dlsym(ds, "DisplayServicesSetBrightness");
        if (!getBrightness || !setBrightness) return 1;
        return run(@(argv[1]), @(session));
    }
}

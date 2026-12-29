/* SPDX-License-Identifier: MIT */

/* LaunchServices helpers for launchd_startx: locate an app and launch or reuse it. */

#import <AppKit/AppKit.h>
#import <CoreServices/CoreServices.h>

#include "lsx_launch.h"

NS_ASSUME_NONNULL_BEGIN

static NSString *_Nullable canonical(NSURL *url)
{
    return url.URLByResolvingSymlinksInPath.URLByStandardizingPath.path;
}

bool lsx_is_bundle(NSString *path)
{
    @autoreleasepool {
        NSURL *url = [NSURL fileURLWithPath:path isDirectory:YES];
        CFBundleRef bundle = CFBundleCreate(kCFAllocatorDefault, (__bridge CFURLRef)url);

        if (bundle == NULL) {
            return false;
        }
        /* CFBundleCreate succeeds on plain directories; real apps have a bundle identifier. */
        bool is_app = CFBundleGetIdentifier(bundle) != NULL;
        CFRelease(bundle);
        return is_app;
    }
}

int lsx_app_launch_protocol(NSString *path)
{
    @autoreleasepool {
        NSURL *url = [NSURL fileURLWithPath:path isDirectory:YES];
        CFBundleRef bundle = CFBundleCreate(kCFAllocatorDefault, (__bridge CFURLRef)url);
        int result = 0;

        if (bundle == NULL) {
            return 0;
        }
        CFTypeRef v = CFBundleGetValueForInfoDictionaryKey(bundle, CFSTR(XQI_APP_PROTOCOL_KEY));
        if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID() && !CFNumberGetValue(v, kCFNumberIntType, &result)) {
            result = 0;
        }
        CFRelease(bundle);
        return result;
    }
}

NSString *_Nullable lsx_find_app(NSString *identifier)
{
    @autoreleasepool {
        /* Before 10.15 the order of the list is undefined. Prefer the standard XQuartz location if listed. */
        NSArray<NSURL *> *urls = nil;
        NSString *result = nil;

        if (@available(macOS 12.0, *)) {
            urls = [NSWorkspace.sharedWorkspace URLsForApplicationsWithBundleIdentifier:identifier];
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            urls = CFBridgingRelease(LSCopyApplicationURLsForBundleIdentifier((__bridge CFStringRef)identifier, NULL));
#pragma clang diagnostic pop
        }
        if (urls.count == 0) {
            return nil;
        }
        if (@available(macOS 10.15, *)) {
            /* The first element is the best match. */
        } else {
            for (NSURL *url in urls) {
                if ([canonical(url) isEqualToString:@"/Applications/Utilities/XQuartz.app"]) {
                    result = canonical(url);
                    break;
                }
            }
        }
        if (result == nil) {
            result = canonical(urls[0]);
        }
        return result;
    }
}

static pid_t running_pid(NSURL *app)
{
    NSString *want = canonical(app);

    for (NSRunningApplication *r in NSWorkspace.sharedWorkspace.runningApplications) {
        if (!r.terminated && r.processIdentifier > 0 && r.bundleURL != nil
            && [canonical(r.bundleURL) isEqualToString:want]) {
            return r.processIdentifier;
        }
    }
    return 0;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static void launch_with_ls(NSURL *url, LSXLaunchDone done)
{
    FSRef ref;
    ProcessSerialNumber psn = { 0, 0 };
    pid_t pid = 0;
    LSApplicationParameters params = {
        .version = 0,
        .flags = kLSLaunchDefaults | kLSLaunchDontSwitch,
        .application = &ref,
    };

    if (!CFURLGetFSRef((__bridge CFURLRef)url, &ref)) {
        done((LSXLaunchResult){ .error = @"no file system reference" });
        return;
    }
    done((LSXLaunchResult){ .started = true });
    OSStatus err = LSOpenApplication(&params, &psn);
    if (err == noErr) {
        err = GetProcessPID(&psn, &pid);
    }
    if (err != noErr) {
        done((LSXLaunchResult){ .error = [NSString stringWithFormat:@"LSOpenApplication failed: %d", (int)err] });
        return;
    }
    done((LSXLaunchResult){ .pid = pid });
}
#pragma clang diagnostic pop

void lsx_launch_app(NSString *path, LSXLaunchDone done)
{
    @autoreleasepool {
        NSURL *url = [NSURL fileURLWithPath:path isDirectory:YES];
        pid_t pid = running_pid(url);

        /* Reuse an already-running instance instead of launching a second one. */
        if (pid > 0) {
            done((LSXLaunchResult){ .pid = pid, .reused = true });
            return;
        }

        if (@available(macOS 10.15, *)) {
            NSWorkspaceOpenConfiguration *config = [NSWorkspaceOpenConfiguration configuration];
            done((LSXLaunchResult){ .started = true });
            /* Let the app activate itself if needed so the launching terminal keeps focus. */
            config.activates = NO;
            config.createsNewApplicationInstance = NO;
            [NSWorkspace.sharedWorkspace openApplicationAtURL:url
                                                configuration:config
                                            completionHandler:^(NSRunningApplication *_Nullable app,
                                                                NSError *_Nullable error) {
                @autoreleasepool {
                    if (app == nil) {
                        done((LSXLaunchResult){ .error = error.localizedDescription ?: @"launch failed" });
                    } else {
                        done((LSXLaunchResult){ .pid = app.processIdentifier });
                    }
                }
            }];
        } else {
            launch_with_ls(url, done);
        }
    }
}

NS_ASSUME_NONNULL_END

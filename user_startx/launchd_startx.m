/* Copyright (c) 2011-2012 Apple Inc.
 *
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation files
 * (the "Software"), to deal in the Software without restriction,
 * including without limitation the rights to use, copy, modify, merge,
 * publish, distribute, sublicense, and/or sell copies of the Software,
 * and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT.  IN NO EVENT SHALL THE ABOVE LISTED COPYRIGHT
 * HOLDER(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 *
 * Except as contained in this notice, the name(s) of the above
 * copyright holders shall not be used in advertising or otherwise to
 * promote the sale, use or other dealings in this Software without
 * prior written authorization.
 */

/*
 * launchd starts this job when a client connects to the DISPLAY socket or an app checks in. The job launches the
 * configured app, hands it the socket over XPC, and exits when the socket holder exits. See launchd_startx(1).
 */

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#include <asl.h>
#include <errno.h>
#include <fcntl.h>
#include <launch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lsx.h"
#include "lsx_launch.h"

NS_ASSUME_NONNULL_BEGIN

#define SOCKET_KEY BUNDLE_ID_PREFIX ":0"

static NSString *prefs_domain(void)
{
    const char *d = getenv("X11_PREFS_DOMAIN");

    if (d != NULL && d[0] != '\0') {
        NSString *domain = [NSString stringWithUTF8String:d];
        if (domain != nil) {
            return domain;
        }
    }
    return @LAUNCHD_APP_BUNDLE_ID;
}

static NSString *_Nullable copy_pref(NSString *key)
{
    NSString *domain = prefs_domain();
    id v = CFBridgingRelease(CFPreferencesCopyAppValue((__bridge CFStringRef)key, (__bridge CFStringRef)domain));

    return [v isKindOfClass:NSString.class] ? v : nil;
}

/* The app resolved by main, or the error describing why resolution failed. */
static NSString *_Nullable app_path;
static NSString *_Nullable app_error;
static LSXJob *_Nullable job;

static int activate_socket(void)
{
    int *fds = NULL;
    size_t count = 0;
    int err = launch_activate_socket(SOCKET_KEY, &fds, &count);
    int fd = -1;

    if (err != 0 || count < 1) {
        lsx_log("launchd_startx: no socket %s: %s", SOCKET_KEY, strerror(err ? err : ENOENT));
    } else {
        fd = fds[0];
        int flags = fcntl(fd, F_GETFD);
        fcntl(fd, F_SETFD, (flags >= 0 ? flags : 0) | FD_CLOEXEC);
        for (size_t i = 1; i < count; i++) {
            close(fds[i]);
        }
    }
    free(fds);
    return fd;
}

/* The legacy flow does not accept check-ins; reject them so a newer app starts its own server. */
static xpc_connection_t _Nullable refuse_checkins(void)
{
    dispatch_queue_t queue = dispatch_queue_create(BUNDLE_ID_PREFIX ".startx.refuse", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener = xpc_connection_create_mach_service(XQI_CHECKIN_SERVICE, queue,
                                                                   XPC_CONNECTION_MACH_SERVICE_LISTENER);

    if (listener == nil) {
        lsx_log("launchd_startx: cannot listen on %s", XQI_CHECKIN_SERVICE);
        return nil;
    }
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) {
            return;
        }
        xpc_connection_set_target_queue(peer, queue);
        xpc_connection_set_event_handler(peer, ^(xpc_object_t msg) {
            if (xpc_get_type(msg) != XPC_TYPE_DICTIONARY) {
                return;
            }
            xpc_object_t reply = xpc_dictionary_create_reply(msg);
            xpc_connection_t remote = xpc_dictionary_get_remote_connection(msg);

            if (reply != nil && remote != nil) {
                xpc_dictionary_set_int64(reply, XQI_KEY_VERSION, XQI_PROTOCOL_VERSION);
                xpc_dictionary_set_int64(reply, XQI_KEY_ERROR, ENOTSUP);
                xpc_dictionary_set_string(reply, XQI_KEY_ERROR_MESSAGE,
                                          "launchd_startx is running the legacy startup flow and does not accept "
                                          "check-ins.");
                xpc_connection_send_message(remote, reply);
            }
        });
        xpc_connection_activate(peer);
    });
    xpc_connection_activate(listener);
    return listener;
}

/* Legacy flow: run the fallback program from the LaunchAgent plist and return its exit status. */
static int run_legacy(char **argv, char **envp)
{
    xpc_transaction_begin();
    xpc_connection_t listener = refuse_checkins();
    int status = lsx_spawn_and_wait(&argv[1], envp);

    if (listener != nil) {
        xpc_connection_cancel(listener);
    }
    xpc_transaction_end();
    return status;
}

int main(int argc, char **argv, char **envp)
{
    @autoreleasepool {
        aslclient aslc = asl_open(BUNDLE_ID_PREFIX ".startx", BUNDLE_ID_PREFIX, ASL_OPT_NO_DELAY);

        asl_log_descriptor(aslc, NULL, ASL_LEVEL_INFO, STDOUT_FILENO, ASL_LOG_DESCRIPTOR_WRITE);
        asl_log_descriptor(aslc, NULL, ASL_LEVEL_NOTICE, STDERR_FILENO, ASL_LOG_DESCRIPTOR_WRITE);

        /* https://github.com/XQuartz/XQuartz/issues/114 */
        char const * const home = getenv("HOME");
        if (home != NULL) {
            chdir(home);
        }

        LSXResolver *resolver = [[LSXResolver alloc] init];
        resolver.readPref = ^NSString *_Nullable(NSString *key) { return copy_pref(key); };
        resolver.findApp = ^NSString *_Nullable(NSString *bundle_id) { return lsx_find_app(bundle_id); };
        resolver.isBundle = ^BOOL(NSString *path) { return lsx_is_bundle(path); };
        resolver.defaultBundleID = @LAUNCHD_APP_BUNDLE_ID;
        NSString *error = nil;
        app_path = lsx_resolve_app(resolver, &error);
        app_error = error;

        /* Apps without XQuartzInitProtocol use the legacy flow. Run it before activating the socket so the legacy stub
         * can check in with launchd itself. */
        if (app_path == nil && argc >= 2) {
            lsx_log("launchd_startx: no app (%s): running %s", app_error ? app_error.UTF8String : "unknown", argv[1]);
            return run_legacy(argv, envp);
        }
        if (app_path != nil) {
            int protocol = lsx_app_launch_protocol(app_path);
            bool legacy = protocol < XQI_APP_PROTOCOL_MIN;

            if (legacy && argc < 2) {
                lsx_log("launchd_startx: %s has %s %d, and no fallback program is configured", app_path.UTF8String,
                        XQI_APP_PROTOCOL_KEY, protocol);
                return EXIT_FAILURE;
            }
            if (legacy) {
                lsx_log("launchd_startx: %s has %s %d: running %s", app_path.UTF8String, XQI_APP_PROTOCOL_KEY, protocol,
                        argv[1]);
                return run_legacy(argv, envp);
            }
        }

        xpc_transaction_begin();

        dispatch_queue_t queue = dispatch_queue_create(BUNDLE_ID_PREFIX ".startx.state", DISPATCH_QUEUE_SERIAL);
        const char *display = getenv("DISPLAY");
        LSXConfig *config = [[LSXConfig alloc] init];

        config.queue = queue;
        config.listener = xpc_connection_create_mach_service(XQI_CHECKIN_SERVICE, queue,
                                                             XPC_CONNECTION_MACH_SERVICE_LISTENER);
        if (config.listener == nil) {
            lsx_log("launchd_startx: cannot listen on %s", XQI_CHECKIN_SERVICE);
            xpc_transaction_end();
            return EXIT_FAILURE;
        }
        config.x11FD = activate_socket();
        if (display != NULL && display[0] == '/') {
            config.x11Path = [NSFileManager.defaultManager stringWithFileSystemRepresentation:display
                                                                                       length:strlen(display)];
        }
        config.launch = ^(LSXLaunchDone done) {
            /* LaunchServices calls must run on the main thread. */
            dispatch_async(dispatch_get_main_queue(), ^{
                if (app_path == nil) {
                    done((LSXLaunchResult){ .error = app_error ?: @"no app" });
                } else {
                    lsx_launch_app(app_path, done);
                }
            });
        };
        config.peerPID = ^pid_t(xpc_object_t message) {
            return xpc_connection_get_pid(xpc_dictionary_get_remote_connection(message));
        };
        config.finish = ^(int status) {
            /* Use _exit to skip atexit handlers while the main thread may be inside LaunchServices. */
            fflush(stderr);
            _exit(status);
        };
        config.waitSeconds = 10;
        config.warnSeconds = 30;
        job = [[LSXJob alloc] initWithConfig:config];
        [job start];
    }
    CFRunLoopRun();
    return EXIT_FAILURE;
}

NS_ASSUME_NONNULL_END

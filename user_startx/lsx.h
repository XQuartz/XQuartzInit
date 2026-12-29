/* SPDX-License-Identifier: MIT */

/*
 * launchd_startx: hands the launchd DISPLAY socket to the X11 app and lives for the holder's lifetime.
 * LSXJob receives all external dependencies through LSXConfig so tests can inject a fake listener and launcher.
 */

#ifndef LSX_H
#define LSX_H

#import <Foundation/Foundation.h>

#include <stdbool.h>
#include <sys/types.h>
#include <dispatch/dispatch.h>
#include <xpc/xpc.h>

#include "xqi_protocol.h"

NS_ASSUME_NONNULL_BEGIN

/* Optional preference overrides in the app's preference domain. */
#define LSX_PREF_APP_PATH "launcher_app_path"
#define LSX_PREF_BUNDLE_ID "launcher_bundle_identifier"

/* Launch outcome. A reused instance was already running, so nothing new was launched. */
typedef struct {
    pid_t pid;                          /* 0 if the launch failed */
    bool reused;
    bool started;                       /* A new instance started launching; pid is 0 and the final result follows. */
    NSString *_Nullable error;          /* nil on success */
} LSXLaunchResult;

typedef void (^LSXLaunchDone)(LSXLaunchResult result);

@interface LSXConfig : NSObject
@property (nonatomic, strong) dispatch_queue_t queue;                   /* Serial. All state lives on it. */
@property (nonatomic) int x11FD;                                        /* Borrowed DISPLAY socket. -1: none. */
@property (nonatomic, copy, nullable) NSString *x11Path;                /* Optional. Reported in "paths". */
@property (nonatomic, strong, nullable) xpc_connection_t listener;      /* Check-in service. */
@property (nonatomic, copy) void (^launch)(LSXLaunchDone done);
@property (nonatomic, copy) pid_t (^peerPID)(xpc_object_t message);
@property (nonatomic, copy) void (^finish)(int status);                 /* Called once, on the queue. */
@property (nonatomic) unsigned waitSeconds;                             /* Wait for a check-in after a failed launch. */
@property (nonatomic) unsigned warnSeconds;                             /* Warn if no check-in follows a launch. */
@property (nonatomic) unsigned launchWaitSeconds;                       /* Max wait for launch result (0 -> 3 s). */
@end

@interface LSXJob : NSObject
/* Copies config. */
- (instancetype)initWithConfig:(LSXConfig *)config NS_DESIGNATED_INITIALIZER;
- (instancetype)init NS_UNAVAILABLE;
+ (instancetype)new NS_UNAVAILABLE;
/* Starts the app launch and check-in listener. */
- (void)start;
/* Cancels timers, process watches, the listener, and accepted peers without invoking finish. */
- (void)cancel;
@end

/* Logs a formatted line to stderr. */
void lsx_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Resolves which app to launch; external lookups are injected as blocks for testing. */
@interface LSXResolver : NSObject
@property (nonatomic, copy) NSString *_Nullable (^readPref)(NSString *key);
@property (nonatomic, copy) NSString *_Nullable (^findApp)(NSString *bundleID);
@property (nonatomic, copy) BOOL (^isBundle)(NSString *path);
@property (nonatomic, copy) NSString *defaultBundleID;
@end

/* Returns the resolved app path, or nil with *error set on failure. */
NSString *_Nullable lsx_resolve_app(LSXResolver *resolver, NSString *_Nullable *_Nonnull error);

/* Spawns argv, waits for exit, and returns its status (127 on spawn failure, 128 + signal if signaled). */
int lsx_spawn_and_wait(char *_Nullable const argv[_Nonnull], char *_Nullable const envp[_Nonnull]);

NS_ASSUME_NONNULL_END

#endif

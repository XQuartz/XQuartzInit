/* SPDX-License-Identifier: MIT */

/* Client implementation for launchd_startx. See xqi_protocol.h and PROTOCOL.md for the wire protocol. */

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#import "XQuartzInit.h"
#import "XQuartzInitPrivate.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "xqi_protocol.h"

NS_ASSUME_NONNULL_BEGIN

NSErrorDomain const XQIErrorDomain = @"XQIErrorDomain";

/* Maximum attempts for an initial check-in or a post-restart re-check-in. */
static const unsigned MaxAttempts = 3;
static const unsigned RetryDelaySeconds = 1;     /* Backoff base; doubles on each attempt. */
static const unsigned AttemptSeconds = 4;        /* Timeout for the first attempt; doubles on each attempt. */
static const unsigned SlowRetrySeconds = 30;     /* Delay before starting another re-check-in round after failure. */

/* Serializes concurrent check-in calls. */
static NSLock *checkin_lock;

/* Connection state for re-check-in after job restarts. All variables belong to connection_queue. */
static dispatch_queue_t connection_queue;
static xpc_connection_t _Nullable kept_connection;
static uint64_t kept_generation;
static BOOL recheckin_active;
static BOOL recheckin_interrupted;
static int64_t last_stale_version;
static xpc_connection_t _Nullable pending_connection;
static BOOL pending_interrupted;
static BOOL pending_invalid;

static void make_statics(void *_Nullable unused)
{
    connection_queue = dispatch_queue_create(BUNDLE_ID_PREFIX ".XQuartzInit", DISPATCH_QUEUE_SERIAL);
    checkin_lock = [[NSLock alloc] init];
}

static void ensure_statics(void)
{
    static dispatch_once_t once;

    dispatch_once_f(&once, NULL, make_statics);
}

static void log_message(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);

static void log_message(NSString *format, ...)
{
    va_list ap;

    va_start(ap, format);
    NSString *message = [[NSString alloc] initWithFormat:format arguments:ap];
    va_end(ap);
    fprintf(stderr, "libXQuartzInit: %s\n", message.UTF8String);
}

static NSString *_Nullable string_from(const char *_Nullable s)
{
    return s != NULL ? [NSString stringWithUTF8String:s] : nil;
}

static NSString *posix_message(int posix)
{
    char buf[128];

    if (strerror_r(posix, buf, sizeof(buf)) == 0) {
        NSString *s = [NSString stringWithUTF8String:buf];
        if (s != nil) {
            return s;
        }
    }
    return @"Check-in with launchd_startx failed.";
}

/*
 * Builds an NSError carrying the underlying POSIX code so the retry loop can inspect it via posix_code().
 * Non-timeout/non-unavailable errors also expose the POSIX error in NSUnderlyingErrorKey.
 */
static NSError *make_error(int posix, NSString *_Nullable message)
{
    NSInteger code = XQIErrorRefused;
    NSMutableDictionary *info = [NSMutableDictionary dictionary];

    info[NSLocalizedDescriptionKey] = message ?: posix_message(posix);
    if (posix == ENOTCONN) {
        code = XQIErrorUnavailable;
    } else if (posix == ETIMEDOUT) {
        code = XQIErrorTimedOut;
    } else {
        if (posix == EBUSY) {
            code = XQIErrorBusy;
        } else if (posix == ENOTSUP) {
            code = XQIErrorUnsupported;
        }
        info[NSUnderlyingErrorKey] = [NSError errorWithDomain:NSPOSIXErrorDomain code:posix userInfo:nil];
    }
    return [NSError errorWithDomain:XQIErrorDomain code:code userInfo:info];
}

static int posix_code(NSError *error)
{
    if (error.code == XQIErrorUnavailable) {
        return ENOTCONN;
    }
    if (error.code == XQIErrorTimedOut) {
        return ETIMEDOUT;
    }
    NSError *underlying = error.userInfo[NSUnderlyingErrorKey];

    return underlying != nil ? (int)underlying.code : EPROTO;
}

static xpc_object_t make_request(BOOL hasSockets)
{
    xpc_object_t want = xpc_array_create(NULL, 0);
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);

    xpc_array_set_string(want, XPC_ARRAY_APPEND, XQI_SOCKET_DISPLAY);
    xpc_dictionary_set_int64(request, XQI_KEY_VERSION, XQI_PROTOCOL_VERSION);
    xpc_dictionary_set_string(request, XQI_KEY_OP, XQI_OP_CHECKIN);
    xpc_dictionary_set_bool(request, XQI_KEY_HAS_SOCKETS, hasSockets);
    xpc_dictionary_set_value(request, XQI_KEY_WANT, want);
    return request;
}

/* Replies may arrive after the caller times out, so both the caller and the reply block retain this object. */
@interface XQIReplyWait : NSObject
@property (nonatomic, readonly) dispatch_semaphore_t done;
@property (nonatomic, nullable) xpc_object_t reply;
@end

@implementation XQIReplyWait
- (instancetype)init
{
    self = [super init];
    if (self != nil) {
        _done = dispatch_semaphore_create(0);
    }
    return self;
}
@end

@interface XQICheckIn ()
- (instancetype)initWithSocket:(NSFileHandle *)socket
                          path:(nullable NSString *)path
             launchedForClient:(BOOL)launchedForClient NS_DESIGNATED_INITIALIZER;
@end

@implementation XQICheckIn

- (instancetype)initWithSocket:(NSFileHandle *)socket
                          path:(nullable NSString *)path
             launchedForClient:(BOOL)launchedForClient
{
    self = [super init];
    if (self != nil) {
        _displaySocket = socket;
        _displaySocketPath = [path copy];
        _launchedForClient = launchedForClient;
    }
    return self;
}

/*
 * Parses a check-in reply. On success, sets *checkIn to the parsed result, or nil when hasSockets is YES (no
 * descriptor is expected after a restart).
 */
static BOOL parse_reply(xpc_object_t reply, BOOL hasSockets, XQICheckIn *_Nullable *_Nonnull checkIn,
                        NSError *_Nullable *_Nonnull error)
{
    *checkIn = nil;
    if (xpc_get_type(reply) != XPC_TYPE_DICTIONARY) {
        NSString *description = string_from(xpc_dictionary_get_string(reply, XPC_ERROR_KEY_DESCRIPTION));

        *error = make_error(reply == XPC_ERROR_CONNECTION_INVALID ? ENOTCONN : ECONNRESET, description);
        return NO;
    }

    int64_t code = xpc_dictionary_get_int64(reply, XQI_KEY_ERROR);

    if (code != 0) {
        int err = (code >= INT_MIN && code <= INT_MAX && (int)code != 0) ? (int)code : EPROTO;
        *error = make_error(err, string_from(xpc_dictionary_get_string(reply, XQI_KEY_ERROR_MESSAGE)));
        return NO;
    }

    if (hasSockets) {
        return YES;
    }

    xpc_object_t sockets = xpc_dictionary_get_value(reply, XQI_KEY_SOCKETS);
    xpc_object_t paths = xpc_dictionary_get_value(reply, XQI_KEY_PATHS);
    int fd = -1;

    if (sockets != nil && xpc_get_type(sockets) == XPC_TYPE_DICTIONARY) {
        fd = xpc_dictionary_dup_fd(sockets, XQI_SOCKET_DISPLAY);
    }
    if (fd < 0) {
        *error = make_error(EPROTO, @"The check-in reply did not include a DISPLAY socket.");
        return NO;
    }
    int flags = fcntl(fd, F_GETFD);
    fcntl(fd, F_SETFD, (flags >= 0 ? flags : 0) | FD_CLOEXEC);

    NSFileHandle *handle = [[NSFileHandle alloc] initWithFileDescriptor:fd closeOnDealloc:YES];

    if (handle == nil) {
        close(fd);
        *error = make_error(ENOMEM, @"Failed to wrap the DISPLAY socket descriptor.");
        return NO;
    }

    NSString *path = nil;

    if (paths != nil && xpc_get_type(paths) == XPC_TYPE_DICTIONARY) {
        const char *raw_path = xpc_dictionary_get_string(paths, XQI_SOCKET_DISPLAY);
        if (raw_path != NULL) {
            path = [NSFileManager.defaultManager stringWithFileSystemRepresentation:raw_path length:strlen(raw_path)];
        }
    }

    const char *launchedFor = xpc_dictionary_get_string(reply, XQI_KEY_LAUNCHED_FOR);
    BOOL launchedForClient = launchedFor != NULL && strcmp(launchedFor, XQI_LAUNCHED_FOR_CLIENT) == 0;

    *checkIn = [[XQICheckIn alloc] initWithSocket:handle
                                             path:path
                                launchedForClient:launchedForClient];
    return YES;
}

+ (BOOL)checkInOnConnection:(xpc_connection_t)connection
                    timeout:(unsigned)seconds
                 hasSockets:(BOOL)hasSockets
                    checkIn:(XQICheckIn *_Nullable *_Nullable)checkIn
                      error:(NSError *_Nullable *_Nullable)error
{
    XQIReplyWait *wait = [[XQIReplyWait alloc] init];
    xpc_object_t request = make_request(hasSockets);

    ensure_statics();
    /* The waiter never runs on this queue, and the reply block does not block. */
    xpc_connection_send_message_with_reply(connection, request, connection_queue,
                                           ^(xpc_object_t message) {
        wait.reply = message;
        dispatch_semaphore_signal(wait.done);
    });

    XQICheckIn *result = nil;
    NSError *failure = nil;
    BOOL ok;

    if (dispatch_semaphore_wait(wait.done, dispatch_time(DISPATCH_TIME_NOW, seconds * NSEC_PER_SEC)) != 0) {
        failure = make_error(ETIMEDOUT, @"launchd_startx did not respond.");
        ok = NO;
    } else {
        xpc_object_t _Nullable reply = wait.reply;
        if (reply == nil) {
            failure = make_error(ECONNRESET, @"The connection to launchd_startx was interrupted.");
            ok = NO;
        } else {
            ok = parse_reply(reply, hasSockets, &result, &failure);
        }
    }
    if (ok) {
        if (checkIn != NULL) {
            *checkIn = result;
        }
    } else if (error != NULL) {
        *error = failure;
    }
    return ok;
}

/* Whole seconds remaining until deadline, rounded up; 0 if already elapsed. */
static unsigned seconds_until(NSDate *deadline)
{
    NSTimeInterval left = deadline.timeIntervalSinceNow;

    return left <= 0 ? 0 : (unsigned)ceil(left);
}

static void drop_kept_connection(void)
{
    xpc_connection_t _Nullable dead = kept_connection;

    recheckin_active = NO;
    recheckin_interrupted = NO;
    last_stale_version = 0;
    kept_connection = nil;
    kept_generation++;
    if (dead != nil) {
        xpc_connection_cancel(dead);
    }
}

static void sleep_seconds(unsigned seconds)
{
    struct timespec req = { .tv_sec = seconds, .tv_nsec = 0 };
    struct timespec rem = { 0, 0 };

    while (nanosleep(&req, &rem) < 0 && errno == EINTR) {
        req = rem;
    }
}

static void recheckin(uint64_t generation, unsigned attempt);

/* Keep retrying so a restarted job learns the current holder instead of handing the socket to another process. */
static void slow_recheckin(uint64_t generation)
{
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, SlowRetrySeconds * NSEC_PER_SEC), connection_queue, ^{
        recheckin(generation, 0);
    });
}

/* One factory, so the first check-in and the retry after ESTALE install the same event handler. */
static xpc_connection_t _Nullable make_connection(void)
{
    xpc_connection_t _Nullable connection = xpc_connection_create_mach_service(XQI_CHECKIN_SERVICE,
                                                                               connection_queue, 0);

    if (connection == nil) {
        return nil;
    }
    /* The connection owns its handler, so the handler holds the connection weakly. */
    __weak xpc_connection_t weak_connection = connection;

    xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
        xpc_connection_t _Nullable source = weak_connection;

        if (source == nil) {
            return;
        }
        if (event == XPC_ERROR_CONNECTION_INVALID) {
            if (source == kept_connection) {
                drop_kept_connection();
            } else if (source == pending_connection) {
                pending_invalid = YES;
            }
            return;
        }
        /* The job exited while the app is running; sending a message will launch a new instance. */
        if (event != XPC_ERROR_CONNECTION_INTERRUPTED) {
            return;
        }
        if (source == kept_connection) {
            if (recheckin_active) {
                recheckin_interrupted = YES;
            } else {
                recheckin(kept_generation, 0);
            }
        } else if (source == pending_connection) {
            pending_interrupted = YES;
        }
    });
    return connection;
}

/*
 * A job that replied ESTALE exits when its peer closes the connection. Retry on a new connection so the old one can
 * close and the job can exit immediately.
 */
static void replace_kept_connection(void)
{
    xpc_connection_t _Nullable fresh = make_connection();
    xpc_connection_t _Nullable old = kept_connection;

    if (fresh == nil) {
        log_message(@"Failed to create a new connection to launchd_startx; the old job will exit on timeout.");
        return;
    }
    kept_connection = fresh;
    xpc_connection_activate(fresh);
    if (old != nil) {
        xpc_connection_cancel(old);
    }
}

static void recheckin(uint64_t generation, unsigned attempt)
{
    xpc_connection_t _Nullable connection = kept_connection;

    if (connection == nil || kept_generation != generation) {
        return;
    }
    recheckin_active = YES;
    recheckin_interrupted = NO;

    xpc_connection_send_message_with_reply(connection, make_request(YES), connection_queue, ^(xpc_object_t reply) {
        if (kept_connection == nil || kept_generation != generation) {
            return;
        }
        if (xpc_get_type(reply) == XPC_TYPE_DICTIONARY) {
            int64_t code = xpc_dictionary_get_int64(reply, XQI_KEY_ERROR);
            int64_t version = xpc_dictionary_get_int64(reply, XQI_KEY_VERSION);

            if (code == 0) {
                last_stale_version = 0;
                if (recheckin_interrupted) {
                    recheckin(generation, 0);
                } else {
                    recheckin_active = NO;
                    log_message(@"launchd_startx restarted; re-registered as DISPLAY socket holder");
                }
            } else if (code == ESTALE && attempt > 0 && version <= last_stale_version) {
                /* launchd started the same older job again. Stop retrying to avoid a respawn loop. */
                log_message(@"launchd_startx is still older than libXQuartzInit (version %lld); stopping re-check-in",
                            version);
                drop_kept_connection();
            } else if ((code == ESTALE || code == EAGAIN) && attempt + 1 < MaxAttempts) {
                if (code == ESTALE) {
                    last_stale_version = version;
                    replace_kept_connection();
                }
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (RetryDelaySeconds << attempt) * NSEC_PER_SEC),
                               connection_queue, ^{ recheckin(generation, attempt + 1); });
            } else {
                NSString *message = string_from(xpc_dictionary_get_string(reply, XQI_KEY_ERROR_MESSAGE));
                int err = (code >= INT_MIN && code <= INT_MAX) ? (int)code : EPROTO;

                log_message(@"launchd_startx refused re-check-in after restart: %@ (%@)",
                            message ?: @"no message", posix_message(err));
                if (code == ESTALE || code == EAGAIN) {
                    if (code == ESTALE) {
                        replace_kept_connection();
                    }
                    slow_recheckin(generation);
                } else {
                    drop_kept_connection();
                }
            }
        } else if (reply == XPC_ERROR_CONNECTION_INTERRUPTED && attempt + 1 < MaxAttempts) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (RetryDelaySeconds << attempt) * NSEC_PER_SEC),
                           connection_queue, ^{ recheckin(generation, attempt + 1); });
        } else {
            log_message(@"no reply to re-check-in after launchd_startx restarted");
            if (reply == XPC_ERROR_CONNECTION_INTERRUPTED) {
                slow_recheckin(generation);
            } else {
                drop_kept_connection();
            }
        }
    });
}

static XQICheckIn *_Nullable checkin_locked(NSDate *deadline, NSError *_Nullable *_Nonnull error)
{
    NSError *failure = nil;

    for (unsigned attempt = 0; attempt < MaxAttempts; attempt++) {
        unsigned seconds = seconds_until(deadline);

        if (seconds == 0) {
            break;
        }
        /* Even if a reply arrives late, the job still considers this process the holder and will resend the descriptor
         * on a retry. Use the remaining deadline for the final attempt. */
        if (attempt + 1 < MaxAttempts && seconds > (AttemptSeconds << attempt)) {
            seconds = AttemptSeconds << attempt;
        }
        xpc_connection_t _Nullable connection = make_connection();

        if (connection == nil) {
            failure = make_error(ENOMEM, @"Failed to create XPC connection to launchd_startx.");
            break;
        }

        /* Track the in-flight connection so no interrupt is lost between the reply and installing kept_connection. */
        dispatch_sync(connection_queue, ^{
            pending_connection = connection;
            pending_interrupted = NO;
            pending_invalid = NO;
        });
        xpc_connection_activate(connection);

        XQICheckIn *result = nil;

        if ([XQICheckIn checkInOnConnection:connection timeout:seconds hasSockets:NO checkIn:&result error:&failure]) {
            __block xpc_connection_t _Nullable previous = nil;

            dispatch_sync(connection_queue, ^{
                previous = kept_connection;
                kept_connection = pending_invalid ? nil : connection;
                kept_generation++;
                recheckin_active = NO;
                recheckin_interrupted = NO;
                last_stale_version = 0;
                pending_connection = nil;
                if (!pending_invalid && pending_interrupted) {
                    recheckin(kept_generation, 0);
                }
                pending_interrupted = NO;
                pending_invalid = NO;
            });
            if (previous != nil) {
                xpc_connection_cancel(previous);
            }
            return result;
        }

        dispatch_sync(connection_queue, ^{
            if (pending_connection == connection) {
                pending_connection = nil;
                pending_interrupted = NO;
                pending_invalid = NO;
            }
        });
        xpc_connection_cancel(connection);

        /* Retry when an older job exits for an upgrade or the job restarts while our request is in flight. */
        int posix = posix_code(failure);

        if ((posix != ESTALE && posix != ECONNRESET && posix != EAGAIN && posix != ETIMEDOUT
             && posix != EMFILE)
            || attempt + 1 == MaxAttempts) {
            break;
        }
        unsigned remaining = seconds_until(deadline);
        if (remaining == 0) {
            break;
        }
        unsigned delay = RetryDelaySeconds << attempt;

        sleep_seconds(remaining < delay ? remaining : delay);
    }
    *error = failure ?: make_error(ETIMEDOUT, @"launchd_startx did not respond in time.");
    return nil;
}

+ (nullable instancetype)checkInSynchronouslyWithTimeout:(NSTimeInterval)timeout error:(NSError **)error
{
    /* Guard against NaN, non-positive values, and infinity before casting to unsigned. */
    unsigned seconds = !(timeout > 0) ? 1 : timeout > 3600 ? 3600 : (unsigned)ceil(timeout);
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:seconds];
    NSError *failure = nil;

    ensure_statics();
    if (![checkin_lock lockBeforeDate:deadline]) {
        if (error != NULL) {
            *error = make_error(ETIMEDOUT, @"Another check-in did not finish in time.");
        }
        return nil;
    }
    XQICheckIn *result = checkin_locked(deadline, &failure);
    [checkin_lock unlock];
    if (result == nil && error != NULL) {
        *error = failure;
    }
    return result;
}

+ (void)checkInWithTimeout:(NSTimeInterval)timeout
         completionHandler:(void (^)(XQICheckIn *_Nullable, NSError *_Nullable))completionHandler
{
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        NSError *error = nil;
        XQICheckIn *checkIn = [self checkInSynchronouslyWithTimeout:timeout error:&error];

        completionHandler(checkIn, error);
    });
}

@end

NS_ASSUME_NONNULL_END

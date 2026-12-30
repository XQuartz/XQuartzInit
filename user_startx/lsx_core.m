/* SPDX-License-Identifier: MIT */

#include "lsx.h"
#include "xqi_log.h"

#include <errno.h>
#include <string.h>

/* Maximum check-ins queued while waiting for the launch result; additional check-ins receive EAGAIN immediately. */
#define MAX_DEFERRED 16

NS_ASSUME_NONNULL_BEGIN

@implementation LSXConfig
- (instancetype)init
{
    self = [super init];
    if (self != nil) {
        _x11FD = -1;
    }
    return self;
}
@end

@implementation LSXJob {
    LSXConfig *_c;
    int _fd;                                    /* Borrowed DISPLAY socket, kept until exit (-1 if none). */
    pid_t _holder;                              /* PID of the peer holding the socket (0 before handoff). */
    pid_t _launched;                            /* PID returned by the launcher (0 if none). */
    bool _launchedNew;
    bool _exiting;                              /* ESTALE exit is queued; reject further check-ins. */
    xpc_connection_t _Nullable _staleRemote;    /* Peer that received ESTALE; the job exits when it closes. */
    bool _finished;
    bool _launchPending;                        /* True until the launch reports or times out. */
    dispatch_source_t _Nullable _trackedSrc;    /* Exit watch for the tracked process. */
    dispatch_source_t _Nullable _timer;         /* Give-up timer on launch failure, or warning timer on success. */
    dispatch_source_t _Nullable _launchTimer;   /* Bounds how long check-ins wait for the launch result. */
    NSMutableArray<xpc_object_t> *_Nullable _deferred;  /* Check-ins waiting for the launch result. */
    NSMutableSet<xpc_connection_t> *_peers;     /* Accepted XPC peers, canceled when the job stops. */
}

- (instancetype)initWithConfig:(LSXConfig *)config
{
    self = [super init];
    if (self != nil) {
        LSXConfig *c = [[LSXConfig alloc] init];

        c.queue = config.queue;
        c.x11FD = config.x11FD;
        c.x11Path = config.x11Path;
        c.listener = config.listener;
        c.launch = config.launch;
        c.peerPID = config.peerPID;
        c.finish = config.finish;
        c.waitSeconds = config.waitSeconds;
        c.warnSeconds = config.warnSeconds;
        c.launchWaitSeconds = config.launchWaitSeconds != 0 ? config.launchWaitSeconds : 3;
        c.staleExitSeconds = config.staleExitSeconds != 0 ? config.staleExitSeconds : 2;
        _c = c;
        _fd = c.x11FD;
        _launchPending = true;
        _deferred = [NSMutableArray array];
        _peers = [NSMutableSet set];
    }
    return self;
}

#pragma mark - Sources

- (void)cancelSource:(dispatch_source_t _Nullable __strong *)slot
{
    if (*slot != nil) {
        dispatch_source_cancel(*slot);
        *slot = nil;
    }
}

- (void)stopSources
{
    _finished = true;
    _exiting = true;
    _staleRemote = nil;
    [self cancelSource:&_timer];
    [self cancelSource:&_launchTimer];
    [self cancelSource:&_trackedSrc];
    if (_c.listener != nil) {
        xpc_connection_cancel(_c.listener);
    }
    NSSet<xpc_connection_t> *peers = [_peers copy];
    [_peers removeAllObjects];
    for (xpc_connection_t peer in peers) {
        xpc_connection_cancel(peer);
    }
    _deferred = nil;
}

- (void)finish:(int)status
{
    if (_finished) {
        return;
    }
    [self stopSources];
    _c.finish(status);
}

- (void)cancel
{
    dispatch_async(_c.queue, ^{
        if (!self->_finished) {
            [self stopSources];
        }
    });
}

- (bool)active
{
    return !_finished && !_exiting;
}

/* Ignore callbacks from superseded timer sources. */
- (void)arm:(dispatch_source_t _Nullable __strong *)slot seconds:(unsigned)seconds fire:(void (^)(void))fire
{
    [self cancelSource:slot];
    dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _c.queue);
    dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, (int64_t)seconds * NSEC_PER_SEC),
                              DISPATCH_TIME_FOREVER, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(t, ^{
        [self fireTimer:t slot:slot block:fire];
    });
    *slot = t;
    dispatch_resume(t);
}

- (void)fireTimer:(dispatch_source_t)t slot:(dispatch_source_t _Nullable __strong *)slot block:(void (^)(void))fire
{
    if (*slot != t) {
        return;
    }
    dispatch_source_cancel(t);
    *slot = nil;
    fire();
}

- (void)armTimer:(unsigned)seconds fire:(void (^)(void))fire
{
    [self arm:&_timer seconds:seconds fire:fire];
}

- (void)armGiveUp:(unsigned)seconds
{
    [self armTimer:seconds fire:^{
        xqi_log_error("launchd_startx: no check-in, giving up");
        [self finish:1];
    }];
}

/* Keep the job alive until pid exits. */
- (void)track:(pid_t)pid
{
    [self cancelSource:&_trackedSrc];
    dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)pid, DISPATCH_PROC_EXIT,
                                                 _c.queue);
    dispatch_source_set_event_handler(s, ^{
        if (self->_trackedSrc != s) {
            return;
        }
        xqi_log("launchd_startx: process %d exited", (int)pid);
        [self finish:0];
    });
    _trackedSrc = s;
    dispatch_resume(s);
}

#pragma mark - Launch

- (void)applyLaunch:(LSXLaunchResult)r
{
    if (!self.active) {
        return;
    }

    if (r.error != nil || r.pid <= 0) {
        _launchedNew = false;
        xqi_log_error("launchd_startx: launch failed: %s", r.error != nil ? r.error.UTF8String : "no process");
        if (_holder == 0) {
            xqi_log("launchd_startx: waiting %u s for a check-in", _c.waitSeconds);
            [self armGiveUp:_c.waitSeconds];
        }
        return;
    }

    _launched = r.pid;
    _launchedNew = !r.reused;
    if (_holder != 0) {
        return;     /* Another peer already claimed the descriptor while waiting for this result. */
    }

    [self track:r.pid];
    [self armTimer:_c.warnSeconds fire:^{
        xqi_log("launchd_startx: process %d has not checked in", (int)r.pid);
    }];
}

- (void)onLaunch:(LSXLaunchResult)r
{
    if (!self.active) {
        return;
    }
    if (r.started) {
        /* LaunchServices reports a new app only after startup finishes, so the app checks in earlier. */
        _launchedNew = true;
        _launchPending = false;
        [self cancelSource:&_launchTimer];
        [self releaseDeferred];
        if (_holder == 0 && self.active) {
            [self armGiveUp:_c.warnSeconds > 0 ? _c.warnSeconds : _c.waitSeconds];
        }
        return;
    }
    [self cancelSource:&_launchTimer];
    _launchPending = false;
    [self applyLaunch:r];
    [self releaseDeferred];
}

/* Processes check-ins that were deferred while waiting for the launch result. */
- (void)releaseDeferred
{
    NSArray<xpc_object_t> *deferred = _deferred;

    if (deferred == nil) {
        return;
    }
    _deferred = nil;
    for (xpc_object_t msg in deferred) {
        [self handleCheckin:msg];
    }
}

#pragma mark - Check-in

static bool valid_request(xpc_object_t msg, const char *op)
{
    const char *got = xpc_dictionary_get_string(msg, XQI_KEY_OP);
    xpc_object_t want = xpc_dictionary_get_value(msg, XQI_KEY_WANT);
    int64_t version = xpc_dictionary_get_int64(msg, XQI_KEY_VERSION);

    if (want != nil && xpc_get_type(want) != XPC_TYPE_ARRAY) {
        return false;
    }
    return version >= 1 && version <= XQI_PROTOCOL_VERSION && got != NULL && strcmp(got, op) == 0;
}

static bool wants_only_x11(xpc_object_t msg)
{
    xpc_object_t want = xpc_dictionary_get_value(msg, XQI_KEY_WANT);

    if (want == nil || xpc_get_type(want) != XPC_TYPE_ARRAY) {
        return true;
    }
    for (size_t i = 0; i < xpc_array_get_count(want); i++) {
        const char *s = xpc_array_get_string(want, i);
        if (s == NULL || strcmp(s, XQI_SOCKET_DISPLAY) != 0) {
            return false;
        }
    }
    return true;
}

static void set_error(xpc_object_t reply, int err, const char *_Nullable message)
{
    xpc_dictionary_set_int64(reply, XQI_KEY_VERSION, XQI_PROTOCOL_VERSION);
    xpc_dictionary_set_int64(reply, XQI_KEY_ERROR, err);
    if (err != 0 && message != NULL) {
        xpc_dictionary_set_string(reply, XQI_KEY_ERROR_MESSAGE, message);
    }
}

/*
 * Records pid as the socket holder and ties the job's lifetime to it. Keeps our own copy of _fd so the holder can
 * request it again if a reply is lost.
 */
- (void)claim:(pid_t)pid
{
    _holder = pid;
    [self cancelSource:&_timer];
    [self track:pid];
    xqi_log("launchd_startx: process %d holds the DISPLAY socket", (int)pid);
}

/* Populates the check-in reply. Returns true if the job must exit after sending the reply (ESTALE). */
- (bool)fillReply:(xpc_object_t)reply forMessage:(xpc_object_t)msg pid:(pid_t)pid
{
    bool has_sockets = xpc_dictionary_get_bool(msg, XQI_KEY_HAS_SOCKETS);
    const char *op = xpc_dictionary_get_string(msg, XQI_KEY_OP);

    /*
     * The client library is newer than this job. Reply with ESTALE and exit so launchd starts the newer job on the
     * next request. Skip exiting if another process holds the socket, since the new job would not know the holder.
     */
    if (xpc_dictionary_get_int64(msg, XQI_KEY_VERSION) > XQI_PROTOCOL_VERSION && pid > 0 && op != NULL
        && strcmp(op, XQI_OP_CHECKIN) == 0) {
        if (_holder != 0 && _holder != pid) {
            set_error(reply, EBUSY, "Another process already holds the DISPLAY socket.");
            return false;
        }
        set_error(reply, ESTALE,
                  "launchd_startx is older than the client and will exit so launchd can start a newer version.");
        _exiting = true;
        [self cancelSource:&_timer];
        [self cancelSource:&_launchTimer];
        [self cancelSource:&_trackedSrc];
        return true;
    }

    if (!valid_request(msg, XQI_OP_CHECKIN)) {
        set_error(reply, EPROTO, "The request is not a valid check-in.");
        return false;
    }

    /* A peer that has already exited has no PID; never track PID 0. */
    if (pid <= 0) {
        set_error(reply, EPROTO, "The process that sent the check-in has exited.");
        return false;
    }

    if (!wants_only_x11(msg)) {
        set_error(reply, ENOENT, "The app requested a socket other than DISPLAY.");
        return false;
    }
    if (_fd < 0 && !has_sockets) {
        set_error(reply, ENOENT, "There is no DISPLAY socket to hand over.");
        return false;
    }

    if (_holder != 0 && _holder != pid) {
        set_error(reply, EBUSY, "Another process already holds the DISPLAY socket.");
        return false;
    }

    set_error(reply, 0, NULL);

    if (has_sockets) {
        /* The app already holds the socket from before a job restart; do not send a second copy. */
        if (_holder != pid) {
            [self claim:pid];
        }
        return false;
    }

    xpc_object_t sockets = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_fd(sockets, XQI_SOCKET_DISPLAY, _fd);
    if (xpc_dictionary_get_value(sockets, XQI_SOCKET_DISPLAY) == nil) {
        /* Duplication failed; keep _fd so a later check-in can retry. */
        xqi_log_error("launchd_startx: failed to duplicate the DISPLAY socket");
        set_error(reply, EMFILE, "launchd_startx could not duplicate the DISPLAY socket.");
        return false;
    }
    xpc_dictionary_set_value(reply, XQI_KEY_SOCKETS, sockets);
    if (_c.x11Path.length > 0) {
        xpc_object_t paths = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_string(paths, XQI_SOCKET_DISPLAY, _c.x11Path.fileSystemRepresentation);
        xpc_dictionary_set_value(reply, XQI_KEY_PATHS, paths);
    }
    bool for_client = _launchedNew && (_launched == pid || _launched == 0);

    xpc_dictionary_set_string(reply, XQI_KEY_LAUNCHED_FOR,
                              for_client ? XQI_LAUNCHED_FOR_CLIENT : XQI_LAUNCHED_FOR_CHECKIN);

    if (_holder != pid) {
        [self claim:pid];
    }
    return false;
}

- (void)handleCheckin:(xpc_object_t)msg
{
    if (_finished) {
        return;
    }

    /* Reject check-ins during the exit wait with EAGAIN so the client retries on the new job. */
    if (_exiting) {
        xpc_connection_t peer = xpc_dictionary_get_remote_connection(msg);
        xpc_object_t busy = xpc_dictionary_create_reply(msg);

        if (peer != nil && busy != nil) {
            set_error(busy, EAGAIN, "launchd_startx is exiting. Retry the check-in.");
            xpc_connection_send_message(peer, busy);
        }
        return;
    }

    /* Defer check-ins arriving before the launch result so launched_for is accurate. */
    const char *op = xpc_dictionary_get_string(msg, XQI_KEY_OP);
    bool is_checkin = op != NULL && strcmp(op, XQI_OP_CHECKIN) == 0;
    bool defer = _launchPending && is_checkin && _deferred != nil && _deferred.count < MAX_DEFERRED;

    if (defer) {
        [_deferred addObject:msg];
        return;
    }

    /* Create the reply only when answering immediately, since each XPC message has a single reply. */
    xpc_connection_t remote = xpc_dictionary_get_remote_connection(msg);
    xpc_object_t reply = xpc_dictionary_create_reply(msg);

    if (reply == nil || remote == nil) {
        return;
    }

    if (_launchPending && is_checkin) {
        set_error(reply, EAGAIN, "Too many check-ins are waiting for the app launch.");
        xpc_connection_send_message(remote, reply);
        return;
    }

    pid_t pid = _c.peerPID(msg);
    bool stale = [self fillReply:reply forMessage:msg pid:pid];

    xpc_connection_send_message(remote, reply);
    if (!stale) {
        return;
    }

    /*
     * Exiting right after the send can turn the reply into a connection error on the client. Wait until the client
     * closes its connection after it reads the reply. The timer bounds the wait for a client that stays connected.
     */
    _staleRemote = remote;
    [self armTimer:_c.staleExitSeconds fire:^{ [self finish:0]; }];

    /* A deferred check-in can outlive its peer, in which case no close event will arrive. */
    if (![_peers containsObject:remote]) {
        [self finish:0];
    }
}

#pragma mark - Start

- (void)start
{
    dispatch_async(_c.queue, ^{
        /* Bound how long check-ins wait so an unresponsive launch does not cause client timeouts. */
        [self arm:&self->_launchTimer seconds:self->_c.launchWaitSeconds fire:^{
            xqi_log_error("launchd_startx: app launch did not report in time");
            self->_launchPending = false;
            [self releaseDeferred];
            if (self->_holder == 0 && self.active) {
                [self armGiveUp:self->_c.waitSeconds];
            }
        }];
        [self serve];
        self->_c.launch(^(LSXLaunchResult r) {
            dispatch_async(self->_c.queue, ^{
                [self onLaunch:r];
            });
        });
    });
}

- (void)serve
{
    xpc_connection_t listener = _c.listener;

    if (listener == nil) {
        return;
    }
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) {
            if (peer == XPC_ERROR_CONNECTION_INVALID && self.active) {
                xqi_log_error("launchd_startx: check-in listener became invalid");
                if (self->_holder == 0) {
                    [self finish:1];
                }
            }
            return;
        }
        if (self->_finished) {
            xpc_connection_cancel(peer);
            return;
        }
        [self->_peers addObject:peer];
        xpc_connection_set_target_queue(peer, self->_c.queue);
        xpc_connection_set_event_handler(peer, ^(xpc_object_t msg) {
            if (msg == XPC_ERROR_CONNECTION_INVALID) {
                [self->_peers removeObject:peer];
                if (peer == self->_staleRemote) {
                    [self finish:0];
                }
                return;
            }
            if (!self->_finished && xpc_get_type(msg) == XPC_TYPE_DICTIONARY) {
                [self handleCheckin:msg];
            }
        });
        xpc_connection_activate(peer);
    });
    xpc_connection_set_target_queue(listener, _c.queue);
    xpc_connection_activate(listener);
}

@end

NS_ASSUME_NONNULL_END

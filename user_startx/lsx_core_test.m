/* SPDX-License-Identifier: MIT */

/* Exercises launchd_startx core logic with an anonymous XPC listener, a bound socket, and a fake launcher. */

#import <Foundation/Foundation.h>

#include "lsx.h"
#include "lsx_launch.h"
#import "XQuartzInitPrivate.h"

#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

NS_ASSUME_NONNULL_BEGIN

extern char **environ;

static int failures;

#define RUN(test) do { \
    fprintf(stderr, "RUN %s\n", #test); \
    test(); \
} while (0)

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        failures++; \
    } \
} while (0)

struct fixture {
    dispatch_queue_t queue;
    xpc_connection_t listener;
    xpc_endpoint_t endpoint;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    int fd;
    dispatch_semaphore_t finished;
    int status;
    /* Fake launcher configuration. */
    pid_t launch_pid;
    bool launch_reused;
    NSString *_Nullable launch_error;
    double launch_delay;       /* Delay in seconds before reporting the launch result. */
    bool launch_early;         /* Report started=true immediately before the final launch result. */
    pid_t library_peer;        /* Fallback PID for requests without test_pid (as sent by libXQuartzInit). */
    unsigned launch_wait;      /* Max wait for the launch result (0 uses the default). */
    unsigned stale_exit;       /* Max wait for the client to close after ESTALE (0 uses the default). */
    unsigned warn_seconds;     /* Seconds before an unresponsive launch gives up (0 uses the default, 30). */
    bool no_socket;            /* Simulate a job started without a DISPLAY socket. */
    dispatch_semaphore_t _Nullable launch_gate;  /* If set, fake_launch waits for this before reporting. */
    dispatch_source_t _Nullable launch_timer;
    NSMutableArray<xpc_connection_t> *_Nullable clients;
    LSXJob *job;
    dispatch_semaphore_t reported;     /* Signaled after the job processes the final launch result. */
};

static pid_t spawn_sleeper(void)
{
    pid_t pid;
    char *argv[] = { "sleep", "60", NULL };

    if (posix_spawn(&pid, "/bin/sleep", NULL, NULL, argv, environ) != 0) {
        abort();
    }
    return pid;
}

static void stop(pid_t pid)
{
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
}

/* The job handles launch results on f->queue, so a block enqueued afterward runs once handling completes. */
static void signal_reported(struct fixture *f)
{
    dispatch_async(f->queue, ^{
        dispatch_semaphore_signal(f->reported);
    });
}

static void fake_launch(struct fixture *f, LSXLaunchDone done)
{
    LSXLaunchResult r = {
        .pid = f->launch_pid,
        .reused = f->launch_reused,
        .error = f->launch_error,
    };

    if (f->launch_early) {
        done((LSXLaunchResult){ .started = true });
    }

    if (f->launch_gate != nil) {
        dispatch_semaphore_t gate = f->launch_gate;
        dispatch_queue_t queue = f->queue;
        dispatch_semaphore_t reported = f->reported;

        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            if (dispatch_semaphore_wait(gate, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0) {
                done(r);
                dispatch_async(queue, ^{
                    dispatch_semaphore_signal(reported);
                });
            }
        });
        return;
    }

    if (f->launch_delay <= 0) {
        done(r);
        signal_reported(f);
        return;
    }
    dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, f->queue);
    f->launch_timer = t;
    dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(f->launch_delay * NSEC_PER_SEC)),
                              DISPATCH_TIME_FOREVER, 0);
    dispatch_source_set_event_handler(t, ^{
        dispatch_source_cancel(t);
        done(r);
        signal_reported(f);
    });
    dispatch_resume(t);
}

static int make_listening_socket(char *path, size_t size)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    const char *tmpdir = getenv("TMPDIR");
    int n = 0;

    if (tmpdir != NULL && tmpdir[0] != '\0') {
        n = snprintf(path, size, "%s/lsx-test.%d.%u", tmpdir, (int)getpid(), arc4random());
    }
    if (tmpdir == NULL || tmpdir[0] == '\0' || n < 0 || (size_t)n >= sizeof(sa.sun_path)) {
        snprintf(path, size, "/tmp/lsx-test.%d.%u", (int)getpid(), arc4random());
    }
    strlcpy(sa.sun_path, path, sizeof(sa.sun_path));
    if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 4) != 0) {
        abort();
    }
    /* Use a high FD number so descriptors opened later in the test do not collide with it. */
    int high = fcntl(fd, F_DUPFD, 200);
    close(fd);
    if (high < 0) {
        abort();
    }
    return high;
}

static void start_with(struct fixture *f, unsigned wait_seconds)
{
    f->queue = dispatch_queue_create("lsx.test", DISPATCH_QUEUE_SERIAL);
    f->listener = xpc_connection_create(NULL, f->queue);
    f->endpoint = xpc_endpoint_create(f->listener);
    f->fd = make_listening_socket(f->path, sizeof(f->path));
    f->finished = dispatch_semaphore_create(0);
    f->reported = dispatch_semaphore_create(0);
    f->clients = [NSMutableArray array];

    LSXConfig *c = [[LSXConfig alloc] init];

    c.queue = f->queue;
    c.x11FD = f->no_socket ? -1 : f->fd;
    c.x11Path = @(f->path);
    c.listener = f->listener;
    c.launch = ^(LSXLaunchDone done) {
        fake_launch(f, done);
    };
    c.peerPID = ^pid_t(xpc_object_t msg) {
        pid_t pid = (pid_t)xpc_dictionary_get_int64(msg, "test_pid");

        return pid != 0 ? pid : f->library_peer;
    };
    c.finish = ^(int status) {
        f->status = status;
        dispatch_semaphore_signal(f->finished);
    };
    c.waitSeconds = wait_seconds;
    c.warnSeconds = f->warn_seconds != 0 ? f->warn_seconds : 30;
    c.launchWaitSeconds = f->launch_wait;
    c.staleExitSeconds = f->stale_exit;
    f->job = [[LSXJob alloc] initWithConfig:c];
    [f->job start];
}

static void finish_fixture(struct fixture *f)
{
    for (xpc_connection_t client in f->clients) {
        xpc_connection_cancel(client);
    }
    f->clients = nil;
    [f->job cancel];
    dispatch_sync(f->queue, ^{
        if (f->launch_timer != nil) {
            dispatch_source_cancel(f->launch_timer);
            f->launch_timer = nil;
        }
    });
    close(f->fd);
    unlink(f->path);
}

static bool finished_within(struct fixture *f, double seconds)
{
    return dispatch_semaphore_wait(f->finished, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)))
           == 0;
}

static xpc_connection_t connect_to(struct fixture *f)
{
    xpc_connection_t c = xpc_connection_create_from_endpoint(f->endpoint);

    xpc_connection_set_event_handler(c, ^(xpc_object_t e) {});
    xpc_connection_activate(c);
    [f->clients addObject:c];
    return c;
}

/* Fail promptly on a lost reply instead of hanging until the test runner times out. */
static xpc_object_t send_bounded(xpc_connection_t c, xpc_object_t m)
{
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block xpc_object_t reply = NULL;

    xpc_connection_send_message_with_reply(c, m, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^(xpc_object_t r) {
        reply = r;
        dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) != 0) {
        fprintf(stderr, "FAIL: no reply within 20 s\n");
        exit(1);
    }
    return reply;
}

static xpc_object_t request(xpc_connection_t c, int64_t version, const char *op, pid_t pid)
{
    xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);

    xpc_dictionary_set_int64(m, XQI_KEY_VERSION, version);
    xpc_dictionary_set_string(m, XQI_KEY_OP, op);
    xpc_dictionary_set_int64(m, "test_pid", pid);
    xpc_object_t r = send_bounded(c, m);
    return r;
}

static xpc_object_t checkin(xpc_connection_t c, pid_t pid)
{
    return request(c, XQI_PROTOCOL_VERSION, XQI_OP_CHECKIN, pid);
}

static int reply_fd(xpc_object_t reply)
{
    xpc_object_t sockets = xpc_dictionary_get_value(reply, XQI_KEY_SOCKETS);

    return sockets == NULL ? -1 : xpc_dictionary_dup_fd(sockets, XQI_SOCKET_DISPLAY);
}

static bool reply_has_fd(xpc_object_t reply)
{
    int fd = reply_fd(reply);

    if (fd >= 0) {
        close(fd);
    }
    return fd >= 0;
}

static void test_checkin_hands_off_the_socket(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    f = (struct fixture){ 0 };
    f.launch_pid = app;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    xpc_object_t r = checkin(c, app);
    CHECK(xpc_get_type(r) == XPC_TYPE_DICTIONARY);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    CHECK(strcmp(xpc_dictionary_get_string(r, XQI_KEY_LAUNCHED_FOR), XQI_LAUNCHED_FOR_CLIENT) == 0);

    /* Verify the handed-off descriptor accepts a connection on the socket path. */
    int fd = reply_fd(r);
    CHECK(fd >= 0);
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    strlcpy(sa.sun_path, f.path, sizeof(sa.sun_path));
    int client = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(connect(client, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    int accepted = accept(fd, NULL, NULL);
    CHECK(accepted >= 0);

    /* The job keeps its own copy of the descriptor so the holder can request it again. */
    CHECK(fcntl(f.fd, F_GETFD) != -1);

    /* A repeat check-in from the holder returns the descriptor again; a different peer gets EBUSY. */
    r = checkin(c, app);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    CHECK(reply_has_fd(r));
    r = checkin(c, app + 1);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == EBUSY);
    CHECK(xpc_dictionary_get_string(r, XQI_KEY_ERROR_MESSAGE) != NULL);

    /* The job exits when the holder exits. */
    CHECK(!finished_within(&f, 0.3));
    stop(app);
    CHECK(finished_within(&f, 5));
    CHECK(f.status == 0);
    close(client);
    close(accepted);
    close(fd);
    finish_fixture(&f);
}

static void test_bad_requests(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    f = (struct fixture){ 0 };
    f.launch_pid = app;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    CHECK(xpc_dictionary_get_int64(request(c, 0, XQI_OP_CHECKIN, app), XQI_KEY_ERROR) == EPROTO);
    xpc_object_t bogus = request(c, 1, "bogus", app);
    CHECK(xpc_dictionary_get_int64(bogus, XQI_KEY_ERROR) == EPROTO);
    CHECK(xpc_dictionary_get_string(bogus, XQI_KEY_ERROR_MESSAGE) != NULL);

    /* A non-array XQI_KEY_WANT is rejected with EPROTO. */
    xpc_object_t bad_want = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(bad_want, XQI_KEY_VERSION, XQI_PROTOCOL_VERSION);
    xpc_dictionary_set_string(bad_want, XQI_KEY_OP, XQI_OP_CHECKIN);
    xpc_dictionary_set_int64(bad_want, "test_pid", app);
    xpc_dictionary_set_string(bad_want, XQI_KEY_WANT, XQI_SOCKET_DISPLAY);
    CHECK(xpc_dictionary_get_int64(send_bounded(c, bad_want), XQI_KEY_ERROR) == EPROTO);

    /* An unknown socket name in XQI_KEY_WANT is rejected with ENOENT. */
    xpc_object_t unknown_want = xpc_dictionary_create(NULL, NULL, 0);
    xpc_object_t want_arr = xpc_array_create(NULL, 0);
    xpc_array_set_string(want_arr, XPC_ARRAY_APPEND, "OTHER");
    xpc_dictionary_set_int64(unknown_want, XQI_KEY_VERSION, XQI_PROTOCOL_VERSION);
    xpc_dictionary_set_string(unknown_want, XQI_KEY_OP, XQI_OP_CHECKIN);
    xpc_dictionary_set_int64(unknown_want, "test_pid", app);
    xpc_dictionary_set_value(unknown_want, XQI_KEY_WANT, want_arr);
    CHECK(xpc_dictionary_get_int64(send_bounded(c, unknown_want), XQI_KEY_ERROR) == ENOENT);

    /* Invalid requests do not claim the socket; a valid request afterward still succeeds. */
    xpc_object_t r = checkin(c, app);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    CHECK(reply_has_fd(r));
    stop(app);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

static void test_job_older_than_client(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    /* A newer client gets ESTALE. The job waits for the client to close, then exits so launchd starts a newer one. */
    f = (struct fixture){ 0 };
    f.launch_pid = app;
    f.stale_exit = 30;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    xpc_object_t r = request(c, XQI_PROTOCOL_VERSION + 1, XQI_OP_CHECKIN, app);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == ESTALE);
    CHECK(xpc_dictionary_get_string(r, XQI_KEY_ERROR_MESSAGE) != NULL);

    /* The job stays up while the client is connected, and tells another client to retry. */
    CHECK(!finished_within(&f, 0.5));
    xpc_connection_t other = connect_to(&f);
    CHECK(xpc_dictionary_get_int64(checkin(other, app), XQI_KEY_ERROR) == EAGAIN);

    /* The job exits once the client closes its connection. */
    xpc_connection_cancel(c);
    CHECK(finished_within(&f, 5));
    CHECK(f.status == 0);
    stop(app);
    finish_fixture(&f);
}

static void test_job_older_than_client_that_stays_connected(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    /* A client that keeps its connection open does not hold the job up beyond the stale exit timeout. */
    f = (struct fixture){ 0 };
    f.launch_pid = app;
    f.stale_exit = 1;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    xpc_object_t r = request(c, XQI_PROTOCOL_VERSION + 1, XQI_OP_CHECKIN, app);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == ESTALE);
    CHECK(finished_within(&f, 10));
    CHECK(f.status == 0);
    stop(app);
    finish_fixture(&f);
}

static void test_job_older_than_client_with_a_holder(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();
    pid_t other = spawn_sleeper();

    /* While another process holds the socket, a newer client gets EBUSY and the job stays alive. */
    f = (struct fixture){ 0 };
    f.launch_pid = app;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    CHECK(xpc_dictionary_get_int64(checkin(c, app), XQI_KEY_ERROR) == 0);
    xpc_object_t r = request(c, XQI_PROTOCOL_VERSION + 1, XQI_OP_CHECKIN, other);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == EBUSY);
    CHECK(!finished_within(&f, 1));
    stop(other);
    stop(app);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

static void test_client_library(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    f = (struct fixture){ 0 };
    f.launch_pid = app;
    f.library_peer = app;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    @autoreleasepool {
        XQICheckIn *checkIn = nil;
        NSError *error = nil;

        /* The library gets the descriptor with FD_CLOEXEC set, the path, and the reason for the launch. */
        CHECK([XQICheckIn checkInOnConnection:c timeout:10 hasSockets:NO checkIn:&checkIn error:&error]);
        CHECK(checkIn != nil);
        if (checkIn != nil) {
            int fd = checkIn.displaySocket.fileDescriptor;

            CHECK(fd >= 0);
            CHECK((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
            CHECK([checkIn.displaySocketPath isEqualToString:@(f.path)]);
            CHECK(checkIn.launchedForClient);
        }

        /* A post-restart check-in with hasSockets=YES succeeds without returning a descriptor. */
        checkIn = nil;
        CHECK([XQICheckIn checkInOnConnection:c timeout:10 hasSockets:YES checkIn:&checkIn error:&error]);
        CHECK(checkIn == nil);

        /* A repeat check-in without hasSockets (e.g. after a lost reply) receives the descriptor again. */
        CHECK([XQICheckIn checkInOnConnection:c timeout:10 hasSockets:NO checkIn:&checkIn error:&error]);
        CHECK(checkIn != nil && checkIn.displaySocket.fileDescriptor >= 0);
    }

    stop(app);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

static void test_client_library_errors(void)
{
    struct fixture f;
    pid_t first = spawn_sleeper();
    pid_t second = spawn_sleeper();

    f = (struct fixture){ 0 };
    f.launch_pid = first;
    f.library_peer = first;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    @autoreleasepool {
        XQICheckIn *checkIn = nil;
        NSError *error = nil;

        /* First peer claims the socket. */
        CHECK([XQICheckIn checkInOnConnection:c timeout:10 hasSockets:NO checkIn:&checkIn error:&error]);
        CHECK(checkIn != nil);

        /* Second peer receives XQIErrorBusy with EBUSY as the underlying POSIX error. */
        f.library_peer = second;
        checkIn = nil;
        error = nil;
        CHECK(![XQICheckIn checkInOnConnection:c timeout:10 hasSockets:NO checkIn:&checkIn error:&error]);
        CHECK(checkIn == nil);
        CHECK(error != nil && [error.domain isEqualToString:XQIErrorDomain] && error.code == XQIErrorBusy);
        NSError *underlying = error.userInfo[NSUnderlyingErrorKey];
        CHECK(underlying != nil && [underlying.domain isEqualToString:NSPOSIXErrorDomain] && underlying.code == EBUSY);

        /* A canceled connection maps to XQIErrorUnavailable. */
        xpc_connection_t dead = connect_to(&f);
        xpc_connection_cancel(dead);
        error = nil;
        CHECK(![XQICheckIn checkInOnConnection:dead timeout:10 hasSockets:NO checkIn:&checkIn error:&error]);
        CHECK(error != nil && [error.domain isEqualToString:XQIErrorDomain] && error.code == XQIErrorUnavailable);
    }

    stop(second);
    stop(first);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);

    /* A job without a socket maps ENOENT to XQIErrorRefused with ENOENT as the underlying POSIX error. */
    f = (struct fixture){ 0 };
    f.launch_pid = getpid();
    f.library_peer = getpid();
    f.no_socket = true;
    start_with(&f, 10);
    c = connect_to(&f);

    @autoreleasepool {
        XQICheckIn *checkIn = nil;
        NSError *error = nil;

        CHECK(![XQICheckIn checkInOnConnection:c timeout:10 hasSockets:NO checkIn:&checkIn error:&error]);
        CHECK(checkIn == nil);
        CHECK(error != nil && [error.domain isEqualToString:XQIErrorDomain] && error.code == XQIErrorRefused);
        NSError *underlying = error.userInfo[NSUnderlyingErrorKey];
        CHECK(underlying != nil && [underlying.domain isEqualToString:NSPOSIXErrorDomain] && underlying.code == ENOENT);
    }
    finish_fixture(&f);

    /* A listener that never replies maps to XQIErrorTimedOut. Keep the peer and messages alive so XPC does not
     * synthesize a connection-interrupted error when an unanswered message is released. */
    dispatch_queue_t q = dispatch_queue_create("lsx.test.silent", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t silent_listener = xpc_connection_create(NULL, q);
    xpc_endpoint_t silent_ep = xpc_endpoint_create(silent_listener);
    NSMutableArray<xpc_object_t> *held = [NSMutableArray array];
    NSMutableArray<xpc_connection_t> *silent_peers = [NSMutableArray array];

    xpc_connection_set_event_handler(silent_listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) == XPC_TYPE_CONNECTION) {
            [silent_peers addObject:peer];
            xpc_connection_set_target_queue(peer, q);
            xpc_connection_set_event_handler(peer, ^(xpc_object_t msg) {
                if (xpc_get_type(msg) == XPC_TYPE_DICTIONARY) {
                    [held addObject:msg];
                }
            });
            xpc_connection_activate(peer);
        }
    });
    xpc_connection_activate(silent_listener);
    xpc_connection_t silent_client = xpc_connection_create_from_endpoint(silent_ep);
    xpc_connection_set_event_handler(silent_client, ^(xpc_object_t e) { (void)e; });
    xpc_connection_activate(silent_client);

    @autoreleasepool {
        XQICheckIn *checkIn = nil;
        NSError *error = nil;

        CHECK(![XQICheckIn checkInOnConnection:silent_client timeout:1 hasSockets:NO checkIn:&checkIn error:&error]);
        CHECK(error != nil && [error.domain isEqualToString:XQIErrorDomain] && error.code == XQIErrorTimedOut);
    }
    xpc_connection_cancel(silent_client);
    xpc_connection_cancel(silent_listener);
    dispatch_sync(q, ^{
        for (xpc_connection_t peer in silent_peers) {
            xpc_connection_cancel(peer);
        }
        [silent_peers removeAllObjects];
        [held removeAllObjects];
    });
}

static void test_peer_other_than_launched_app(void)
{
    struct fixture f;
    pid_t launched = spawn_sleeper();
    pid_t peer = spawn_sleeper();

    f = (struct fixture){ 0 };
    f.launch_pid = launched;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    xpc_object_t r = checkin(c, peer);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    CHECK(strcmp(xpc_dictionary_get_string(r, XQI_KEY_LAUNCHED_FOR), XQI_LAUNCHED_FOR_CHECKIN) == 0);

    /* The job stays alive when the launched app exits and exits only when the socket holder exits. */
    stop(launched);
    CHECK(!finished_within(&f, 0.5));
    stop(peer);
    CHECK(finished_within(&f, 5));
    CHECK(f.status == 0);
    finish_fixture(&f);
}

static void test_launched_app_exits_before_checkin(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    f = (struct fixture){ 0 };
    f.launch_pid = app;
    start_with(&f, 10);
    CHECK(!finished_within(&f, 0.3));
    stop(app);
    CHECK(finished_within(&f, 5));
    CHECK(f.status == 0);
    finish_fixture(&f);
}

static void test_failed_launch_without_checkin(void)
{
    struct fixture f;

    f = (struct fixture){ 0 };
    f.launch_error = @"no such app";
    start_with(&f, 1);
    CHECK(finished_within(&f, 5));
    CHECK(f.status != 0);
    finish_fixture(&f);
}

static void test_failed_launch_then_checkin(void)
{
    struct fixture f;
    pid_t peer = spawn_sleeper();

    f = (struct fixture){ 0 };
    f.launch_error = @"no such app";
    start_with(&f, 3);
    xpc_connection_t c = connect_to(&f);

    xpc_object_t r = checkin(c, peer);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    CHECK(reply_has_fd(r));

    /* The wait is over. The job tracks the peer. */
    CHECK(!finished_within(&f, 4));
    stop(peer);
    CHECK(finished_within(&f, 5));
    CHECK(f.status == 0);
    finish_fixture(&f);
}

static void test_checkin_before_launch_result(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    /* The app checks in before the launch reports. It still learns that the job launched it. */
    f = (struct fixture){ 0 };
    f.launch_pid = app;
    f.launch_delay = 0.5;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);
    xpc_object_t r = checkin(c, app);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    CHECK(strcmp(xpc_dictionary_get_string(r, XQI_KEY_LAUNCHED_FOR), XQI_LAUNCHED_FOR_CLIENT) == 0);
    stop(app);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

static void test_has_sockets_and_plain_messages(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    f = (struct fixture){ 0 };
    f.launch_pid = app;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    /* A one-way message does not disrupt the job. */
    xpc_object_t plain = xpc_dictionary_create(NULL, NULL, 0);
    xpc_connection_send_message(c, plain);

    /* An app that already holds the socket gets no second descriptor and is tracked as the holder. */
    xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(m, XQI_KEY_VERSION, XQI_PROTOCOL_VERSION);
    xpc_dictionary_set_string(m, XQI_KEY_OP, XQI_OP_CHECKIN);
    xpc_dictionary_set_int64(m, "test_pid", app);
    xpc_dictionary_set_bool(m, XQI_KEY_HAS_SOCKETS, true);
    xpc_object_t r = send_bounded(c, m);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    CHECK(xpc_dictionary_get_value(r, XQI_KEY_SOCKETS) == NULL);
    CHECK(fcntl(f.fd, F_GETFD) != -1);
    CHECK(!finished_within(&f, 0.3));
    stop(app);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

static void test_dead_peer_and_early_checkins(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    /* A deferred check-in from an exited peer is refused, and the job still serves a later valid one. */
    f = (struct fixture){ 0 };
    f.launch_pid = app;
    f.launch_delay = 0.5;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    xpc_object_t r = checkin(c, 0);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == EPROTO);
    r = checkin(c, app);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    CHECK(reply_has_fd(r));
    stop(app);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

static void test_two_early_checkins(void)
{
    struct fixture f;
    pid_t first = spawn_sleeper();
    pid_t second = spawn_sleeper();

    f = (struct fixture){ 0 };
    f.launch_pid = first;
    f.launch_delay = 0.5;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);
    dispatch_semaphore_t both = dispatch_semaphore_create(0);
    struct { int error[2]; } *got = calloc(1, sizeof(*got));
    got->error[0] = got->error[1] = -1;

    /* Both wait for the launch result and are answered in order: the first gets the socket, the second EBUSY. */
    for (int i = 0; i < 2; i++) {
        xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_int64(m, XQI_KEY_VERSION, XQI_PROTOCOL_VERSION);
        xpc_dictionary_set_string(m, XQI_KEY_OP, XQI_OP_CHECKIN);
        xpc_dictionary_set_int64(m, "test_pid", i == 0 ? first : second);
        xpc_connection_send_message_with_reply(c, m, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                               ^(xpc_object_t r) {
            got->error[i] = (int)xpc_dictionary_get_int64(r, XQI_KEY_ERROR);
            dispatch_semaphore_signal(both);
        });
    }
    bool waited = dispatch_semaphore_wait(both, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0
                  && dispatch_semaphore_wait(both, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
    CHECK(waited);
    if (waited) {
        CHECK(got->error[0] == 0);
        CHECK(got->error[1] == EBUSY);
        free(got);
    }
    stop(second);
    CHECK(!finished_within(&f, 0.3));
    stop(first);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

static void test_too_many_early_checkins(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();
    enum { count = 17 };

    /* The 17th check-in during launch gets EAGAIN immediately; the first 16 wait for the launch result. */
    f = (struct fixture){ 0 };
    f.launch_pid = app;
    f.launch_wait = 10;
    f.launch_gate = dispatch_semaphore_create(0);
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);
    dispatch_semaphore_t deferred_answered = dispatch_semaphore_create(0);
    dispatch_semaphore_t overflow_answered = dispatch_semaphore_create(0);
    int *error = calloc(count, sizeof(*error));

    for (int i = 0; i < count; i++) {
        xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
        error[i] = -1;
        xpc_dictionary_set_int64(m, XQI_KEY_VERSION, XQI_PROTOCOL_VERSION);
        xpc_dictionary_set_string(m, XQI_KEY_OP, XQI_OP_CHECKIN);
        xpc_dictionary_set_int64(m, "test_pid", app);
        xpc_connection_send_message_with_reply(c, m, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                               ^(xpc_object_t r) {
            error[i] = (int)xpc_dictionary_get_int64(r, XQI_KEY_ERROR);
            dispatch_semaphore_signal(i == count - 1 ? overflow_answered : deferred_answered);
        });
    }
    bool overflow_ok = dispatch_semaphore_wait(overflow_answered,
                                               dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
    CHECK(overflow_ok);
    if (overflow_ok) {
        CHECK(error[count - 1] == EAGAIN);
    }
    /* None of the 16 deferred check-ins should have been answered before the launch finishes. */
    CHECK(dispatch_semaphore_wait(deferred_answered, DISPATCH_TIME_NOW) != 0);
    dispatch_semaphore_signal(f.launch_gate);

    bool all_answered = overflow_ok;
    for (int i = 0; i < count - 1; i++) {
        bool ok = dispatch_semaphore_wait(deferred_answered, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
        CHECK(ok);
        all_answered = all_answered && ok;
    }
    if (all_answered) {
        for (int i = 0; i < count - 1; i++) {
            CHECK(error[i] == 0);
        }
        free(error);
    }
    stop(app);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

static void test_launch_that_never_reports(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    /* A check-in does not wait forever for the launch result. */
    f = (struct fixture){ 0 };
    f.launch_delay = 100;
    f.launch_wait = 1;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    xpc_object_t r = checkin(c, app);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    CHECK(strcmp(xpc_dictionary_get_string(r, XQI_KEY_LAUNCHED_FOR), XQI_LAUNCHED_FOR_CHECKIN) == 0);
    stop(app);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

static void test_checkin_after_early_launch_start(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    /* A new app checking in before LaunchServices finishes still gets launched_for="client". */
    f = (struct fixture){ 0 };
    f.launch_early = true;
    f.launch_delay = 100;
    f.launch_wait = 1;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    xpc_object_t r = checkin(c, app);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    CHECK(strcmp(xpc_dictionary_get_string(r, XQI_KEY_LAUNCHED_FOR), XQI_LAUNCHED_FOR_CLIENT) == 0);
    stop(app);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

static void test_early_launch_then_failure(void)
{
    struct fixture f;
    pid_t peer = spawn_sleeper();

    /* A launch that starts and then fails does not count as launched for a client. */
    f = (struct fixture){ 0 };
    f.launch_early = true;
    f.launch_delay = 0.2;
    f.launch_error = @"launch failed";
    start_with(&f, 5);
    CHECK(dispatch_semaphore_wait(f.reported, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0);
    xpc_connection_t c = connect_to(&f);
    xpc_object_t r = checkin(c, peer);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    CHECK(strcmp(xpc_dictionary_get_string(r, XQI_KEY_LAUNCHED_FOR), XQI_LAUNCHED_FOR_CHECKIN) == 0);
    stop(peer);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

static void test_early_launch_never_reports_and_no_checkin(void)
{
    struct fixture f;

    /* Even after an early started signal, an unresponsive launch with no check-in eventually gives up. */
    f = (struct fixture){ 0 };
    f.launch_early = true;
    f.launch_delay = 100;
    f.warn_seconds = 1;
    start_with(&f, 1);
    CHECK(finished_within(&f, 6));
    CHECK(f.status != 0);
    finish_fixture(&f);
}

static void test_late_failed_launch(void)
{
    struct fixture f;

    /* The launch reports a failure after the wait for it ended. The job gives up when no check-in follows. */
    f = (struct fixture){ 0 };
    f.launch_delay = 1.5;
    f.launch_wait = 1;
    f.launch_error = @"no such app";
    start_with(&f, 1);
    CHECK(finished_within(&f, 6));
    CHECK(f.status != 0);
    finish_fixture(&f);
}

static void test_launch_that_never_reports_and_no_checkin(void)
{
    struct fixture f;

    /* No result and no check-in: the wait ends and the job gives up. */
    f = (struct fixture){ 0 };
    f.launch_delay = 100;
    f.launch_wait = 1;
    start_with(&f, 1);
    CHECK(finished_within(&f, 6));
    CHECK(f.status != 0);
    finish_fixture(&f);
}

static void test_reused_app_is_launched_for_checkin(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    /* An already-running app is reused rather than relaunched, so launched_for is "checkin". */
    f = (struct fixture){ 0 };
    f.launch_pid = app;
    f.launch_reused = true;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    xpc_object_t r = checkin(c, app);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    CHECK(strcmp(xpc_dictionary_get_string(r, XQI_KEY_LAUNCHED_FOR), XQI_LAUNCHED_FOR_CHECKIN) == 0);
    stop(app);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

static void test_has_sockets_without_a_socket(void)
{
    struct fixture f;
    pid_t app = spawn_sleeper();

    /* Even if the job has no socket, an app that already holds one is still tracked. */
    f = (struct fixture){ 0 };
    f.launch_pid = app;
    f.no_socket = true;
    start_with(&f, 10);
    xpc_connection_t c = connect_to(&f);

    CHECK(xpc_dictionary_get_int64(checkin(c, app), XQI_KEY_ERROR) == ENOENT);

    xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(m, XQI_KEY_VERSION, XQI_PROTOCOL_VERSION);
    xpc_dictionary_set_string(m, XQI_KEY_OP, XQI_OP_CHECKIN);
    xpc_dictionary_set_int64(m, "test_pid", app);
    xpc_dictionary_set_bool(m, XQI_KEY_HAS_SOCKETS, true);
    xpc_object_t r = send_bounded(c, m);
    CHECK(xpc_dictionary_get_int64(r, XQI_KEY_ERROR) == 0);
    stop(app);
    CHECK(finished_within(&f, 5));
    finish_fixture(&f);
}

/* Resolver tests using an in-memory preference store. */
struct fake_prefs {
    NSString *_Nullable path;
    NSString *_Nullable bundle_id;
    NSString *_Nullable found_id;  /* Bundle ID passed to findApp, or nil if not called. */
    bool path_is_bundle;
};

static NSString *_Nullable resolve(struct fake_prefs *p, NSString *_Nullable *_Nonnull error)
{
    LSXResolver *r = [[LSXResolver alloc] init];

    r.readPref = ^NSString *_Nullable(NSString *key) {
        return [key isEqualToString:@LSX_PREF_APP_PATH] ? p->path : p->bundle_id;
    };
    r.findApp = ^NSString *_Nullable(NSString *id) {
        p->found_id = id;
        return [id isEqualToString:@"no.such.app"] ? nil : @"/Applications/Found.app";
    };
    r.isBundle = ^BOOL(NSString *path) {
        return p->path_is_bundle;
    };
    r.defaultBundleID = @"org.test.default";
    return lsx_resolve_app(r, error);
}

static void test_resolver(void)
{
    NSString *error = nil;
    NSString *_Nullable path;
    struct fake_prefs p;

    /* No preference: the default identifier. */
    p = (struct fake_prefs){ 0 };
    path = resolve(&p, &error);
    CHECK(path != nil && [p.found_id isEqualToString:@"org.test.default"]);

    /* An identifier preference replaces the default. */
    p = (struct fake_prefs){ .bundle_id = @"org.test.other" };
    path = resolve(&p, &error);
    CHECK(path != nil && [p.found_id isEqualToString:@"org.test.other"]);

    /* A path makes the identifier irrelevant. */
    p = (struct fake_prefs){ .path = @"/tmp/X.app", .bundle_id = @"org.test.other", .path_is_bundle = true };
    path = resolve(&p, &error);
    CHECK([path isEqualToString:@"/tmp/X.app"] && p.found_id == nil);

    /* Even when the path is not a valid bundle, resolution fails without falling back to the bundle identifier. */
    p = (struct fake_prefs){ .path = @"/tmp/X.app", .bundle_id = @"org.test.other", .path_is_bundle = false };
    path = resolve(&p, &error);
    CHECK(path == nil && error != nil && p.found_id == nil);

    /* An unknown identifier fails with a message. */
    p = (struct fake_prefs){ .bundle_id = @"no.such.app" };
    path = resolve(&p, &error);
    CHECK(path == nil && error != nil);
}

/* Creates <dir>/App.app with an Info.plist containing body and writes its path into out. */
static void make_app(const char *dir, const char *body, char *app, size_t size)
{
    char path[1024];

    snprintf(app, size, "%s/App.app", dir);
    snprintf(path, sizeof(path), "%s/Contents", app);
    mkdir(app, 0755);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/Contents/Info.plist", app);

    FILE *f = fopen(path, "w");
    if (f == NULL) {
        abort();
    }
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
            "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\"><dict>\n"
            "<key>CFBundleIdentifier</key><string>org.xquartz.test.app</string>\n%s\n"
            "</dict></plist>\n", body);
    fclose(f);
}

static void test_app_launch_protocol(void)
{
    static const struct {
        const char *body;
        int expected;
    } cases[] = {
        { "", 0 },
        { "<key>XQuartzInitProtocol</key><integer>1</integer>", 1 },
        { "<key>XQuartzInitProtocol</key><integer>2</integer>", 2 },
        { "<key>XQuartzInitProtocol</key><integer>0</integer>", 0 },
        { "<key>XQuartzInitProtocol</key><integer>-1</integer>", -1 },
        { "<key>XQuartzInitProtocol</key><string>1</string>", 0 },
        { "<key>XQuartzInitProtocol</key><true/>", 0 },
        { "<key>CFBundleVersion</key><string>26.1.99</string>", 0 },
    };
    const char *tmpdir = getenv("TMPDIR");
    char dir[1024];
    char sub[1100];
    char app[1200];

    snprintf(dir, sizeof(dir), "%s/lsx-test-app.XXXXXX",
             (tmpdir != NULL && tmpdir[0] != '\0') ? tmpdir : "/tmp");
    if (mkdtemp(dir) == NULL) {
        abort();
    }
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        /* CFBundle caches bundles by path, so give each test case its own directory. */
        snprintf(sub, sizeof(sub), "%s/%zu", dir, i);
        mkdir(sub, 0755);
        make_app(sub, cases[i].body, app, sizeof(app));
        int got = lsx_app_launch_protocol(@(app));
        if (got != cases[i].expected) {
            fprintf(stderr, "case %zu: got %d, expected %d\n", i, got, cases[i].expected);
        }
        CHECK(got == cases[i].expected);
    }
    CHECK(lsx_app_launch_protocol(@"/tmp/lsx-no-such-app.app") == 0);
    [NSFileManager.defaultManager removeItemAtPath:@(dir) error:nil];
}

static void test_spawn(void)
{
    char *ok[] = { "true", NULL };
    char *bad[] = { "false", NULL };
    char *missing[] = { "lsx-no-such-program", NULL };
    char *killed[] = { "sh", "-c", "kill -TERM $$", NULL };
    CHECK(lsx_spawn_and_wait(ok, environ) == 0);
    CHECK(lsx_spawn_and_wait(bad, environ) == 1);
    CHECK(lsx_spawn_and_wait(missing, environ) == 127);
    CHECK(lsx_spawn_and_wait(killed, environ) == 128 + SIGTERM);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    RUN(test_checkin_hands_off_the_socket);
    RUN(test_bad_requests);
    RUN(test_job_older_than_client);
    RUN(test_job_older_than_client_that_stays_connected);
    RUN(test_job_older_than_client_with_a_holder);
    RUN(test_client_library);
    RUN(test_client_library_errors);
    RUN(test_peer_other_than_launched_app);
    RUN(test_launched_app_exits_before_checkin);
    RUN(test_failed_launch_without_checkin);
    RUN(test_failed_launch_then_checkin);
    RUN(test_checkin_before_launch_result);
    RUN(test_has_sockets_and_plain_messages);
    RUN(test_dead_peer_and_early_checkins);
    RUN(test_two_early_checkins);
    RUN(test_too_many_early_checkins);
    RUN(test_launch_that_never_reports);
    RUN(test_checkin_after_early_launch_start);
    RUN(test_early_launch_then_failure);
    RUN(test_early_launch_never_reports_and_no_checkin);
    RUN(test_late_failed_launch);
    RUN(test_launch_that_never_reports_and_no_checkin);
    RUN(test_reused_app_is_launched_for_checkin);
    RUN(test_has_sockets_without_a_socket);
    RUN(test_resolver);
    RUN(test_app_launch_protocol);
    RUN(test_spawn);
    if (failures == 0) {
        printf("PASS\n");
    }
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

NS_ASSUME_NONNULL_END

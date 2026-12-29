/* SPDX-License-Identifier: MIT */

/* Exercises the privileged_startx XPC server over an anonymous listener with fixture scripts. */

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include "priv_server.h"
#include "xqi_privileged.h"

#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Deadline for event waits; only reached on a bug. */
#define WAIT_SECONDS 30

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

static char root[PATH_MAX];

static uint64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

struct fixture {
    char dir[PATH_MAX];
    char marks[PATH_MAX];
    char fifo[PATH_MAX];
    dispatch_queue_t queue;
    xpc_connection_t listener;
    xpc_endpoint_t endpoint;
    xqi_priv_server_t server;
    dispatch_semaphore_t exited;
    enum xqi_priv_exit_reason reason;
    uint64_t exit_ms;
};

static void on_exit_cb(enum xqi_priv_exit_reason reason, void *ctx)
{
    struct fixture *f = ctx;

    f->reason = reason;
    f->exit_ms = now_ms();
    dispatch_semaphore_signal(f->exited);
}

static void write_file(const char *path, const char *body, mode_t mode)
{
    FILE *fp = fopen(path, "w");

    if (fp == NULL) {
        perror(path);
        exit(2);
    }
    fputs(body, fp);
    fclose(fp);
    chmod(path, mode);
}

static void script(struct fixture *f, const char *name, const char *body)
{
    char path[PATH_MAX];
    char text[4096];

    snprintf(path, sizeof(path), "%s/%s", f->dir, name);
    snprintf(text, sizeof(text), "#!/bin/sh\nMARKS='%s'\nFIFO='%s'\n%s\n", f->marks, f->fifo, body);
    write_file(path, text, 0755);
}

/* A script that records its start, waits for the test to write a line to the FIFO, then records its end. */
static void gated_script(struct fixture *f)
{
    script(f, "10-gated", "echo start >> \"$MARKS\"; read line < \"$FIFO\"; echo end >> \"$MARKS\"");
}

static void start_fixture(struct fixture *f)
{
    static int n;

    memset(f, 0, sizeof(*f));
    snprintf(f->dir, sizeof(f->dir), "%s/scripts%d", root, n);
    snprintf(f->marks, sizeof(f->marks), "%s/marks%d", root, n);
    snprintf(f->fifo, sizeof(f->fifo), "%s/fifo%d", root, n);
    n++;
    mkdir(f->dir, 0755);
    close(open(f->marks, O_CREAT | O_WRONLY, 0644));
    mkfifo(f->fifo, 0600);

    f->queue = dispatch_queue_create("test.client", DISPATCH_QUEUE_SERIAL);
    f->exited = dispatch_semaphore_create(0);
    f->listener = xpc_connection_create(NULL, f->queue);
    f->endpoint = xpc_endpoint_create(f->listener);
}

static void serve(struct fixture *f, unsigned idle_ms, unsigned min_interval_ms)
{
    struct xqi_priv_config config = {
        .listener = f->listener,
        .script_dir = f->dir,
        .run = { 60, 1 },
        .idle_ms = idle_ms,
        .min_run_interval_ms = min_interval_ms,
        .on_exit = on_exit_cb,
        .ctx = f,
    };

    f->server = xqi_priv_server_start(&config);
}

static void finish_fixture(struct fixture *f)
{
    xqi_priv_server_stop(f->server);
}

static char *read_marks(struct fixture *f)
{
    static char buf[4096];
    FILE *fp = fopen(f->marks, "r");
    size_t n = 0;

    if (fp != NULL) {
        n = fread(buf, 1, sizeof(buf) - 1, fp);
        fclose(fp);
    }
    buf[n] = '\0';
    return buf;
}

static bool wait_for_marks(struct fixture *f, const char *expected)
{
    uint64_t deadline = now_ms() + WAIT_SECONDS * 1000;

    while (now_ms() < deadline) {
        if (strcmp(read_marks(f), expected) == 0) {
            return true;
        }
        usleep(1000);
    }
    return false;
}

/* Unblocks a gated script; open fails with ENXIO until the script opens the FIFO for reading. */
static bool release_gate(struct fixture *f)
{
    uint64_t deadline = now_ms() + WAIT_SECONDS * 1000;

    while (now_ms() < deadline) {
        int fd = open(f->fifo, O_WRONLY | O_NONBLOCK);

        if (fd >= 0) {
            bool wrote = write(fd, "go\n", 3) == 3;

            close(fd);
            return wrote;
        }
        usleep(1000);
    }
    return false;
}

struct answer {
    dispatch_semaphore_t done;
    xpc_object_t reply;
    uint64_t at_ms;
};

static xpc_connection_t connect_client(struct fixture *f)
{
    xpc_connection_t c = xpc_connection_create_from_endpoint(f->endpoint);

    xpc_connection_set_event_handler(c, ^(xpc_object_t event) {
        (void)event;
    });
    xpc_connection_set_target_queue(c, f->queue);
    xpc_connection_activate(c);
    return c;
}

static struct answer *send_request(xpc_connection_t c, struct fixture *f, int64_t version, const char *op)
{
    struct answer *a = calloc(1, sizeof(*a));
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);

    a->done = dispatch_semaphore_create(0);
    xpc_dictionary_set_int64(request, XQI_PRIVILEGED_KEY_VERSION, version);
    if (op != NULL) {
        xpc_dictionary_set_string(request, XQI_PRIVILEGED_KEY_OP, op);
    }
    xpc_connection_send_message_with_reply(c, request, f->queue, ^(xpc_object_t reply) {
        a->at_ms = now_ms();
        a->reply = xpc_retain(reply);
        dispatch_semaphore_signal(a->done);
    });
    return a;
}

static bool await(struct answer *a)
{
    return dispatch_semaphore_wait(a->done, dispatch_time(DISPATCH_TIME_NOW, WAIT_SECONDS * NSEC_PER_SEC)) == 0;
}

static int64_t answer_error(struct answer *a)
{
    if (a->reply == NULL) {
        return -2;
    }
    return xpc_get_type(a->reply) == XPC_TYPE_DICTIONARY ? xpc_dictionary_get_int64(a->reply, XQI_PRIVILEGED_KEY_ERROR)
                                                          : -1;
}

static bool wait_pending(struct fixture *f, size_t count)
{
    uint64_t deadline = now_ms() + WAIT_SECONDS * 1000;

    while (now_ms() < deadline) {
        if (xqi_priv_server_pending_count(f->server) == count) {
            return true;
        }
        usleep(1000);
    }
    return false;
}

/* Waits up to wait_ms for the exit callback. */
static bool exit_reported(struct fixture *f, unsigned wait_ms)
{
    return dispatch_semaphore_wait(f->exited, dispatch_time(DISPATCH_TIME_NOW, (int64_t)wait_ms * NSEC_PER_MSEC)) == 0;
}

static void test_run_replies_after_the_scripts_finish(void)
{
    struct fixture f;

    start_fixture(&f);
    script(&f, "10-a", "echo a >> \"$MARKS\"");
    serve(&f, 0, 0);

    xpc_connection_t c = connect_client(&f);
    struct answer *a = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);

    CHECK(await(a));
    CHECK(answer_error(a) == 0);
    CHECK(a->reply != NULL
          && xpc_dictionary_get_int64(a->reply, XQI_PRIVILEGED_KEY_VERSION) == XQI_PRIVILEGED_PROTOCOL_VERSION);
    /* The marker exists when the reply arrives, so the daemon replied after the script finished. */
    CHECK(strcmp(read_marks(&f), "a\n") == 0);
    xpc_connection_cancel(c);
    finish_fixture(&f);
}

static void test_script_failure_is_reported(void)
{
    struct fixture f;

    start_fixture(&f);
    script(&f, "10-fail", "echo broken; exit 4");
    serve(&f, 0, 0);

    xpc_connection_t c = connect_client(&f);
    struct answer *a = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);

    CHECK(await(a));
    CHECK(answer_error(a) == EIO);

    const char *message = xpc_dictionary_get_string(a->reply, XQI_PRIVILEGED_KEY_ERROR_MESSAGE);

    CHECK(message != NULL && strstr(message, "10-fail") != NULL && strstr(message, "status 4") != NULL);
    xpc_connection_cancel(c);
    finish_fixture(&f);
}

static void test_bad_requests_are_refused(void)
{
    struct fixture f;

    start_fixture(&f);
    script(&f, "10-a", "echo a >> \"$MARKS\"");
    serve(&f, 0, 0);

    xpc_connection_t c = connect_client(&f);
    struct answer *wrong_version = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION + 1, XQI_PRIVILEGED_OP_RUN);
    struct answer *wrong_op = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, "nonsense");
    struct answer *no_op = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, NULL);

    CHECK(await(wrong_version));
    CHECK(await(wrong_op));
    CHECK(await(no_op));
    CHECK(answer_error(wrong_version) == EPROTO);
    CHECK(answer_error(wrong_op) == EPROTO);
    CHECK(answer_error(no_op) == EPROTO);
    /* The reply to a refused request carries the daemon's version, so a client can tell it from an old daemon. */
    CHECK(xpc_dictionary_get_int64(wrong_version->reply, XQI_PRIVILEGED_KEY_VERSION) ==
          XQI_PRIVILEGED_PROTOCOL_VERSION);
    CHECK(strcmp(read_marks(&f), "") == 0);
    xpc_connection_cancel(c);
    finish_fixture(&f);
}

static void test_requests_during_a_run_share_one_later_run(void)
{
    struct fixture f;

    start_fixture(&f);
    gated_script(&f);
    serve(&f, 0, 0);

    xpc_connection_t c = connect_client(&f);
    struct answer *first = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);

    CHECK(wait_for_marks(&f, "start\n"));

    struct answer *second = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);
    struct answer *third = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);

    /* Both requests wait while the first run holds the gate. */
    CHECK(wait_pending(&f, 2));
    CHECK(release_gate(&f));
    CHECK(await(first));
    CHECK(answer_error(first) == 0);
    CHECK(wait_for_marks(&f, "start\nend\nstart\n"));
    CHECK(release_gate(&f));
    CHECK(await(second));
    CHECK(await(third));
    CHECK(answer_error(second) == 0);
    CHECK(answer_error(third) == 0);
    /* Two runs served three requests, and the runs did not overlap. */
    CHECK(strcmp(read_marks(&f), "start\nend\nstart\nend\n") == 0);
    xpc_connection_cancel(c);
    finish_fixture(&f);
}

static void test_a_disconnected_client_does_not_stop_the_run(void)
{
    struct fixture f;

    start_fixture(&f);
    gated_script(&f);
    serve(&f, 0, 0);

    xpc_connection_t c = connect_client(&f);

    send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);
    CHECK(wait_for_marks(&f, "start\n"));
    xpc_connection_cancel(c);
    CHECK(release_gate(&f));
    CHECK(wait_for_marks(&f, "start\nend\n"));

    /* The daemon still serves a new client. */
    xpc_connection_t c2 = connect_client(&f);
    struct answer *a = send_request(c2, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);

    CHECK(wait_for_marks(&f, "start\nend\nstart\n"));
    CHECK(release_gate(&f));
    CHECK(await(a));
    CHECK(answer_error(a) == 0);
    xpc_connection_cancel(c2);
    finish_fixture(&f);
}

static void test_minimum_interval_delays_the_next_run(void)
{
    struct fixture f;

    start_fixture(&f);
    script(&f, "10-a", "echo a >> \"$MARKS\"");
    serve(&f, 0, 400);

    xpc_connection_t c = connect_client(&f);
    uint64_t start = now_ms();
    struct answer *first = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);

    CHECK(await(first));

    struct answer *second = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);

    CHECK(await(second));
    CHECK(answer_error(second) == 0);
    /* The first run started after start, so the second run started at least 400 ms after start. */
    CHECK(second->at_ms - start >= 400);
    CHECK(strcmp(read_marks(&f), "a\na\n") == 0);
    xpc_connection_cancel(c);
    finish_fixture(&f);
}

static void test_idle_exit_after_the_last_request(void)
{
    struct fixture f;

    start_fixture(&f);
    script(&f, "10-a", "echo a >> \"$MARKS\"");
    serve(&f, 2000, 0);

    xpc_connection_t c = connect_client(&f);
    uint64_t sent = now_ms();
    struct answer *a = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);

    CHECK(await(a));
    CHECK(exit_reported(&f, WAIT_SECONDS * 1000));
    CHECK(f.reason == XQI_PRIV_EXIT_IDLE);
    /* The timer restarts when the run finishes, which is after the request left the client. */
    CHECK(f.exit_ms - sent >= 2000);
    xpc_connection_cancel(c);
    finish_fixture(&f);
}

static void test_no_idle_exit_while_a_run_is_active(void)
{
    struct fixture f;

    start_fixture(&f);
    gated_script(&f);
    serve(&f, 2000, 0);

    xpc_connection_t c = connect_client(&f);
    struct answer *a = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);

    CHECK(wait_for_marks(&f, "start\n"));
    /* The run lasts more than one idle period. Only an event can end this wait early, and none is allowed. */
    CHECK(!exit_reported(&f, 3000));
    CHECK(release_gate(&f));
    CHECK(await(a));
    CHECK(answer_error(a) == 0);
    CHECK(exit_reported(&f, WAIT_SECONDS * 1000));
    CHECK(f.reason == XQI_PRIV_EXIT_IDLE);
    xpc_connection_cancel(c);
    finish_fixture(&f);
}

static void test_terminate_waits_for_the_running_scripts(void)
{
    struct fixture f;

    start_fixture(&f);
    gated_script(&f);
    serve(&f, 0, 0);

    xpc_connection_t c = connect_client(&f);
    struct answer *running = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);

    CHECK(wait_for_marks(&f, "start\n"));

    struct answer *waiting = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);

    CHECK(wait_pending(&f, 1));
    xqi_priv_server_terminate(f.server);

    /* Queued requests fail immediately while running scripts keep the daemon alive. */
    CHECK(await(waiting));
    CHECK(answer_error(waiting) == ECANCELED);
    CHECK(!exit_reported(&f, 300));

    CHECK(release_gate(&f));
    CHECK(await(running));
    CHECK(answer_error(running) == 0);
    CHECK(exit_reported(&f, WAIT_SECONDS * 1000));
    CHECK(f.reason == XQI_PRIV_EXIT_TERMINATED);
    CHECK(strcmp(read_marks(&f), "start\nend\n") == 0);
    xpc_connection_cancel(c);
    finish_fixture(&f);
}

static void test_terminate_when_idle_reports_at_once(void)
{
    struct fixture f;

    start_fixture(&f);
    script(&f, "10-a", "echo a >> \"$MARKS\"");
    serve(&f, 0, 0);
    xqi_priv_server_terminate(f.server);
    CHECK(exit_reported(&f, WAIT_SECONDS * 1000));
    CHECK(f.reason == XQI_PRIV_EXIT_TERMINATED);
    finish_fixture(&f);
}

static void test_ping_counts_as_activity(void)
{
    struct fixture f;

    start_fixture(&f);
    script(&f, "10-a", "echo a >> \"$MARKS\"");
    serve(&f, 6000, 0);

    uint64_t started = now_ms();
    xpc_connection_t c = connect_client(&f);

    /* Send a ping one third into the idle window; the idle timer must reset from the ping. */
    while (now_ms() - started < 2000) {
        usleep(1000);
    }

    uint64_t sent = now_ms();
    struct answer *a = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_PING);

    CHECK(await(a));
    CHECK(answer_error(a) == 0);
    CHECK(exit_reported(&f, WAIT_SECONDS * 1000));
    CHECK(f.reason == XQI_PRIV_EXIT_IDLE);
    CHECK(f.exit_ms - sent >= 6000);
    xpc_connection_cancel(c);
    finish_fixture(&f);
}

static void test_listener_failure_is_reported(void)
{
    struct fixture f;

    start_fixture(&f);
    script(&f, "10-a", "echo a >> \"$MARKS\"");
    serve(&f, 0, 0);
    xpc_connection_cancel(f.listener);
    CHECK(exit_reported(&f, WAIT_SECONDS * 1000));
    CHECK(f.reason == XQI_PRIV_EXIT_LISTENER_INVALID);
    finish_fixture(&f);
}

static void test_ping_replies_without_running_scripts(void)
{
    struct fixture f;

    start_fixture(&f);
    script(&f, "10-a", "echo a >> \"$MARKS\"");
    serve(&f, 0, 0);

    xpc_connection_t c = connect_client(&f);
    struct answer *a = send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_PING);

    CHECK(await(a));
    CHECK(answer_error(a) == 0);
    CHECK(a->reply != NULL
          && xpc_dictionary_get_int64(a->reply, XQI_PRIVILEGED_KEY_VERSION) == XQI_PRIVILEGED_PROTOCOL_VERSION);
    CHECK(strcmp(read_marks(&f), "") == 0);
    xpc_connection_cancel(c);
    finish_fixture(&f);
}

static void test_listener_failure_waits_for_the_running_scripts(void)
{
    struct fixture f;

    start_fixture(&f);
    gated_script(&f);
    serve(&f, 0, 0);

    xpc_connection_t c = connect_client(&f);

    send_request(c, &f, XQI_PRIVILEGED_PROTOCOL_VERSION, XQI_PRIVILEGED_OP_RUN);
    CHECK(wait_for_marks(&f, "start\n"));
    xpc_connection_cancel(f.listener);

    /* The exit would orphan the running script, so no report comes until the script ends. */
    CHECK(!exit_reported(&f, 300));
    CHECK(release_gate(&f));
    CHECK(exit_reported(&f, WAIT_SECONDS * 1000));
    CHECK(f.reason == XQI_PRIV_EXIT_LISTENER_INVALID);
    CHECK(strcmp(read_marks(&f), "start\nend\n") == 0);
    xpc_connection_cancel(c);
    finish_fixture(&f);
}

int main(void)
{
    /* A write to a FIFO whose reader exited must fail with an error instead of ending the test. */
    signal(SIGPIPE, SIG_IGN);

    const char *tmp = getenv("TMPDIR");
    char tmpl[PATH_MAX];

    snprintf(tmpl, sizeof(tmpl), "%s/xqi_xpc_test.XXXXXX", tmp != NULL && tmp[0] != '\0' ? tmp : "/tmp");
    if (mkdtemp(tmpl) == NULL) {
        perror("mkdtemp");
        return 2;
    }
    if (realpath(tmpl, root) == NULL) {
        perror("realpath");
        return 2;
    }

    /* Skip cleanly if a parent of TMPDIR fails the runner's ancestor trust check. */
    char probe[PATH_MAX];

    snprintf(probe, sizeof(probe), "%s/probe", root);
    if (mkdir(probe, 0755) != 0) {
        perror("mkdir");
        return 2;
    }
    if (xqi_run_scripts(probe, NULL, NULL, 0) == EPERM) {
        rmdir(probe);
        rmdir(root);
        fprintf(stderr, "SKIP: a parent of TMPDIR is not owned by root or this user, or others can write it\n");
        return 77;
    }
    rmdir(probe);

    RUN(test_run_replies_after_the_scripts_finish);
    RUN(test_ping_replies_without_running_scripts);
    RUN(test_script_failure_is_reported);
    RUN(test_bad_requests_are_refused);
    RUN(test_requests_during_a_run_share_one_later_run);
    RUN(test_a_disconnected_client_does_not_stop_the_run);
    RUN(test_minimum_interval_delays_the_next_run);
    RUN(test_idle_exit_after_the_last_request);
    RUN(test_no_idle_exit_while_a_run_is_active);
    RUN(test_terminate_waits_for_the_running_scripts);
    RUN(test_listener_failure_waits_for_the_running_scripts);
    RUN(test_terminate_when_idle_reports_at_once);
    RUN(test_ping_counts_as_activity);
    RUN(test_listener_failure_is_reported);

    char cmd[PATH_MAX + 16];

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    if (failures == 0) {
        system(cmd);
    } else {
        fprintf(stderr, "%d check(s) failed; fixtures kept in %s\n", failures, root);
    }
    return failures == 0 ? 0 : 1;
}

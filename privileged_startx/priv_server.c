/* SPDX-License-Identifier: MIT */

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include "priv_server.h"

#include "xqi_log.h"
#include "xqi_privileged.h"

#include <dispatch/dispatch.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_PENDING 64

#define NSEC_PER_MSEC_U 1000000ull

/*
 * Two serial queues: ctl owns the listener, peers, timers, and all mutable state (never blocks); runq executes one
 * script batch at a time. Requests arriving during a batch wait in pending and share one subsequent batch.
 */
struct waiter {
    xpc_object_t reply;
    struct waiter *next;
};

struct xqi_priv_server {
    struct xqi_priv_config cfg;
    char *script_dir;
    dispatch_queue_t ctl;
    dispatch_queue_t runq;
    dispatch_source_t idle_timer;
    dispatch_source_t flush_timer;

    /* The fields below belong to the control queue. */
    struct waiter *pending_head;
    struct waiter *pending_tail;
    size_t pending_count;
    bool running;
    bool start_scheduled;
    bool terminating;
    bool exited;
    bool exit_requested;
    bool exit_flushing;
    enum xqi_priv_exit_reason exit_reason;
    unsigned unflushed_replies;
    uint64_t last_start_ns;
    uint64_t last_activity_ns;
};

static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_UPTIME_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static bool is_busy(const struct xqi_priv_server *s)
{
    return s->running || s->start_scheduled || s->pending_count > 0;
}

static void request_exit(struct xqi_priv_server *s, enum xqi_priv_exit_reason reason);
static void try_exit(struct xqi_priv_server *s);

static void send_reply(struct xqi_priv_server *s, xpc_object_t reply, int error, const char *message)
{
    xpc_dictionary_set_int64(reply, XQI_PRIVILEGED_KEY_VERSION, XQI_PRIVILEGED_PROTOCOL_VERSION);
    xpc_dictionary_set_int64(reply, XQI_PRIVILEGED_KEY_ERROR, error);
    if (error != 0 && message != NULL) {
        xpc_dictionary_set_string(reply, XQI_PRIVILEGED_KEY_ERROR_MESSAGE, message);
    }
    xpc_connection_t peer = xpc_dictionary_get_remote_connection(reply);
    if (peer != NULL) {
        s->unflushed_replies++;
        xpc_connection_send_message(peer, reply);
        /* Barrier blocks run on an unspecified queue, so hop back to ctl before touching state. */
        xpc_connection_send_barrier(peer, ^{
            dispatch_async(s->ctl, ^{
                s->unflushed_replies--;
                if (s->unflushed_replies == 0 && s->exit_requested) {
                    try_exit(s);
                }
            });
        });
    }
    xpc_release(reply);
}

static void report_exit(struct xqi_priv_server *s, enum xqi_priv_exit_reason reason)
{
    if (s->exited) {
        return;
    }
    s->exited = true;
    dispatch_source_set_timer(s->idle_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    if (s->flush_timer != NULL) {
        dispatch_source_cancel(s->flush_timer);
        dispatch_release(s->flush_timer);
        s->flush_timer = NULL;
    }
    if (s->cfg.on_exit != NULL) {
        s->cfg.on_exit(reason, s->cfg.ctx);
    }
}

static void cancel_pending(struct xqi_priv_server *s)
{
    struct waiter *w = s->pending_head;

    s->pending_head = NULL;
    s->pending_tail = NULL;
    s->pending_count = 0;
    while (w != NULL) {
        struct waiter *next = w->next;

        send_reply(s, w->reply, ECANCELED, "daemon is shutting down");
        free(w);
        w = next;
    }
}

/*
 * Wait for running scripts (so exiting does not orphan them) and for sent replies to flush before reporting exit.
 * The deadline bounds the wait if a peer never completes its barrier.
 */
static void try_exit(struct xqi_priv_server *s)
{
    if (!s->exit_requested || s->exited || s->running) {
        return;
    }
    if (s->unflushed_replies == 0) {
        report_exit(s, s->exit_reason);
        return;
    }
    if (s->exit_flushing) {
        return;
    }
    s->exit_flushing = true;

    s->flush_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, s->ctl);
    dispatch_source_set_event_handler(s->flush_timer, ^{
        report_exit(s, s->exit_reason);
    });
    dispatch_source_set_timer(s->flush_timer,
                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)XQI_EXIT_FLUSH_SECONDS * (int64_t)NSEC_PER_SEC),
                              DISPATCH_TIME_FOREVER, 10000000);
    dispatch_activate(s->flush_timer);
}

static void request_exit(struct xqi_priv_server *s, enum xqi_priv_exit_reason reason)
{
    if (s->exited || s->exit_requested) {
        return;
    }
    s->exit_requested = true;
    s->exit_reason = reason;
    cancel_pending(s);
    try_exit(s);
}

static void arm_idle_timer(struct xqi_priv_server *s)
{
    uint64_t idle = (uint64_t)s->cfg.idle_ms * NSEC_PER_MSEC_U;

    s->last_activity_ns = now_ns();
    if (idle != 0 && !s->exited) {
        dispatch_source_set_timer(s->idle_timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)idle), DISPATCH_TIME_FOREVER,
                                  idle / 10);
    }
}

static void idle_fired(struct xqi_priv_server *s)
{
    uint64_t idle = (uint64_t)s->cfg.idle_ms * NSEC_PER_MSEC_U;

    /* Recheck state in case a request arrived while the timer was firing. */
    if (s->exited || s->exit_requested || is_busy(s)) {
        return;
    }
    uint64_t elapsed = now_ns() - s->last_activity_ns;
    if (elapsed < idle) {
        dispatch_source_set_timer(s->idle_timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(idle - elapsed)),
                                  DISPATCH_TIME_FOREVER, idle / 10);
        return;
    }
    xqi_log_info("idle for %u ms, exiting", s->cfg.idle_ms);
    request_exit(s, XQI_PRIV_EXIT_IDLE);
}

static void maybe_start(struct xqi_priv_server *s);

static void finish_batch(struct xqi_priv_server *s, struct waiter *batch, int rc, char *message)
{
    while (batch != NULL) {
        struct waiter *w = batch;

        batch = w->next;
        send_reply(s, w->reply, rc, message);
        free(w);
    }
    free(message);
    s->running = false;
    xpc_transaction_end();
    if (s->exit_requested) {
        try_exit(s);
    } else if (s->pending_count > 0) {
        maybe_start(s);
    } else {
        arm_idle_timer(s);
    }
}

static void start_batch(struct xqi_priv_server *s)
{
    struct waiter *batch = s->pending_head;

    s->pending_head = NULL;
    s->pending_tail = NULL;
    s->pending_count = 0;
    s->running = true;
    s->last_start_ns = now_ns();
    /* Keep launchd from killing the daemon mid-batch even if all clients disconnect. */
    xpc_transaction_begin();

    dispatch_async(s->runq, ^{
        char err[XQI_RUN_ERROR_SIZE];
        int rc = xqi_run_scripts(s->script_dir, &s->cfg.run, err, sizeof(err));
        char *message = rc != 0 ? strdup(err) : NULL;

        dispatch_async(s->ctl, ^{
            finish_batch(s, batch, rc, message);
        });
    });
}

static void maybe_start(struct xqi_priv_server *s)
{
    if (s->exit_requested || s->running || s->start_scheduled || s->pending_count == 0) {
        return;
    }

    uint64_t interval = (uint64_t)s->cfg.min_run_interval_ms * NSEC_PER_MSEC_U;
    uint64_t now = now_ns();

    if (s->last_start_ns != 0 && now < s->last_start_ns + interval) {
        s->start_scheduled = true;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(s->last_start_ns + interval - now)), s->ctl, ^{
            s->start_scheduled = false;
            maybe_start(s);
        });
        return;
    }
    start_batch(s);
}

static void handle_request(struct xqi_priv_server *s, xpc_object_t request)
{
    xpc_object_t reply = xpc_dictionary_create_reply(request);

    if (reply == NULL) {
        return;
    }

    int64_t version = xpc_dictionary_get_int64(request, XQI_PRIVILEGED_KEY_VERSION);
    const char *op = xpc_dictionary_get_string(request, XQI_PRIVILEGED_KEY_OP);

    if (version != XQI_PRIVILEGED_PROTOCOL_VERSION) {
        send_reply(s, reply, EPROTO, "unsupported protocol version");
        return;
    }
    bool run = op != NULL && strcmp(op, XQI_PRIVILEGED_OP_RUN) == 0;

    if (!run && (op == NULL || strcmp(op, XQI_PRIVILEGED_OP_PING) != 0)) {
        send_reply(s, reply, EPROTO, "unsupported operation");
        return;
    }
    /* Daemon is exiting; starting a new batch would orphan its scripts. */
    if (s->exit_requested) {
        send_reply(s, reply, ECANCELED, "daemon is shutting down");
        return;
    }
    if (!run) {
        /* Clients ping before running; reset the idle timer so the daemon does not exit between the two. */
        if (!is_busy(s)) {
            arm_idle_timer(s);
        }
        send_reply(s, reply, 0, NULL);
        return;
    }
    if (s->pending_count >= MAX_PENDING) {
        send_reply(s, reply, EAGAIN, "too many pending requests");
        return;
    }

    struct waiter *w = calloc(1, sizeof(*w));

    if (w == NULL) {
        send_reply(s, reply, ENOMEM, "out of memory");
        return;
    }
    w->reply = reply;
    if (s->pending_tail != NULL) {
        s->pending_tail->next = w;
    } else {
        s->pending_head = w;
    }
    s->pending_tail = w;
    s->pending_count++;

    /* A pending request keeps the daemon busy. The timer restarts when the run finishes. */
    dispatch_source_set_timer(s->idle_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    maybe_start(s);
}

static void handle_peer(struct xqi_priv_server *s, xpc_connection_t peer)
{
    /* Plain C blocks do not retain XPC objects. The invalid event releases the peer. */
    xpc_retain(peer);
    xpc_connection_set_target_queue(peer, s->ctl);
    xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
        xpc_type_t type = xpc_get_type(event);

        if (type == XPC_TYPE_DICTIONARY) {
            handle_request(s, event);
        } else if (type == XPC_TYPE_ERROR && event == XPC_ERROR_CONNECTION_INVALID) {
            xpc_release(peer);
        }
    });
    xpc_connection_activate(peer);
}

xqi_priv_server_t xqi_priv_server_start(const struct xqi_priv_config *config)
{
    struct xqi_priv_server *s = calloc(1, sizeof(*s));

    if (s == NULL) {
        return NULL;
    }
    s->cfg = *config;
    s->script_dir = strdup(config->script_dir);
    if (s->script_dir == NULL) {
        free(s);
        return NULL;
    }
    s->ctl = dispatch_queue_create("privileged_startx.control", DISPATCH_QUEUE_SERIAL);
    s->runq = dispatch_queue_create("privileged_startx.run", DISPATCH_QUEUE_SERIAL);

    s->idle_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, s->ctl);
    dispatch_source_set_event_handler(s->idle_timer, ^{
        idle_fired(s);
    });
    dispatch_source_set_timer(s->idle_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    dispatch_activate(s->idle_timer);

    dispatch_async(s->ctl, ^{
        arm_idle_timer(s);
    });

    xpc_connection_t listener = s->cfg.listener;

    xpc_connection_set_target_queue(listener, s->ctl);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t event) {
        xpc_type_t type = xpc_get_type(event);

        if (type == XPC_TYPE_CONNECTION) {
            handle_peer(s, event);
        } else if (type == XPC_TYPE_ERROR && event == XPC_ERROR_CONNECTION_INVALID && !s->terminating && !s->exited) {
            xqi_log_error("XPC listener became invalid");
            request_exit(s, XQI_PRIV_EXIT_LISTENER_INVALID);
        }
    });
    xpc_connection_activate(listener);
    return s;
}

void xqi_priv_server_terminate(xqi_priv_server_t s)
{
    dispatch_async(s->ctl, ^{
        s->terminating = true;
        request_exit(s, XQI_PRIV_EXIT_TERMINATED);
    });
}

size_t xqi_priv_server_pending_count(xqi_priv_server_t s)
{
    __block size_t count = 0;

    dispatch_assert_queue_not(s->ctl);
    dispatch_sync(s->ctl, ^{
        count = s->pending_count;
    });
    return count;
}

void xqi_priv_server_stop(xqi_priv_server_t s)
{
    dispatch_assert_queue_not(s->ctl);
    dispatch_sync(s->ctl, ^{
        s->exited = true;
        s->exit_requested = true;
        s->terminating = true;
        cancel_pending(s);
        dispatch_source_set_timer(s->idle_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
        if (s->flush_timer != NULL) {
            dispatch_source_cancel(s->flush_timer);
            dispatch_release(s->flush_timer);
            s->flush_timer = NULL;
        }
        xpc_connection_cancel(s->cfg.listener);
    });
}

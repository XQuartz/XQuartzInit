/* SPDX-License-Identifier: MIT */

#ifndef XQI_PRIV_SERVER_H
#define XQI_PRIV_SERVER_H

#include <stddef.h>
#include <xpc/xpc.h>

#include "runner.h"

/* Maximum wait for pending replies to flush before reporting exit. */
#define XQI_EXIT_FLUSH_SECONDS 5

enum xqi_priv_exit_reason {
    XQI_PRIV_EXIT_IDLE,             /* No request arrived for idle_ms. */
    XQI_PRIV_EXIT_TERMINATED,       /* xqi_priv_server_terminate finished its current run. */
    XQI_PRIV_EXIT_LISTENER_INVALID, /* Listener invalidated (e.g., unknown Mach service). */
};

struct xqi_priv_config {
    xpc_connection_t listener;      /* Inactive listener; the server activates it. */
    const char *script_dir;
    struct xqi_run_options run;
    unsigned idle_ms;               /* 0 turns idle exit off. */
    unsigned min_run_interval_ms;   /* Minimum time between the starts of two script runs. */
    /* Called once, on the server's control queue, when the process should exit. */
    void (*on_exit)(enum xqi_priv_exit_reason reason, void *ctx);
    void *ctx;
};

typedef struct xqi_priv_server *xqi_priv_server_t;

/* Starts serving requests on the listener. The server never frees itself. */
xqi_priv_server_t xqi_priv_server_start(const struct xqi_priv_config *config);

/* Refuses new requests, waits for any running batch to finish, then reports XQI_PRIV_EXIT_TERMINATED. */
void xqi_priv_server_terminate(xqi_priv_server_t server);

/* Test support: returns the number of queued requests. Must not be called on the control queue. */
size_t xqi_priv_server_pending_count(xqi_priv_server_t server);

/* Test support: stops the listener and timers immediately without reporting exit. Must not be called on ctl. */
void xqi_priv_server_stop(xqi_priv_server_t server);

#endif

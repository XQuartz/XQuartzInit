/* Copyright (c) 2008 Apple Inc.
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

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include <dispatch/dispatch.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xpc/xpc.h>

#include "priv_server.h"
#include "runner.h"
#include "xqi_privileged.h"

/*
 * A request may wait for an active batch plus its own batch, each bounded by XQI_BATCH_SECONDS + kill grace, with a
 * 1 s minimum interval between starts.
 */
#define RUN_TIMEOUT_SECONDS (2 * (XQI_BATCH_SECONDS + XQI_SCRIPT_KILL_GRACE_SECONDS) + 60)

/* An older MIG daemon never answers XPC, so ping distinguishes an old daemon from a busy one. */
#define PING_TIMEOUT_SECONDS 10

/*
 * A shutting-down daemon refuses requests until its running batch finishes and it exits, after which launchd starts a
 * new instance. The retry count covers the job's ExitTimeOut.
 */
#define REFUSED_RETRIES (XQI_BATCH_SECONDS + XQI_SCRIPT_KILL_GRACE_SECONDS + XQI_EXIT_FLUSH_SECONDS + 60)

enum outcome {
    OUTCOME_OK,
    OUTCOME_FAILED,      /* Daemon replied with an error or is not loaded. */
    OUTCOME_UNREACHABLE, /* Connection interrupted; a daemon that just exited will be replaced on retry. */
    OUTCOME_REFUSED,     /* Daemon is shutting down or busy; a later request may succeed. */
    OUTCOME_TIMEOUT,
};

/*
 * The reply block may fire after a timeout, so state, queue, connection, and semaphore are intentionally retained for
 * the life of this short-lived client. Retries bound the total allocation.
 */
struct request_state {
    dispatch_semaphore_t done;
    enum outcome outcome;
    char message[1024];
};

static enum outcome request_once(const char *op, unsigned timeout_seconds, char *message, size_t message_size)
{
    dispatch_queue_t queue = dispatch_queue_create("privileged_startx.client", DISPATCH_QUEUE_SERIAL);
    struct request_state *state = calloc(1, sizeof(*state));

    if (state == NULL) {
        snprintf(message, message_size, "out of memory");
        return OUTCOME_FAILED;
    }
    state->done = dispatch_semaphore_create(0);
    state->outcome = OUTCOME_FAILED;

    xpc_connection_t connection = xpc_connection_create_mach_service(XQI_PRIVILEGED_SERVICE, queue, 0);

    xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
        (void)event;
    });
    xpc_connection_activate(connection);

    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);

    xpc_dictionary_set_int64(request, XQI_PRIVILEGED_KEY_VERSION, XQI_PRIVILEGED_PROTOCOL_VERSION);
    xpc_dictionary_set_string(request, XQI_PRIVILEGED_KEY_OP, op);

    xpc_connection_send_message_with_reply(connection, request, queue, ^(xpc_object_t reply) {
        if (xpc_get_type(reply) == XPC_TYPE_ERROR) {
            if (reply != XPC_ERROR_CONNECTION_INVALID) {
                state->outcome = OUTCOME_UNREACHABLE;
            }
            snprintf(state->message, sizeof(state->message), "cannot reach %s: %s", XQI_PRIVILEGED_SERVICE,
                     reply == XPC_ERROR_CONNECTION_INVALID ? "the daemon is not loaded"
                                                           : "the connection to the daemon was interrupted");
        } else if (xpc_get_type(reply) != XPC_TYPE_DICTIONARY) {
            snprintf(state->message, sizeof(state->message), "unexpected reply from the daemon");
        } else if (xpc_dictionary_get_int64(reply, XQI_PRIVILEGED_KEY_VERSION) == 0) {
            snprintf(state->message, sizeof(state->message), "the daemon does not speak this protocol");
        } else {
            int64_t error = xpc_dictionary_get_int64(reply, XQI_PRIVILEGED_KEY_ERROR);
            const char *text = xpc_dictionary_get_string(reply, XQI_PRIVILEGED_KEY_ERROR_MESSAGE);

            if (error == 0) {
                state->outcome = OUTCOME_OK;
            } else {
                if (error == ECANCELED || error == EAGAIN) {
                    state->outcome = OUTCOME_REFUSED;
                }
                snprintf(state->message, sizeof(state->message), "%s", text != NULL ? text : strerror((int)error));
            }
        }
        dispatch_semaphore_signal(state->done);
    });
    xpc_release(request);

    dispatch_time_t limit = dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeout_seconds * (int64_t)NSEC_PER_SEC);
    enum outcome outcome;

    if (dispatch_semaphore_wait(state->done, limit) != 0) {
        snprintf(message, message_size, "no reply from daemon after %u seconds", timeout_seconds);
        outcome = OUTCOME_TIMEOUT;
    } else {
        snprintf(message, message_size, "%s", state->message);
        outcome = state->outcome;
    }
    xpc_connection_cancel(connection);
    return outcome;
}

static enum outcome request(const char *op, unsigned timeout_seconds, char *message, size_t message_size)
{
    enum outcome outcome = request_once(op, timeout_seconds, message, message_size);

    /* Retry once immediately in case the daemon just exited and launchd needs to start a new one. */
    if (outcome == OUTCOME_UNREACHABLE) {
        outcome = request_once(op, timeout_seconds, message, message_size);
    }
    /* A shutting-down daemon may exit between retries, so keep retrying while interrupted. */
    bool refused = outcome == OUTCOME_REFUSED;

    for (int retries = 0; refused && retries < REFUSED_RETRIES; retries++) {
        sleep(1);
        outcome = request_once(op, timeout_seconds, message, message_size);
        refused = outcome == OUTCOME_REFUSED || outcome == OUTCOME_UNREACHABLE;
    }
    return outcome;
}

int client_main(void)
{
    char message[1024] = "";
    enum outcome outcome = request(XQI_PRIVILEGED_OP_PING, PING_TIMEOUT_SECONDS, message, sizeof(message));

    if (outcome == OUTCOME_TIMEOUT) {
        snprintf(message, sizeof(message),
                 "no reply from %s: daemon may be outdated or unresponsive; reload its launchd job",
                 XQI_PRIVILEGED_SERVICE);
    }
    if (outcome == OUTCOME_OK) {
        outcome = request(XQI_PRIVILEGED_OP_RUN, RUN_TIMEOUT_SECONDS, message, sizeof(message));
    }
    if (outcome != OUTCOME_OK) {
        fprintf(stderr, "privileged_startx: %s\n", message);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

/* Copyright (c) 2008-2011 Apple Inc.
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

#include <errno.h>
#include <launch.h>
#include <mach/mach.h>
#include <mach/mach_error.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xpc/xpc.h>

#include "runner.h"
#include "xqi_log.h"

#include "privileged_startx.h"
#include "privileged_startxServer.h"
#include "server.h"

union MaxMsgSize {
    union __RequestUnion__privileged_startx_subsystem req;
    union __ReplyUnion__privileged_startx_subsystem rep;
};

#ifdef LAUNCH_JOBKEY_MACHSERVICES
#include <pthread.h>
static void* idle_thread(void* param __attribute__((unused)));

/* globals to trigger idle exit */
#define DEFAULT_IDLE_TIMEOUT 60 /* 60 second timeout, then the server exits */

struct idle_globals idle_globals;
#endif

#ifndef SCRIPTDIR
#define SCRIPTDIR "/usr/X11/lib/X11/xinit/privileged_startx.d"
#endif

/* Default script dir */
const char *script_dir = SCRIPTDIR;

/* A script that runs longer than this is killed, so that it cannot block every later request. */
unsigned script_timeout = XQI_SCRIPT_WATCHDOG_SECONDS;

#ifndef LAUNCH_JOBKEY_MACHSERVICES
static mach_port_t checkin_or_register(char *bname) {
    kern_return_t kr;
    mach_port_t mp;

    /* If we're started by launchd or the old mach_init */
    kr = bootstrap_check_in(bootstrap_port, bname, &mp);
    if (kr == KERN_SUCCESS)
        return mp;

    /* We probably were not started by launchd or the old mach_init */
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mp);
    if (kr != KERN_SUCCESS) {
        xqi_log_error("mach_port_allocate(): %s", mach_error_string(kr));
        exit(EXIT_FAILURE);
    }

    kr = mach_port_insert_right(mach_task_self(), mp, mp, MACH_MSG_TYPE_MAKE_SEND);
    if (kr != KERN_SUCCESS) {
        xqi_log_error("mach_port_insert_right(): %s", mach_error_string(kr));
        exit(EXIT_FAILURE);
    }

    kr = bootstrap_register(bootstrap_port, bname, mp);
    if (kr != KERN_SUCCESS) {
        xqi_log_error("bootstrap_register(): %s", mach_error_string(kr));
        exit(EXIT_FAILURE);
    }

    return mp;
}
#endif

#ifdef LAUNCH_JOBKEY_MACHSERVICES
uint64_t idle_clock_ns(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC);
}

static void idle_touch(void) {
    atomic_store(&idle_globals.lastmsg, idle_clock_ns());
}

static long idle_seconds(void) {
    /* Read lastmsg first. A stamp that lands after the read cannot be newer than the clock read that follows it. */
    uint64_t last = atomic_load(&idle_globals.lastmsg);
    uint64_t now = idle_clock_ns();
    return (long)((now - last) / NSEC_PER_SEC);
}
#endif

/* The job sets EnableTransactions, so launchd may kill it whenever no transaction is open. */
static bool transaction_open;

static boolean_t request_demux(mach_msg_header_t *in, mach_msg_header_t *out) {
    xpc_transaction_begin();
    transaction_open = true;
    return privileged_startx_server(in, out);
}

int server_main(const char *dir) {
    mach_msg_size_t mxmsgsz = sizeof(union MaxMsgSize) + MAX_TRAILER_SIZE;
    mach_port_t mp;
    kern_return_t kr;
#ifdef LAUNCH_JOBKEY_MACHSERVICES
    long idle_timeout = DEFAULT_IDLE_TIMEOUT;
#endif

    launch_data_t config = NULL, checkin = NULL, label = NULL;
    const char *labelstr = BUNDLE_ID_PREFIX".privileged_startx";

    checkin = launch_data_new_string(LAUNCH_KEY_CHECKIN);
    if (!checkin) {
        xqi_log_error("unable to create launchd checkin string");
        exit(EXIT_FAILURE);
    }

    config = launch_msg(checkin);
    if (!config) {
        xqi_log_error("could not send a message to launchd");
        exit(EXIT_FAILURE);
    }

    if (launch_data_get_type(config) == LAUNCH_DATA_ERRNO) {
        xqi_log_error("launchd checkin failed with error: %d %s",
                      launch_data_get_errno(config), strerror(launch_data_get_errno(config)));
        exit(EXIT_FAILURE);
    }

    if(dir) {
        script_dir = dir;
        xqi_log_debug("script directory set: %s", script_dir);
    }

    label = launch_data_dict_lookup(config, LAUNCH_JOBKEY_LABEL);
    if (label) {
        labelstr = launch_data_get_string(label);
    }

    xqi_log_init(labelstr, "privileged_startx");

#ifdef LAUNCH_JOBKEY_MACHSERVICES
    launch_data_t tmv;
    tmv = launch_data_dict_lookup(config, LAUNCH_JOBKEY_TIMEOUT);
    if (tmv) {
        idle_timeout = launch_data_get_integer(tmv);
        xqi_log_debug("idle timeout set: %ld seconds", idle_timeout);
    }

    launch_data_t svc;
    svc = launch_data_dict_lookup(config, LAUNCH_JOBKEY_MACHSERVICES);
    if (!svc) {
        xqi_log_error("no mach services");
        exit(EXIT_FAILURE);
    }

    svc = launch_data_dict_lookup(svc, BOOTSTRAP_NAME);
    if (!svc) {
        xqi_log_error("no mach service: %s", BOOTSTRAP_NAME);
        exit(EXIT_FAILURE);
    }

    mp = launch_data_get_machport(svc);
#else
    mp = checkin_or_register(BUNDLE_ID_PREFIX".privileged_startx");
#endif

    if (mp == MACH_PORT_NULL) {
        xqi_log_error("NULL mach service: %s", BOOTSTRAP_NAME);
        exit(EXIT_FAILURE);
    }

    /* insert a send right so we can send our idle exit message */
    kr = mach_port_insert_right(mach_task_self(), mp, mp,
                                MACH_MSG_TYPE_MAKE_SEND);
    if (kr != KERN_SUCCESS) {
        xqi_log_error("send right failed: %s", mach_error_string(kr));
        exit(EXIT_FAILURE);
    }

#ifdef LAUNCH_JOBKEY_MACHSERVICES
    /* spawn a thread to monitor our idle timeout */
    pthread_t thread;
    idle_globals.mp = mp;
    idle_globals.timeout = idle_timeout;
    idle_touch();
    pthread_create(&thread, NULL, &idle_thread, NULL);
#endif

    /* Main event loop. A transaction covers each request from dispatch until its reply is sent. */
    for (;;) {
        kr = mach_msg_server_once(request_demux, mxmsgsz, mp, 0);
        if (transaction_open) {
            xpc_transaction_end();
            transaction_open = false;
        }

        /* A client that gave up or sent an oversized message must not stop the daemon. */
        if (kr == MACH_SEND_INVALID_DEST || kr == MACH_RCV_TOO_LARGE) {
            xqi_log_error("mach_msg_server_once(mp): %s", mach_error_string(kr));
            continue;
        }
        if (kr != KERN_SUCCESS) {
            xqi_log_error("mach_msg_server_once(mp): %s", mach_error_string(kr));
            exit(EXIT_FAILURE);
        }
    }
}

static kern_return_t run_scripts(void) {
    char err[XQI_RUN_ERROR_SIZE];
    struct xqi_run_options opts = { .watchdog_seconds = script_timeout };

    /* With SIGCHLD ignored, waitpid() cannot return the exit status of a script. */
    signal(SIGCHLD, SIG_DFL);

    if (xqi_run_scripts(script_dir, &opts, err, sizeof(err)) != 0) {
        xqi_log_error("do_privileged_startx: %s", err);
        return KERN_FAILURE;
    }
    return KERN_SUCCESS;
}

kern_return_t do_privileged_startx(mach_port_t test_port __attribute__((unused))) {
#ifdef LAUNCH_JOBKEY_MACHSERVICES
    /* The idle timer must measure time since the request ended. Scripts can run longer than the timeout. */
    idle_touch();
#endif

    kern_return_t retval = run_scripts();

#ifdef LAUNCH_JOBKEY_MACHSERVICES
    idle_touch();
#endif
    return retval;
}

kern_return_t do_idle_exit(mach_port_t test_port __attribute__((unused))) {
#ifdef LAUNCH_JOBKEY_MACHSERVICES
    if (idle_seconds() >= idle_globals.timeout) {
        /* Close the request transaction first, so launchd sees a clean exit. */
        if(transaction_open) {
            xpc_transaction_end();
            transaction_open = false;
        }
        exit(EXIT_SUCCESS);
    }

    return KERN_SUCCESS;
#else
    return KERN_FAILURE;
#endif
}

#ifdef LAUNCH_JOBKEY_MACHSERVICES
static void *idle_thread(void* param __attribute__((unused))) {
    for(;;) {
        long delta = idle_seconds();
        if (delta < idle_globals.timeout) {
            /* sleep for remainder of timeout */
            sleep(idle_globals.timeout - delta);
        } else {
            /* timeout has elapsed, attempt to idle exit */
            idle_exit(idle_globals.mp);
        }
    }
    return NULL;
}
#endif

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

#include <dispatch/dispatch.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>

#include "priv_server.h"
#include "xqi_log.h"
#include "xqi_privileged.h"

#ifndef SCRIPTDIR
#define SCRIPTDIR "/usr/X11/lib/X11/xinit/privileged_startx.d"
#endif

#ifndef IDLE_TIMEOUT
#error "IDLE_TIMEOUT (seconds) must be defined by the build"
#endif

#ifndef EXIT_TIMEOUT
#error "EXIT_TIMEOUT (seconds) must be defined by the build"
#endif

/* ExitTimeOut in the job plist must cover a full batch, kill grace, and reply flush. */
_Static_assert(EXIT_TIMEOUT > XQI_BATCH_SECONDS + XQI_SCRIPT_KILL_GRACE_SECONDS + XQI_EXIT_FLUSH_SECONDS,
               "EXIT_TIMEOUT must cover a batch, its kill grace period and the reply flush");

/* The server calls this on its control queue after it has flushed its replies. */
static void daemon_exit(enum xqi_priv_exit_reason reason, void *ctx)
{
    (void)ctx;
    exit(reason == XQI_PRIV_EXIT_LISTENER_INVALID ? EXIT_FAILURE : EXIT_SUCCESS);
}

/* launchd starts this process for a message on the Mach service. The process exits when it has been idle. */
int server_main(const char *dir)
{
    const char *script_dir = dir != NULL ? dir : SCRIPTDIR;

    xqi_log_init(XQI_PRIVILEGED_SERVICE, "privileged_startx");
    xqi_log_debug("script directory: %s", script_dir);

    /* Scripts inherit this umask; the runner does not modify it because umask is process-wide. */
    umask(022);

    /* Ignore SIGTERM so the dispatch source handles it and lets running scripts finish before exit. */
    signal(SIGTERM, SIG_IGN);

    /* The source exists before the listener starts, so a SIGTERM during start-up is not lost. */
    __block xqi_priv_server_t server = NULL;
    dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());

    dispatch_source_set_event_handler(term, ^{
        xqi_log_info("SIGTERM received");
        xqi_priv_server_terminate(server);
    });
    dispatch_activate(term);

    xpc_connection_t listener = xpc_connection_create_mach_service(XQI_PRIVILEGED_SERVICE, NULL,
                                                                   XPC_CONNECTION_MACH_SERVICE_LISTENER);
    struct xqi_priv_config config = {
        .listener = listener,
        .script_dir = script_dir,
        .idle_ms = IDLE_TIMEOUT * 1000u,
        .min_run_interval_ms = 1000,
        .on_exit = daemon_exit,
    };

    server = xqi_priv_server_start(&config);
    if (server == NULL) {
        xqi_log_error("failed to start server");
        return EXIT_FAILURE;
    }

    dispatch_main();
}

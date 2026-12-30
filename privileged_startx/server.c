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
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <launch.h>
#include <limits.h>
#include <mach/mach.h>
#include <mach/mach_error.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xpc/xpc.h>

#include "xqi_log.h"

#include "privileged_startx.h"
#include "privileged_startxServer.h"
#include "server.h"

union MaxMsgSize {
    union __RequestUnion__privileged_startx_subsystem req;
    union __ReplyUnion__privileged_startx_subsystem rep;
};

#include <pthread.h>
static void* idle_thread(void* param __attribute__((unused)));

/* globals to trigger idle exit */
#define DEFAULT_IDLE_TIMEOUT 60 /* 60 second timeout, then the server exits */

struct idle_globals idle_globals;

#ifndef SCRIPTDIR
#define SCRIPTDIR "/usr/X11/lib/X11/xinit/privileged_startx.d"
#endif

/* Default script dir */
const char *script_dir = SCRIPTDIR;

/* A script that runs longer than this is killed, so that it cannot block every later request. */
#define DEFAULT_SCRIPT_TIMEOUT 600
unsigned script_timeout = DEFAULT_SCRIPT_TIMEOUT;

/* Grace period between SIGTERM and SIGKILL when a script times out. */
#define KILL_GRACE_SECONDS 5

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
    long idle_timeout = DEFAULT_IDLE_TIMEOUT;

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

    /* spawn a thread to monitor our idle timeout */
    pthread_t thread;
    idle_globals.mp = mp;
    idle_globals.timeout = idle_timeout;
    idle_touch();
    pthread_create(&thread, NULL, &idle_thread, NULL);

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

static int ftscmp(const FTSENT **a, const FTSENT **b) {
    return strcmp((**a).fts_name, (**b).fts_name);
}

extern char **environ;

/* The daemon runs scripts with its own privileges, so only its own user may own or write them. */
static bool is_trusted(const struct stat *st) {
    return st->st_uid == geteuid() && !(st->st_mode & (S_IWGRP | S_IWOTH));
}

enum wait_result {
    WAIT_EXITED,
    WAIT_TIMED_OUT,
    WAIT_FAILED,
};

/* A script has its own process group, so this kills its children too; kill(pid) covers one that changed groups. */
static void kill_script(pid_t pid, int sig) {
    killpg(pid, sig);
    kill(pid, sig);
}

/*
 * Waits for pid until it exits or times out, sending SIGTERM then SIGKILL after KILL_GRACE_SECONDS on timeout.
 * Always reaps pid before returning.
 */
static enum wait_result wait_for_script(pid_t pid, unsigned timeout_seconds, int *status) {
    pid_t done = waitpid(pid, status, WNOHANG);
    if (done == pid) {
        return WAIT_EXITED;
    }
    if (done == -1 && errno != EINTR) {
        xqi_log_error("do_privileged_startx: waitpid(%d): %s", (int)pid, strerror(errno));
        return WAIT_FAILED;
    }

    dispatch_queue_t queue = dispatch_queue_create("privileged_startx.wait", DISPATCH_QUEUE_SERIAL);
    dispatch_source_t proc_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)pid,
                                                        DISPATCH_PROC_EXIT, queue);
    dispatch_source_t timer_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block bool resolved = false;
    __block bool term_sent = false;
    __block bool timed_out = false;

    void (^finish)(void) = ^{
        if (!resolved) {
            resolved = true;
            dispatch_source_cancel(proc_src);
            dispatch_source_cancel(timer_src);
            dispatch_semaphore_signal(sem);
        }
    };

    dispatch_source_set_event_handler(proc_src, ^{
        finish();
    });
    dispatch_source_set_event_handler(timer_src, ^{
        if (!term_sent) {
            term_sent = true;
            timed_out = true;
            kill_script(pid, SIGTERM);
            dispatch_source_set_timer(timer_src,
                                      dispatch_time(DISPATCH_TIME_NOW,
                                                    (int64_t)KILL_GRACE_SECONDS * (int64_t)NSEC_PER_SEC),
                                      DISPATCH_TIME_FOREVER, 0);
        } else {
            kill_script(pid, SIGKILL);
            finish();
        }
    });
    /* dispatch_time() uses the uptime clock, so system sleep does not count against the script. */
    dispatch_source_set_timer(timer_src,
                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeout_seconds * (int64_t)NSEC_PER_SEC),
                              DISPATCH_TIME_FOREVER, 0);

    dispatch_activate(proc_src);
    dispatch_activate(timer_src);
    dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);

    /* Drain the serial queue so neither cancelled handler can run after this frame returns. */
    dispatch_sync(queue, ^{});
    dispatch_release(proc_src);
    dispatch_release(timer_src);
    dispatch_release(sem);
    dispatch_release(queue);

    /* Kill any remaining descendants in the process group, even if the script exited on SIGTERM. */
    if (timed_out) {
        kill_script(pid, SIGKILL);
    }

    while (waitpid(pid, status, 0) == -1) {
        if (errno != EINTR) {
            xqi_log_error("do_privileged_startx: waitpid(%d): %s", (int)pid, strerror(errno));
            return WAIT_FAILED;
        }
    }
    return timed_out ? WAIT_TIMED_OUT : WAIT_EXITED;
}

/* Runs one script directly, without a shell, so its file name cannot be parsed as shell syntax. */
static bool run_script(const char *path) {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    sigset_t all_signals, no_signals;
    char *const argv[] = {(char *)path, NULL};
    pid_t pid;
    int status;

    int err = posix_spawn_file_actions_init(&actions);
    if(err != 0) {
        xqi_log_error("do_privileged_startx: %s: posix_spawn_file_actions_init(): %s", path, strerror(err));
        return false;
    }
    err = posix_spawnattr_init(&attr);
    if(err != 0) {
        xqi_log_error("do_privileged_startx: %s: posix_spawnattr_init(): %s", path, strerror(err));
        posix_spawn_file_actions_destroy(&actions);
        return false;
    }

    /* The script starts with default signals, an empty signal mask, and only stdin, stdout and stderr open. */
    sigfillset(&all_signals);
    sigemptyset(&no_signals);
    err = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if(err == 0) {
        err = posix_spawn_file_actions_addinherit_np(&actions, STDOUT_FILENO);
    }
    if(err == 0) {
        err = posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO);
    }
    if(err == 0) {
        err = posix_spawnattr_setpgroup(&attr, 0);
    }
    if(err == 0) {
        err = posix_spawnattr_setsigdefault(&attr, &all_signals);
    }
    if(err == 0) {
        err = posix_spawnattr_setsigmask(&attr, &no_signals);
    }
    if(err == 0) {
        err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK |
                                              POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_CLOEXEC_DEFAULT);
    }
    if(err == 0) {
        err = posix_spawn(&pid, path, &actions, &attr, argv, environ);
    }
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if(err != 0) {
        xqi_log_error("do_privileged_startx: %s: posix_spawn(): %s%s", path, strerror(err),
                      err == ENOEXEC ? " (the script needs an interpreter line)" : "");
        return false;
    }

    enum wait_result result = wait_for_script(pid, script_timeout, &status);
    if (result == WAIT_TIMED_OUT) {
        xqi_log_error("do_privileged_startx: %s: timed out after %u seconds, killed", path, script_timeout);
        return false;
    }
    if (result != WAIT_EXITED) {
        return false;
    }

    if(WIFSIGNALED(status)) {
        xqi_log_error("do_privileged_startx: %s: killed by signal %d", path, WTERMSIG(status));
        return false;
    }
    if(WEXITSTATUS(status) != 0) {
        xqi_log_error("do_privileged_startx: %s: exited with status %d", path, WEXITSTATUS(status));
        return false;
    }
    return true;
}

/* A parent directory may belong to root or this user. Others may write it only with the sticky bit set. */
static bool is_trusted_ancestor(const struct stat *st) {
    if(st->st_uid != 0 && st->st_uid != geteuid()) {
        return false;
    }
    return !(st->st_mode & (S_IWGRP | S_IWOTH)) || (st->st_mode & S_ISVTX);
}

/* Another user who can rename a parent directory can replace the script directory. */
bool ancestors_are_trusted(const char *resolved) {
    char path[PATH_MAX];
    struct stat st;

    strlcpy(path, resolved, sizeof(path));
    char *slash;
    while((slash = strrchr(path, '/')) != NULL && slash != path) {
        *slash = '\0';
        if(stat(path, &st) != 0 || !is_trusted_ancestor(&st)) {
            xqi_log_error("do_privileged_startx: %s: parent directory is not trusted", path);
            return false;
        }
    }

    if(stat("/", &st) != 0 || !is_trusted_ancestor(&st)) {
        xqi_log_error("do_privileged_startx: /: not trusted");
        return false;
    }
    return true;
}

/* Later steps use the resolved path, so a symlink in a parent cannot be re-pointed after the checks. */
static bool resolve_script_dir(char *resolved) {
    char given[PATH_MAX];
    struct stat st;

    size_t len = strlcpy(given, script_dir, sizeof(given));
    if(len >= sizeof(given)) {
        xqi_log_error("do_privileged_startx: script directory path too long");
        return false;
    }

    /* A trailing slash would make lstat() follow a symlink. */
    while(len > 1 && given[len - 1] == '/') {
        given[--len] = '\0';
    }
    if(lstat(given, &st) != 0) {
        xqi_log_error("do_privileged_startx: %s: %s", given, strerror(errno));
        return false;
    }
    if(S_ISLNK(st.st_mode)) {
        xqi_log_error("do_privileged_startx: %s: is a symbolic link", given);
        return false;
    }
    if(realpath(given, resolved) == NULL) {
        xqi_log_error("do_privileged_startx: realpath(%s): %s", given, strerror(errno));
        return false;
    }
    return ancestors_are_trusted(resolved);
}

static kern_return_t run_scripts(void) {
    kern_return_t retval = KERN_SUCCESS;
    char resolved[PATH_MAX];
    char fn_buf[PATH_MAX];
    FTS *ftsp;
    FTSENT *ftsent;
    FTSENT *root;

    /* With SIGCHLD ignored, waitpid() cannot return the exit status of a script. */
    signal(SIGCHLD, SIG_DFL);

    if(!resolve_script_dir(resolved)) {
        return KERN_FAILURE;
    }

    const char * path_argv[2] = {resolved, NULL};

    /* script_dir contains a set of files to run with root privs when X11 starts */
    ftsp = fts_open((char * const *)path_argv, FTS_PHYSICAL, ftscmp);
    if(!ftsp) {
        xqi_log_error("do_privileged_startx: fts_open(%s): %s", resolved, strerror(errno));
        return KERN_FAILURE;
    }

    /* Grab our dir */
    root = fts_read(ftsp);
    if(!root) {
        xqi_log_error("do_privileged_startx: fts_read(): %s", strerror(errno));
        fts_close(ftsp);
        return KERN_FAILURE;
    }

    if(root->fts_info == FTS_NS || root->fts_info == FTS_ERR || root->fts_info == FTS_DNR) {
        xqi_log_error("do_privileged_startx: %s: %s", resolved, strerror(root->fts_errno));
        fts_close(ftsp);
        return KERN_FAILURE;
    }

    /* Other users must not be able to add or replace scripts after the checks. */
    if(root->fts_info != FTS_D || !is_trusted(root->fts_statp)) {
        xqi_log_error("do_privileged_startx: %s: not a directory owned and writable only by this user", resolved);
        fts_close(ftsp);
        return KERN_FAILURE;
    }

    /* Get a list of the files in this directory. fts_children() leaves errno at 0 for an empty directory. */
    errno = 0;
    ftsent = fts_children(ftsp, 0);
    if(!ftsent) {
        kern_return_t result = KERN_SUCCESS;
        if(errno != 0) {
            xqi_log_error("do_privileged_startx: fts_children(): %s", strerror(errno));
            result = KERN_FAILURE;
        }
        fts_close(ftsp);
        return result;
    }

    /* Iterate over these files in alphabetical order */
    for(; ftsent; ftsent = ftsent->fts_link) {
        /* This daemon runs as root. It must not follow symlinks or run special files. */
        if(!S_ISREG(ftsent->fts_statp->st_mode)) {
            xqi_log_debug("do_privileged_startx: %s: skipped, not a regular file", ftsent->fts_name);
            continue;
        }
        if(!(ftsent->fts_statp->st_mode & S_IXUSR)) {
            xqi_log_debug("do_privileged_startx: %s: skipped, not executable", ftsent->fts_name);
            continue;
        }

        if(!is_trusted(ftsent->fts_statp)) {
            xqi_log_error("do_privileged_startx: %s: skipped, not owned and writable only by this user",
                          ftsent->fts_name);
            retval = KERN_FAILURE;
            continue;
        }

        int len = snprintf(fn_buf, sizeof(fn_buf), "%s/%s", resolved, ftsent->fts_name);
        if(len < 0 || (size_t)len >= sizeof(fn_buf)) {
            xqi_log_error("do_privileged_startx: %s: path too long", ftsent->fts_name);
            retval = KERN_FAILURE;
            continue;
        }

        if(!run_script(fn_buf)) {
            retval = KERN_FAILURE;
        }
    }

    fts_close(ftsp);
    return retval;
}

kern_return_t do_privileged_startx(mach_port_t test_port __attribute__((unused))) {
    /* The idle timer must measure time since the request ended. Scripts can run longer than the timeout. */
    idle_touch();

    kern_return_t retval = run_scripts();

    idle_touch();
    return retval;
}

kern_return_t do_idle_exit(mach_port_t test_port __attribute__((unused))) {
    if (idle_seconds() >= idle_globals.timeout) {
        /* Close the request transaction first, so launchd sees a clean exit. */
        if(transaction_open) {
            xpc_transaction_end();
            transaction_open = false;
        }
        exit(EXIT_SUCCESS);
    }

    return KERN_SUCCESS;
}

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

/* SPDX-License-Identifier: MIT */

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include "runner.h"

#include "xqi_log.h"

#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef BINDIR
# define BINDIR "/opt/X11/bin"
#endif

/* The scripts call tools by bare name. Do not pass the caller's PATH through. */
#define SCRIPT_PATH "PATH=/usr/bin:/bin:/usr/sbin:/sbin:" BINDIR

/* The runner keeps the last part of each script's output for the log and the error message. */
#define OUTPUT_KEEP 4096
#define OUTPUT_IN_ERROR 256

#define NSEC_PER_SECOND 1000000000ull

/* A script that writes faster than the runner reads must not keep the runner from checking its deadline. */
#define DRAIN_LIMIT 65536

struct script_result {
    int status;          /* Wait status of the script. */
    bool timed_out;      /* The watchdog fired. */
    int spawn_errno;     /* Non-zero when the script could not start or the runner could not supervise it. */
    char output[OUTPUT_KEEP];
    size_t output_len;
};

static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_UPTIME_RAW, &ts);
    return (uint64_t)ts.tv_sec * NSEC_PER_SECOND + (uint64_t)ts.tv_nsec;
}

/* strerror is not thread-safe, and the XPC server can call the runner from any queue. */
static const char *error_text(int e, char *buf, size_t buflen)
{
    if (strerror_r(e, buf, buflen) != 0) {
        snprintf(buf, buflen, "error %d", e);
    }
    return buf;
}

static void set_error(char *err, size_t errlen, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* Keeps the first error only, which is the one the caller reports. */
static void set_error(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;

    if (err == NULL || errlen == 0 || err[0] != '\0') {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static void append_output(struct script_result *res, const char *data, size_t n)
{
    if (n >= OUTPUT_KEEP) {
        data += n - OUTPUT_KEEP;
        n = OUTPUT_KEEP;
        res->output_len = 0;
    } else if (res->output_len + n > OUTPUT_KEEP) {
        size_t drop = res->output_len + n - OUTPUT_KEEP;

        memmove(res->output, res->output + drop, res->output_len - drop);
        res->output_len -= drop;
    }
    memcpy(res->output + res->output_len, data, n);
    res->output_len += n;
}

/* Returns true when no more data will come: end of file or a read error. */
static bool drain_pipe(int fd, struct script_result *res)
{
    char buf[1024];
    size_t total = 0;

    while (total < DRAIN_LIMIT) {
        ssize_t n = read(fd, buf, sizeof(buf));

        if (n > 0) {
            append_output(res, buf, (size_t)n);
            total += (size_t)n;
        } else if (n == 0) {
            return true;
        } else if (errno == EAGAIN) {
            return false;
        } else if (errno != EINTR) {
            return true;
        }
    }
    return false;
}

/* Copies the tail of script output with control characters replaced by spaces for single-line logging. */
static void format_output(const struct script_result *res, char *dst, size_t dstlen, size_t max)
{
    size_t n = res->output_len > max ? max : res->output_len;
    const char *src = res->output + (res->output_len - n);
    size_t o = 0;

    for (size_t i = 0; i < n && o + 1 < dstlen; i++) {
        unsigned char c = (unsigned char)src[i];

        dst[o++] = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;
    }
    dst[o] = '\0';
}

/* A script has its own process group, so this kills its children too; kill(pid) covers one that changed groups. */
static void kill_script(pid_t pid, int sig)
{
    killpg(pid, sig);
    kill(pid, sig);
}

static int wait_for_exit(pid_t pid, int *status)
{
    while (waitpid(pid, status, 0) < 0) {
        if (errno != EINTR) {
            return errno;
        }
    }
    return 0;
}

/* A source must be activated before its last release, so the failure path activates the ones that were created. */
static void discard_unstarted(dispatch_queue_t queue, dispatch_semaphore_t done, dispatch_group_t closed,
                              dispatch_source_t proc, dispatch_source_t input, dispatch_source_t timer)
{
    dispatch_source_t sources[] = { proc, input, timer };

    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        if (sources[i] != NULL) {
            dispatch_source_cancel(sources[i]);
            dispatch_activate(sources[i]);
            dispatch_release(sources[i]);
        }
    }
    if (closed != NULL) {
        dispatch_release(closed);
    }
    if (done != NULL) {
        dispatch_release(done);
    }
    if (queue != NULL) {
        dispatch_release(queue);
    }
}

/*
 * Waits for the script with dispatch sources, so the wait ends when the script exits even if a background child keeps
 * the output pipe open. The watchdog sends SIGTERM to the process group, then SIGKILL after the grace period.
 * All handlers run on one serial queue, so they share state without locks.
 */
static void supervise(pid_t pid, int out_fd, unsigned limit_seconds, unsigned grace_seconds, struct script_result *res)
{
    dispatch_queue_t queue = dispatch_queue_create("runner.supervise", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_group_t closed = dispatch_group_create();
    dispatch_source_t proc =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)pid, DISPATCH_PROC_EXIT, queue);
    dispatch_source_t input = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)out_fd, 0, queue);
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
    __block bool eof = false;
    __block bool term_sent = false;
    __block bool finished = false;

    if (queue == NULL || done == NULL || closed == NULL || proc == NULL || input == NULL || timer == NULL) {
        res->spawn_errno = ENOMEM;
        kill_script(pid, SIGKILL);
        wait_for_exit(pid, &res->status);
        discard_unstarted(queue, done, closed, proc, input, timer);
        return;
    }

    void (^finish)(void) = ^{
        if (!finished) {
            finished = true;
            dispatch_source_cancel(proc);
            dispatch_source_cancel(input);
            dispatch_source_cancel(timer);
            dispatch_semaphore_signal(done);
        }
    };

    dispatch_source_set_event_handler(proc, ^{
        finish();
    });
    dispatch_source_set_event_handler(input, ^{
        eof = drain_pipe(out_fd, res);
        if (eof) {
            /* End of file stays readable, so stop watching the pipe. */
            dispatch_source_cancel(input);
        }
    });
    dispatch_source_set_event_handler(timer, ^{
        if (!term_sent) {
            term_sent = true;
            res->timed_out = true;
            kill_script(pid, SIGTERM);
            dispatch_source_set_timer(timer,
                                      dispatch_time(DISPATCH_TIME_NOW,
                                                    (int64_t)grace_seconds * (int64_t)NSEC_PER_SEC),
                                      DISPATCH_TIME_FOREVER, 0);
        } else {
            kill_script(pid, SIGKILL);
            finish();
        }
    });
    /* dispatch_time() uses the uptime clock, so system sleep does not count against the script. */
    dispatch_source_set_timer(timer,
                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)limit_seconds * (int64_t)NSEC_PER_SEC),
                              DISPATCH_TIME_FOREVER, 0);

    dispatch_source_t sources[] = { proc, input, timer };

    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        dispatch_group_enter(closed);
        dispatch_source_set_cancel_handler(sources[i], ^{
            dispatch_group_leave(closed);
        });
        dispatch_activate(sources[i]);
    }

    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);

    /* Wait for all cancel handlers so no handler runs and out_fd is unregistered before draining and closing it. */
    dispatch_group_wait(closed, DISPATCH_TIME_FOREVER);

    /* Kill any remaining descendants in the process group, even if the script itself exited on SIGTERM. */
    if (res->timed_out) {
        kill_script(pid, SIGKILL);
    }
    if (!eof) {
        drain_pipe(out_fd, res);
    }

    int werr = wait_for_exit(pid, &res->status);
    if (werr != 0 && res->spawn_errno == 0) {
        res->spawn_errno = werr;
    }

    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        dispatch_release(sources[i]);
    }
    dispatch_release(closed);
    dispatch_release(done);
    dispatch_release(queue);
}

static int spawn_script(const char *path, unsigned limit_seconds, unsigned grace_seconds, struct script_result *res)
{
    int fds[2];
    int err;
    pid_t pid;
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    sigset_t all, none;
    char *argv[] = { (char *)path, NULL };
    char *envp[] = { (char *)SCRIPT_PATH, NULL };

    if (pipe(fds) != 0) {
        return errno;
    }
    /* The pipe ends must not use descriptors 0 to 2, which the child sets up for itself. */
    for (int i = 0; i < 2; i++) {
        if (fds[i] <= STDERR_FILENO) {
            int moved = fcntl(fds[i], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);

            if (moved < 0) {
                err = errno;
                close(fds[0]);
                close(fds[1]);
                return err;
            }
            close(fds[i]);
            fds[i] = moved;
        }
    }

    sigfillset(&all);
    sigemptyset(&none);

    err = posix_spawn_file_actions_init(&fa);
    if (err != 0) {
        close(fds[0]);
        close(fds[1]);
        return err;
    }
    err = posix_spawnattr_init(&attr);
    if (err != 0) {
        posix_spawn_file_actions_destroy(&fa);
        close(fds[0]);
        close(fds[1]);
        return err;
    }

    /* A failed pipe setup would let a read block the runner past its deadline, so these calls must succeed. */
    if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0 ||
        fcntl(fds[0], F_SETFL, O_NONBLOCK) != 0) {
        err = errno;
    } else {
        err = posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        if (err == 0) {
            err = posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
        }
        if (err == 0) {
            err = posix_spawn_file_actions_adddup2(&fa, fds[1], STDERR_FILENO);
        }
        if (err == 0) {
            err = posix_spawnattr_setsigdefault(&attr, &all);
        }
        if (err == 0) {
            err = posix_spawnattr_setsigmask(&attr, &none);
        }
        if (err == 0) {
            err = posix_spawnattr_setpgroup(&attr, 0);
        }
        if (err == 0) {
            err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF |
                                                  POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_CLOEXEC_DEFAULT);
        }
    }

    if (err == 0) {
        err = posix_spawn(&pid, path, &fa, &attr, argv, envp);
        if (err == ENOEXEC) {
            /* A script without an interpreter line runs under sh. */
            char *sh_argv[] = { "sh", (char *)path, NULL };

            err = posix_spawn(&pid, "/bin/sh", &fa, &attr, sh_argv, envp);
        }
    }

    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    close(fds[1]);

    if (err == 0) {
        supervise(pid, fds[0], limit_seconds, grace_seconds, res);
    }
    close(fds[0]);
    return err;
}

/* Omit script output from caller-facing errors because the caller may be less privileged than the script. */
static void describe_failure(const char *path, unsigned limit_seconds, const struct script_result *res,
                             bool with_output, char *dst, size_t dstlen)
{
    char out[OUTPUT_IN_ERROR + 1] = "";
    char tail[OUTPUT_IN_ERROR + 16] = "";
    char text[128];

    if (with_output && res->output_len > 0) {
        format_output(res, out, sizeof(out), OUTPUT_IN_ERROR);
        snprintf(tail, sizeof(tail), ": output: %s", out);
    }
    if (res->spawn_errno != 0) {
        snprintf(dst, dstlen, "%s: cannot run: %s", path, error_text(res->spawn_errno, text, sizeof(text)));
    } else if (res->timed_out) {
        snprintf(dst, dstlen, "%s: timed out after %u s%s", path, limit_seconds, tail);
    } else if (WIFSIGNALED(res->status)) {
        snprintf(dst, dstlen, "%s: killed by signal %d%s", path, WTERMSIG(res->status), tail);
    } else {
        snprintf(dst, dstlen, "%s: exited with status %d%s", path, WEXITSTATUS(res->status), tail);
    }
}

/* Scripts run with the caller's privileges, so only the effective user may own or write them. */
static bool is_trusted(const struct stat *st)
{
    return st->st_uid == geteuid() && (st->st_mode & (S_IWGRP | S_IWOTH)) == 0;
}

/* A parent directory may belong to root or this user; others may write it only with the sticky bit set. */
static bool is_trusted_ancestor(const struct stat *st)
{
    if (st->st_uid != 0 && st->st_uid != geteuid()) {
        return false;
    }
    return (st->st_mode & (S_IWGRP | S_IWOTH)) == 0 || (st->st_mode & S_ISVTX) != 0;
}

/* Another user who can rename a parent directory can replace the script directory. */
static bool ancestors_are_trusted(const char *resolved, char *err, size_t errlen)
{
    char path[PATH_MAX];
    struct stat st;

    strlcpy(path, resolved, sizeof(path));
    char *slash;

    while ((slash = strrchr(path, '/')) != NULL && slash != path) {
        *slash = '\0';
        if (stat(path, &st) != 0 || !is_trusted_ancestor(&st)) {
            set_error(err, errlen, "%s: parent directory is not trusted", path);
            xqi_log_error("run scripts: %s: parent directory is not trusted", path);
            return false;
        }
    }
    if (stat("/", &st) != 0 || !is_trusted_ancestor(&st)) {
        set_error(err, errlen, "/: parent directory is not trusted");
        xqi_log_error("run scripts: /: parent directory is not trusted");
        return false;
    }
    return true;
}

static int name_cmp(const struct dirent **a, const struct dirent **b)
{
    return strcmp((*a)->d_name, (*b)->d_name);
}

int xqi_run_scripts(const char *dir, const struct xqi_run_options *opts, char *err, size_t errlen)
{
    struct xqi_run_options o = { XQI_SCRIPT_WATCHDOG_SECONDS, XQI_SCRIPT_KILL_GRACE_SECONDS, XQI_BATCH_SECONDS };
    struct stat st;
    struct dirent **names = NULL;
    int count;
    int result = 0;

    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }
    if (opts != NULL) {
        if (opts->watchdog_seconds != 0) {
            o.watchdog_seconds = opts->watchdog_seconds;
        }
        if (opts->kill_grace_seconds != 0) {
            o.kill_grace_seconds = opts->kill_grace_seconds;
        }
        if (opts->batch_seconds != 0) {
            o.batch_seconds = opts->batch_seconds;
        }
    }
    uint64_t batch_deadline = now_ns() + (uint64_t)o.batch_seconds * NSEC_PER_SECOND;

    char given[PATH_MAX];
    size_t given_len = strlcpy(given, dir, sizeof(given));

    if (given_len >= sizeof(given)) {
        set_error(err, errlen, "%s: script directory path too long", dir);
        xqi_log_error("run scripts: script directory path too long");
        return ENAMETOOLONG;
    }
    /* A trailing slash would make lstat() follow a symlink. */
    while (given_len > 1 && given[given_len - 1] == '/') {
        given[--given_len] = '\0';
    }

    /* lstat, so a symbolic link in place of the directory is an error. */
    if (lstat(given, &st) != 0) {
        int e = errno;
        char text[128];

        set_error(err, errlen, "%s: %s", given, error_text(e, text, sizeof(text)));
        xqi_log_error("run scripts: %s: %s", given, error_text(e, text, sizeof(text)));
        return e;
    }
    if (!S_ISDIR(st.st_mode)) {
        set_error(err, errlen, "%s: not a directory", given);
        xqi_log_error("run scripts: %s: not a directory", given);
        return ENOTDIR;
    }
    if (!is_trusted(&st)) {
        set_error(err, errlen, "%s: not owned by the effective user or writable by others", given);
        xqi_log_error("run scripts: %s: not owned by the effective user or writable by others", given);
        return EPERM;
    }

    char resolved[PATH_MAX];

    if (realpath(given, resolved) == NULL) {
        int e = errno;
        char text[128];

        set_error(err, errlen, "%s: %s", given, error_text(e, text, sizeof(text)));
        xqi_log_error("run scripts: realpath(%s): %s", given, error_text(e, text, sizeof(text)));
        return e;
    }
    if (!ancestors_are_trusted(resolved, err, errlen)) {
        return EPERM;
    }

    count = scandir(resolved, &names, NULL, name_cmp);
    if (count < 0) {
        int e = errno;
        char text[128];

        set_error(err, errlen, "%s: %s", resolved, error_text(e, text, sizeof(text)));
        xqi_log_error("run scripts: scandir(%s): %s", resolved, error_text(e, text, sizeof(text)));
        return e;
    }

    for (int i = 0; i < count; i++) {
        char path[PATH_MAX];
        char message[XQI_RUN_ERROR_SIZE];
        char detail[XQI_RUN_ERROR_SIZE];
        struct script_result res;
        int len = snprintf(path, sizeof(path), "%s/%s", resolved, names[i]->d_name);

        if (len < 0 || (size_t)len >= sizeof(path)) {
            set_error(err, errlen, "%s/%s: path too long", resolved, names[i]->d_name);
            xqi_log_error("run scripts: path too long: %s/%s", resolved, names[i]->d_name);
            result = EIO;
            continue;
        }
        /* Only regular files that are executable count as scripts. lstat excludes symbolic links. */
        if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_mode & S_IXUSR) == 0) {
            continue;
        }
        if (!is_trusted(&st)) {
            set_error(err, errlen, "%s: not owned by the effective user or writable by others", path);
            xqi_log_error("run scripts: %s: not owned by the effective user or writable by others", path);
            result = EIO;
            continue;
        }

        /* The batch limit bounds the total run time, so a caller can size its own limits from it. */
        uint64_t now = now_ns();

        if (now >= batch_deadline) {
            set_error(err, errlen, "%s: not started: batch time limit of %u s exceeded", path, o.batch_seconds);
            xqi_log_error("run scripts: %s: not started: batch time limit of %u s exceeded", path, o.batch_seconds);
            result = EIO;
            continue;
        }

        unsigned remaining = (unsigned)((batch_deadline - now + NSEC_PER_SECOND - 1) / NSEC_PER_SECOND);
        unsigned limit = remaining < o.watchdog_seconds ? remaining : o.watchdog_seconds;

        memset(&res, 0, sizeof(res));

        int spawn_err = spawn_script(path, limit, o.kill_grace_seconds, &res);

        if (spawn_err != 0) {
            res.spawn_errno = spawn_err;
        }
        if (res.spawn_errno == 0 && !res.timed_out && WIFEXITED(res.status) && WEXITSTATUS(res.status) == 0) {
            continue;
        }
        describe_failure(path, limit, &res, true, detail, sizeof(detail));
        xqi_log_error("run scripts: %s", detail);
        describe_failure(path, limit, &res, false, message, sizeof(message));
        set_error(err, errlen, "%s", message);
        result = EIO;
    }

    for (int i = 0; i < count; i++) {
        free(names[i]);
    }
    free(names);
    return result;
}

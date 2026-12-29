/* SPDX-License-Identifier: MIT */

#ifndef XQI_RUNNER_H
#define XQI_RUNNER_H

#include <stddef.h>

/* A script that needs a first-run font cache can take minutes, so the default is generous. */
#define XQI_SCRIPT_WATCHDOG_SECONDS 600
#define XQI_SCRIPT_KILL_GRACE_SECONDS 5

/* Shared time limit for all scripts in one batch (total runtime is at most this plus kill grace). */
#define XQI_BATCH_SECONDS 600

/* Size of the error message buffer that callers pass to xqi_run_scripts. */
#define XQI_RUN_ERROR_SIZE 1024

/* A value of 0 selects the default. */
struct xqi_run_options {
    unsigned watchdog_seconds;   /* Limit for one script before SIGTERM. */
    unsigned kill_grace_seconds; /* Time between SIGTERM and SIGKILL. */
    unsigned batch_seconds;      /* Limit for all scripts together. A script that has not started by then fails. */
};

/*
 * Runs every executable regular file in dir, in name order, as separate processes. A failing script does not stop
 * later scripts. Scripts inherit the caller's umask. Files not owned by the effective user, or writable by group or
 * others, are skipped and reported as failures. Parent directories of dir must be owned by root or the effective user
 * and not writable by group or others (unless the sticky bit is set).
 *
 * Blocks until all scripts finish. The host must not ignore SIGCHLD or reap other children, because the runner needs
 * the exit status of its own children. Background jobs left by a script keep running after it exits, but their
 * stdout/stderr pipe closes.
 *
 * Returns 0 when every script succeeds. Otherwise returns an errno value (ENOENT, ENOTDIR, EPERM for the directory;
 * EIO for a script) and writes a message about the first failure to err (if non-NULL). The message names the script
 * and reason, and never includes script output, which goes to the log only.
 */
int xqi_run_scripts(const char *dir, const struct xqi_run_options *opts, char *err, size_t errlen);

#endif

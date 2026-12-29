/* SPDX-License-Identifier: MIT */

/* Exercises the privileged_startx script runner with fixture scripts in a temporary directory. */

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include "runner.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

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
static char dir[PATH_MAX];
static char marks[PATH_MAX];

/* Each test gets a fresh script directory with an empty marks file that the scripts append to. */
static void fresh(void)
{
    static int n;

    snprintf(dir, sizeof(dir), "%s/scripts%d", root, n);
    snprintf(marks, sizeof(marks), "%s/marks%d", root, n);
    n++;
    if (mkdir(dir, 0755) != 0) {
        perror("mkdir");
        exit(2);
    }
    close(open(marks, O_CREAT | O_WRONLY, 0644));
}

static void write_file(const char *path, const char *body, mode_t mode)
{
    FILE *f = fopen(path, "w");

    if (f == NULL) {
        perror(path);
        exit(2);
    }
    fputs(body, f);
    fclose(f);
    chmod(path, mode);
}

/* Writes an executable shell script. The body may use $MARKS, which is the absolute path of the marks file. */
static void script(const char *name, const char *body, mode_t mode)
{
    char path[PATH_MAX];
    char text[4096];

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    snprintf(text, sizeof(text), "#!/bin/sh\nMARKS='%s'\n%s\n", marks, body);
    write_file(path, text, mode);
}

static char *read_marks(void)
{
    static char buf[4096];
    FILE *f = fopen(marks, "r");
    size_t n = 0;

    if (f != NULL) {
        n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
    }
    buf[n] = '\0';
    return buf;
}

static void test_runs_in_name_order(void)
{
    char err[XQI_RUN_ERROR_SIZE];

    fresh();
    script("20-b", "echo b >> \"$MARKS\"", 0755);
    script("10-a", "echo a >> \"$MARKS\"", 0755);
    script("30-c", "echo c >> \"$MARKS\"", 0755);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == 0);
    CHECK(strcmp(read_marks(), "a\nb\nc\n") == 0);
    CHECK(err[0] == '\0');
}

static void test_empty_directory_succeeds(void)
{
    char err[XQI_RUN_ERROR_SIZE];

    fresh();
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == 0);
}

static void test_failure_does_not_stop_later_scripts(void)
{
    char err[XQI_RUN_ERROR_SIZE];

    fresh();
    script("10-fail", "echo fail-output; echo before >> \"$MARKS\"; exit 3", 0755);
    script("20-ok", "echo after >> \"$MARKS\"", 0755);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == EIO);
    CHECK(strcmp(read_marks(), "before\nafter\n") == 0);
    CHECK(strstr(err, "10-fail") != NULL);
    CHECK(strstr(err, "status 3") != NULL);
    /* The error goes to a caller that can be less privileged than the script, so it omits the script output. */
    CHECK(strstr(err, "fail-output") == NULL);
}

static void test_first_failure_is_reported(void)
{
    char err[XQI_RUN_ERROR_SIZE];

    fresh();
    script("10-one", "exit 1", 0755);
    script("20-two", "exit 2", 0755);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == EIO);
    CHECK(strstr(err, "10-one") != NULL);
    CHECK(strstr(err, "20-two") == NULL);
}

static void test_skips_files_that_are_not_scripts(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    char path[PATH_MAX];
    char link[PATH_MAX];

    fresh();
    script("10-not-executable", "echo not-executable >> \"$MARKS\"", 0644);
    snprintf(path, sizeof(path), "%s/20-subdir", dir);
    mkdir(path, 0755);
    script("30-target", "echo target >> \"$MARKS\"", 0755);
    snprintf(path, sizeof(path), "%s/30-target", dir);
    snprintf(link, sizeof(link), "%s/25-link", dir);
    CHECK(symlink(path, link) == 0);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == 0);
    /* The target runs once under its own name. The link does not run it a second time. */
    CHECK(strcmp(read_marks(), "target\n") == 0);
}

static void test_signal_is_reported(void)
{
    char err[XQI_RUN_ERROR_SIZE];

    fresh();
    script("10-kill", "kill -KILL $$", 0755);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == EIO);
    CHECK(strstr(err, "killed by signal 9") != NULL);
}

static void test_script_that_cannot_start_is_reported(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    char path[PATH_MAX];

    fresh();
    snprintf(path, sizeof(path), "%s/10-bad-interpreter", dir);
    write_file(path, "#!/nonexistent/interpreter\n", 0755);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == EIO);
    CHECK(strstr(err, "10-bad-interpreter") != NULL);
    CHECK(strstr(err, "cannot run") != NULL);
}

static uint64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* The watchdog tests use limits that are far above the start-up time of a shell script, even on a loaded machine. */
#define WATCHDOG 3

static void test_watchdog_terminates_a_hung_script(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    struct xqi_run_options opts = { WATCHDOG, 1, 0 };

    fresh();
    script("10-hang", "exec sleep 600", 0755);
    script("20-after", "echo after >> \"$MARKS\"", 0755);

    uint64_t start = now_ms();

    CHECK(xqi_run_scripts(dir, &opts, err, sizeof(err)) == EIO);
    /* A timer never fires early, so the lower bound cannot flake. */
    CHECK(now_ms() - start >= WATCHDOG * 1000);
    CHECK(strstr(err, "timed out after 3 s") != NULL);
    CHECK(strcmp(read_marks(), "after\n") == 0);
}

static void test_watchdog_kills_a_script_that_ignores_sigterm(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    struct xqi_run_options opts = { WATCHDOG, 1, 0 };

    fresh();
    /* An ignored signal stays ignored across exec, so sleep ignores SIGTERM too. */
    script("10-stubborn", "trap '' TERM; exec sleep 600", 0755);

    uint64_t start = now_ms();

    CHECK(xqi_run_scripts(dir, &opts, err, sizeof(err)) == EIO);
    CHECK(now_ms() - start >= (WATCHDOG + 1) * 1000);
    CHECK(strstr(err, "timed out") != NULL);
}

static bool process_exists(pid_t pid)
{
    return kill(pid, 0) == 0 || errno != ESRCH;
}

static void test_watchdog_kills_descendants_after_the_script_exits(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    char pid_path[PATH_MAX + 8];
    struct xqi_run_options opts = { WATCHDOG, 1, 0 };

    fresh();
    snprintf(pid_path, sizeof(pid_path), "%s.pid", marks);
    /* The script exits on SIGTERM. Its child ignores SIGTERM and stays in the process group. */
    script("10-descendant",
           "sh -c \"trap '' TERM; echo \\$\\$ > '$MARKS.pid'; exec sleep 600\" &\ntrap 'exit 0' TERM\nwait",
           0755);
    CHECK(xqi_run_scripts(dir, &opts, err, sizeof(err)) == EIO);

    FILE *f = fopen(pid_path, "r");
    int pid = 0;

    CHECK(f != NULL && fscanf(f, "%d", &pid) == 1);
    if (f != NULL) {
        fclose(f);
    }
    if (pid > 1) {
        uint64_t deadline = now_ms() + 30000;

        while (process_exists(pid) && now_ms() < deadline) {
            usleep(1000);
        }
        CHECK(!process_exists(pid));
        kill(pid, SIGKILL);
    }
}

static void test_output_flood_does_not_defeat_the_watchdog(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    struct xqi_run_options opts = { WATCHDOG, 1, 0 };

    fresh();
    script("10-flood", "exec yes", 0755);
    CHECK(xqi_run_scripts(dir, &opts, err, sizeof(err)) == EIO);
    CHECK(strstr(err, "timed out") != NULL);
}

static void test_batch_limit_stops_later_scripts(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    struct xqi_run_options opts = { 0, 1, WATCHDOG };

    fresh();
    script("10-slow", "exec sleep 600", 0755);
    script("20-late", "echo late >> \"$MARKS\"", 0755);

    uint64_t start = now_ms();

    CHECK(xqi_run_scripts(dir, &opts, err, sizeof(err)) == EIO);
    CHECK(now_ms() - start >= WATCHDOG * 1000);
    /* The first script uses the whole batch limit, so the later script does not start. */
    CHECK(strstr(err, "10-slow") != NULL && strstr(err, "timed out") != NULL);
    CHECK(strcmp(read_marks(), "") == 0);
}

static void test_background_child_does_not_block_the_runner(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    char pid_path[PATH_MAX + 8];
    struct xqi_run_options opts = { 3600, 1, 0 };

    fresh();
    snprintf(pid_path, sizeof(pid_path), "%s.pid", marks);
    /* The background process holds the output pipe open after the script exits. */
    script("10-background", "sleep 600 &\necho $! > \"$MARKS.pid\"\necho done >> \"$MARKS\"", 0755);

    uint64_t start = now_ms();

    CHECK(xqi_run_scripts(dir, &opts, err, sizeof(err)) == 0);
    /* The runner waits for the script, not for the pipe. Only the 600 s child could keep it longer than this. */
    CHECK(now_ms() - start < 300000);
    CHECK(strcmp(read_marks(), "done\n") == 0);

    FILE *f = fopen(pid_path, "r");
    int pid = 0;

    if (f != NULL) {
        CHECK(fscanf(f, "%d", &pid) == 1);
        fclose(f);
    }
    if (pid > 1) {
        kill(pid, SIGKILL);
    }
}

static void test_script_without_interpreter_line_runs_under_sh(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    char path[PATH_MAX];
    char text[PATH_MAX + 64];

    fresh();
    snprintf(path, sizeof(path), "%s/10-plain", dir);
    snprintf(text, sizeof(text), "echo plain >> '%s'\n", marks);
    write_file(path, text, 0755);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == 0);
    CHECK(strcmp(read_marks(), "plain\n") == 0);
}

static void test_script_that_leaves_its_process_group_is_still_killed(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    struct xqi_run_options opts = { WATCHDOG, 1, 0 };

    fresh();
    /* The script joins the process group of the test, so a signal to its own group does not reach it. */
    script("10-escape",
           "exec /usr/bin/perl -e 'setpgrp(0, getpgrp(getppid())); $SIG{TERM} = \"IGNORE\"; exec \"sleep\", \"600\"'",
           0755);
    CHECK(xqi_run_scripts(dir, &opts, err, sizeof(err)) == EIO);
    CHECK(strstr(err, "timed out") != NULL);
}

static void test_environment_is_fixed(void)
{
    char err[XQI_RUN_ERROR_SIZE];

    const char *path_env = getenv("PATH");
    char *saved_path = strdup(path_env != NULL ? path_env : "/usr/bin:/bin");

    fresh();
    setenv("XQI_TEST_LEAK", "leaked", 1);
    setenv("PATH", "/nonexistent", 1);
    script("10-env", "echo \"PATH=$PATH leak=${XQI_TEST_LEAK-unset}\" >> \"$MARKS\"", 0755);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == 0);
    setenv("PATH", saved_path, 1);
    unsetenv("XQI_TEST_LEAK");
    free(saved_path);
    CHECK(strcmp(read_marks(), "PATH=/usr/bin:/bin:/usr/sbin:/sbin:" BINDIR " leak=unset\n") == 0);
}

static void test_stdin_is_empty_and_umask_is_inherited(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    mode_t saved = umask(077);

    fresh();
    script("10-stdin",
           "umask >> \"$MARKS\"; if read line; then echo data >> \"$MARKS\"; else echo eof >> \"$MARKS\"; fi",
           0755);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == 0);
    CHECK(strcmp(read_marks(), "0077\neof\n") == 0);
    umask(saved);
}

static void test_descriptors_are_not_inherited(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    char body[256];
    int null_fd = open("/dev/null", O_RDONLY);
    int fd = fcntl(null_fd, F_DUPFD, 100);

    close(null_fd);

    fresh();
    CHECK(fd >= 100);
    /* F_DUPFD without FD_CLOEXEC leaves the descriptor inheritable. The number is above the ones a shell uses. */
    snprintf(body, sizeof(body),
             "if [ -e /dev/fd/%d ]; then echo leaked >> \"$MARKS\"; else echo closed >> \"$MARKS\"; fi", fd);
    script("10-fd", body, 0755);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == 0);
    CHECK(strcmp(read_marks(), "closed\n") == 0);
    close(fd);
}

static void test_signal_state_of_the_caller_is_reset(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    sigset_t block, saved;

    fresh();
    /* The test process ignores SIGPIPE and blocks SIGTERM, as a daemon can. The script must not inherit either. */
    script("10-term", "trap 'echo term >> \"$MARKS\"' TERM; kill -TERM $$; echo done >> \"$MARKS\"", 0755);
    script("20-pipe", "kill -PIPE $$; echo alive >> \"$MARKS\"", 0755);
    signal(SIGPIPE, SIG_IGN);
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &block, &saved);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == EIO);
    pthread_sigmask(SIG_SETMASK, &saved, NULL);
    signal(SIGPIPE, SIG_DFL);
    /* A default SIGTERM runs the trap. A default SIGPIPE ends the second script before it writes. */
    CHECK(strcmp(read_marks(), "term\ndone\n") == 0);
    CHECK(strstr(err, "killed by signal 13") != NULL);
}

static void test_missing_directory(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    char path[PATH_MAX];

    snprintf(path, sizeof(path), "%s/does-not-exist", root);
    CHECK(xqi_run_scripts(path, NULL, err, sizeof(err)) == ENOENT);
    CHECK(strstr(err, "does-not-exist") != NULL);
}

static void test_symlinked_directory_is_rejected(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    char link[PATH_MAX];
    char link_slash[PATH_MAX];

    fresh();
    script("10-a", "echo a >> \"$MARKS\"", 0755);
    snprintf(link, sizeof(link), "%s/link", root);
    snprintf(link_slash, sizeof(link_slash), "%s/link/", root);
    CHECK(symlink(dir, link) == 0);
    CHECK(xqi_run_scripts(link, NULL, err, sizeof(err)) == ENOTDIR);
    CHECK(xqi_run_scripts(link_slash, NULL, err, sizeof(err)) == ENOTDIR);
    CHECK(strcmp(read_marks(), "") == 0);
}

static void test_writable_directory_is_rejected(void)
{
    char err[XQI_RUN_ERROR_SIZE];

    fresh();
    script("10-a", "echo a >> \"$MARKS\"", 0755);
    chmod(dir, 0777);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == EPERM);
    CHECK(strcmp(read_marks(), "") == 0);
    chmod(dir, 0755);
}

static void test_writable_parent_directory_is_rejected(void)
{
    char err[XQI_RUN_ERROR_SIZE];
    char parent[PATH_MAX];
    char sub[PATH_MAX];
    char path[PATH_MAX];
    char text[4096];

    fresh();
    snprintf(parent, sizeof(parent), "%s/parent", root);
    snprintf(sub, sizeof(sub), "%s/scripts", parent);
    CHECK(mkdir(parent, 0755) == 0);
    CHECK(mkdir(sub, 0755) == 0);
    snprintf(path, sizeof(path), "%s/10-a", sub);
    snprintf(text, sizeof(text), "#!/bin/sh\necho a >> '%s'\n", marks);
    write_file(path, text, 0755);

    CHECK(chmod(parent, 0775) == 0);
    CHECK(xqi_run_scripts(sub, NULL, err, sizeof(err)) == EPERM);
    CHECK(strcmp(read_marks(), "") == 0);
    chmod(parent, 0755);
}

static void test_writable_script_is_not_run(void)
{
    char err[XQI_RUN_ERROR_SIZE];

    fresh();
    script("10-open", "echo open >> \"$MARKS\"", 0775);
    script("20-safe", "echo safe >> \"$MARKS\"", 0755);
    CHECK(xqi_run_scripts(dir, NULL, err, sizeof(err)) == EIO);
    CHECK(strstr(err, "10-open") != NULL);
    CHECK(strcmp(read_marks(), "safe\n") == 0);
}

int main(void)
{
    const char *tmp = getenv("TMPDIR");
    char tmpl[PATH_MAX];

    snprintf(tmpl, sizeof(tmpl), "%s/xqi_runner_test.XXXXXX", tmp != NULL && tmp[0] != '\0' ? tmp : "/tmp");
    if (mkdtemp(tmpl) == NULL) {
        perror("mkdtemp");
        return 2;
    }
    /* realpath, so the test paths do not depend on a symbolic link in TMPDIR. */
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

    RUN(test_runs_in_name_order);
    RUN(test_empty_directory_succeeds);
    RUN(test_failure_does_not_stop_later_scripts);
    RUN(test_first_failure_is_reported);
    RUN(test_skips_files_that_are_not_scripts);
    RUN(test_signal_is_reported);
    RUN(test_script_that_cannot_start_is_reported);
    RUN(test_watchdog_terminates_a_hung_script);
    RUN(test_watchdog_kills_a_script_that_ignores_sigterm);
    RUN(test_watchdog_kills_descendants_after_the_script_exits);
    RUN(test_output_flood_does_not_defeat_the_watchdog);
    RUN(test_batch_limit_stops_later_scripts);
    RUN(test_background_child_does_not_block_the_runner);
    RUN(test_script_without_interpreter_line_runs_under_sh);
    RUN(test_script_that_leaves_its_process_group_is_still_killed);
    RUN(test_environment_is_fixed);
    RUN(test_stdin_is_empty_and_umask_is_inherited);
    RUN(test_descriptors_are_not_inherited);
    RUN(test_signal_state_of_the_caller_is_reset);
    RUN(test_missing_directory);
    RUN(test_symlinked_directory_is_rejected);
    RUN(test_writable_directory_is_rejected);
    RUN(test_writable_parent_directory_is_rejected);
    RUN(test_writable_script_is_not_run);

    /* Remove the fixture tree. The paths come from mkdtemp, so the command line has no untrusted input. */
    char cmd[PATH_MAX + 16];

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    if (failures == 0) {
        system(cmd);
    } else {
        fprintf(stderr, "%d check(s) failed; fixtures kept in %s\n", failures, root);
    }
    return failures == 0 ? 0 : 1;
}

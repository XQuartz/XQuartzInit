/* SPDX-License-Identifier: MIT */

/* Runs do_privileged_startx() against temporary script directories. */

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "server.h"

static int failures;

#define CHECK(cond, ...) \
    do { \
        if (!(cond)) { \
            failures++; \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__); \
            fprintf(stderr, "\n"); \
        } \
    } while (0)

static void make_temp_dir(char *path, size_t size) {
    const char *tmp = getenv("TMPDIR");
    snprintf(path, size, "%s/privileged_startx_test.XXXXXX", tmp != NULL && tmp[0] != '\0' ? tmp : "/tmp");
    if (mkdtemp(path) == NULL) {
        perror("mkdtemp");
        exit(EXIT_FAILURE);
    }
}

static void write_file(const char *dir, const char *name, const char *body, mode_t mode) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (f == NULL || fputs(body, f) == EOF || fclose(f) != 0) {
        perror(path);
        exit(EXIT_FAILURE);
    }
    if (chmod(path, mode) != 0) {
        perror(path);
        exit(EXIT_FAILURE);
    }
}

/* Writes a script that creates the marker file "<marker_dir>/<marker>" and then exits with `status`. */
static void write_marker_script(const char *dir, const char *name, const char *marker_dir, const char *marker,
                                int status, mode_t mode) {
    char body[PATH_MAX * 2];
    snprintf(body, sizeof(body), "#!/bin/sh\n: > '%s/%s'\nexit %d\n", marker_dir, marker, status);
    write_file(dir, name, body, mode);
}

static bool marker_exists(const char *marker_dir, const char *marker) {
    char path[PATH_MAX];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", marker_dir, marker);
    return lstat(path, &st) == 0;
}

static bool remove_marker(const char *marker_dir, const char *marker) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", marker_dir, marker);
    return unlink(path) == 0;
}

static int remove_entry(const char *path, const struct stat *st __attribute__((unused)),
                        int type __attribute__((unused)), struct FTW *ftw __attribute__((unused))) {
    return remove(path);
}

static void remove_tree(const char *dir) {
    if (nftw(dir, remove_entry, 16, FTW_DEPTH | FTW_PHYS) != 0) {
        fprintf(stderr, "warning: could not remove %s: %s\n", dir, strerror(errno));
    }
}

struct fixture {
    char root[PATH_MAX];
    char scripts[PATH_MAX];
    char markers[PATH_MAX];
    char outside[PATH_MAX];
};

static void fixture_init(struct fixture *fx) {
    make_temp_dir(fx->root, sizeof(fx->root));
    snprintf(fx->scripts, sizeof(fx->scripts), "%s/scripts", fx->root);
    snprintf(fx->markers, sizeof(fx->markers), "%s/markers", fx->root);
    snprintf(fx->outside, sizeof(fx->outside), "%s/outside", fx->root);
    if (mkdir(fx->scripts, 0755) != 0 || mkdir(fx->markers, 0755) != 0 || mkdir(fx->outside, 0755) != 0) {
        perror("mkdir");
        exit(EXIT_FAILURE);
    }
}

static kern_return_t fixture_run(const struct fixture *fx) {
    script_dir = fx->scripts;
    return do_privileged_startx(MACH_PORT_NULL);
}

/* Only regular, executable files run. A symlink must not run, even when its target is executable. */
static void test_filters_non_regular_files(void) {
    struct fixture fx;
    fixture_init(&fx);

    write_marker_script(fx.scripts, "10-regular", fx.markers, "regular", 0, 0755);
    write_marker_script(fx.outside, "target", fx.markers, "symlink-target", 0, 0755);
    char link_target[PATH_MAX];
    snprintf(link_target, sizeof(link_target), "%s/target", fx.outside);
    char link_path[PATH_MAX];
    snprintf(link_path, sizeof(link_path), "%s/20-symlink", fx.scripts);
    if (symlink(link_target, link_path) != 0) {
        perror("symlink");
        exit(EXIT_FAILURE);
    }
    write_marker_script(fx.scripts, "30-not-executable", fx.markers, "not-executable", 0, 0644);
    char dir_path[PATH_MAX];
    snprintf(dir_path, sizeof(dir_path), "%s/40-directory", fx.scripts);
    if (mkdir(dir_path, 0755) != 0) {
        perror("mkdir");
        exit(EXIT_FAILURE);
    }

    kern_return_t kr = fixture_run(&fx);
    CHECK(kr == KERN_SUCCESS, "skipped entries must not make the request fail (kr=%d)", kr);
    CHECK(marker_exists(fx.markers, "regular"), "regular executable file did not run");
    CHECK(!marker_exists(fx.markers, "symlink-target"), "symlink to an executable file ran");
    CHECK(!marker_exists(fx.markers, "not-executable"), "non-executable file ran");

    remove_tree(fx.root);
}

/* Runs a directory that holds one failing script and one later script. The failure must fail the request only. */
static void check_failure_is_reported(const char *name, const char *body) {
    struct fixture fx;
    fixture_init(&fx);

    write_file(fx.scripts, "10-failing", body, 0755);
    write_marker_script(fx.scripts, "20-after", fx.markers, "after", 0, 0755);

    kern_return_t kr = fixture_run(&fx);
    CHECK(kr == KERN_FAILURE, "%s must fail the request (kr=%d)", name, kr);
    CHECK(marker_exists(fx.markers, "after"), "%s stopped the later scripts", name);

    remove_tree(fx.root);
}

static void test_reports_script_failures(void) {
    check_failure_is_reported("a non-zero exit status", "#!/bin/sh\nexit 3\n");
    check_failure_is_reported("a signal", "#!/bin/sh\nkill -KILL $$\n");
    check_failure_is_reported("a missing interpreter line", "echo no interpreter line\n");
}

/* A script starts with only stdin, stdout and stderr open, whatever the daemon holds. */
static void test_script_does_not_inherit_descriptors(void) {
    struct fixture fx;
    fixture_init(&fx);

    int fd = open("/dev/null", O_RDONLY);
    CHECK(fd > STDERR_FILENO, "open: %s", strerror(errno));
    char body[PATH_MAX * 2];
    snprintf(body, sizeof(body),
             "#!/bin/sh\n[ -e /dev/fd/%d ] && : > '%s/leaked'\n[ -e /dev/fd/0 ] && : > '%s/stdin'\n", fd,
             fx.markers, fx.markers);
    write_file(fx.scripts, "10-fds", body, 0755);

    kern_return_t kr = fixture_run(&fx);
    CHECK(kr == KERN_SUCCESS, "descriptor script failed (kr=%d)", kr);
    CHECK(!marker_exists(fx.markers, "leaked"), "script inherited descriptor %d", fd);
    CHECK(marker_exists(fx.markers, "stdin"), "script has no stdin");

    close(fd);
    remove_tree(fx.root);
}

/* A file name is never parsed as shell syntax. */
static void test_name_is_not_shell_syntax(void) {
    struct fixture fx;
    fixture_init(&fx);

    write_marker_script(fx.scripts, "10-$(touch injected) 'a b';", fx.markers, "odd-name", 0, 0755);

    char old_cwd[PATH_MAX];
    CHECK(getcwd(old_cwd, sizeof(old_cwd)) != NULL, "getcwd: %s", strerror(errno));
    CHECK(chdir(fx.root) == 0, "chdir: %s", strerror(errno));

    kern_return_t kr = fixture_run(&fx);
    CHECK(kr == KERN_SUCCESS, "script with shell metacharacters in its name failed (kr=%d)", kr);
    CHECK(marker_exists(fx.markers, "odd-name"), "script with shell metacharacters in its name did not run");
    CHECK(!marker_exists(fx.root, "injected"), "file name was run as a shell command");

    CHECK(chdir(old_cwd) == 0, "chdir back: %s", strerror(errno));
    remove_tree(fx.root);
}

/* A script that succeeds is not reported as failed when the daemon starts with SIGCHLD ignored. */
static void test_ignored_sigchld(void) {
    struct fixture fx;
    fixture_init(&fx);
    write_marker_script(fx.scripts, "10-script", fx.markers, "script", 0, 0755);

    signal(SIGCHLD, SIG_IGN);
    kern_return_t kr = fixture_run(&fx);
    CHECK(kr == KERN_SUCCESS, "SIGCHLD ignored by the daemon failed a successful script (kr=%d)", kr);
    CHECK(marker_exists(fx.markers, "script"), "script did not run");

    remove_tree(fx.root);
}

/* The daemon refuses scripts and script directories that other users can write. */
static void test_rejects_untrusted_files(void) {
    struct fixture fx;
    fixture_init(&fx);

    write_marker_script(fx.scripts, "10-group-writable", fx.markers, "group-writable", 0, 0775);
    write_marker_script(fx.scripts, "20-world-writable", fx.markers, "world-writable", 0, 0757);
    write_marker_script(fx.scripts, "30-trusted", fx.markers, "trusted", 0, 0755);

    kern_return_t kr = fixture_run(&fx);
    CHECK(kr == KERN_FAILURE, "untrusted scripts must fail the request (kr=%d)", kr);
    CHECK(!marker_exists(fx.markers, "group-writable"), "group-writable script ran");
    CHECK(!marker_exists(fx.markers, "world-writable"), "world-writable script ran");
    CHECK(marker_exists(fx.markers, "trusted"), "trusted script did not run");

    remove_tree(fx.root);
}

static void test_rejects_untrusted_directory(void) {
    struct fixture fx;
    fixture_init(&fx);

    write_marker_script(fx.scripts, "10-script", fx.markers, "script", 0, 0755);
    CHECK(chmod(fx.scripts, 0775) == 0, "chmod: %s", strerror(errno));

    kern_return_t kr = fixture_run(&fx);
    CHECK(kr == KERN_FAILURE, "group-writable script directory must fail the request (kr=%d)", kr);
    CHECK(!marker_exists(fx.markers, "script"), "script in a group-writable directory ran");

    /* A missing directory fails the request. */
    char missing[PATH_MAX];
    snprintf(missing, sizeof(missing), "%s/missing", fx.root);
    script_dir = missing;
    kr = do_privileged_startx(MACH_PORT_NULL);
    CHECK(kr == KERN_FAILURE, "missing script directory must fail the request (kr=%d)", kr);

    /* A symlink in place of the directory is not followed. */
    CHECK(chmod(fx.scripts, 0755) == 0, "chmod: %s", strerror(errno));
    char link_path[PATH_MAX];
    snprintf(link_path, sizeof(link_path), "%s/scripts-link", fx.root);
    CHECK(symlink(fx.scripts, link_path) == 0, "symlink: %s", strerror(errno));
    script_dir = link_path;
    kr = do_privileged_startx(MACH_PORT_NULL);
    CHECK(kr == KERN_FAILURE, "symlinked script directory must fail the request (kr=%d)", kr);
    CHECK(!marker_exists(fx.markers, "script"), "script behind a symlinked directory ran");

    /* A trailing slash does not hide the symlink. */
    char slashed[PATH_MAX];
    snprintf(slashed, sizeof(slashed), "%s/", link_path);
    script_dir = slashed;
    kr = do_privileged_startx(MACH_PORT_NULL);
    CHECK(kr == KERN_FAILURE, "symlinked script directory with a trailing slash must fail the request (kr=%d)", kr);
    CHECK(!marker_exists(fx.markers, "script"), "script behind a symlinked directory with a trailing slash ran");

    remove_tree(fx.root);
}

/* The daemon refuses a script directory below a parent that other users can write. */
static void test_rejects_untrusted_parent(void) {
    struct fixture fx;
    fixture_init(&fx);

    char parent[PATH_MAX], scripts[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s/parent", fx.root);
    snprintf(scripts, sizeof(scripts), "%s/scripts", parent);
    CHECK(mkdir(parent, 0755) == 0, "mkdir: %s", strerror(errno));
    CHECK(mkdir(scripts, 0755) == 0, "mkdir: %s", strerror(errno));
    write_marker_script(scripts, "10-script", fx.markers, "script", 0, 0755);

    script_dir = scripts;
    kern_return_t kr = do_privileged_startx(MACH_PORT_NULL);
    CHECK(kr == KERN_SUCCESS, "script below a trusted parent failed (kr=%d)", kr);
    CHECK(marker_exists(fx.markers, "script"), "script below a trusted parent did not run");

    CHECK(chmod(parent, 0775) == 0, "chmod: %s", strerror(errno));
    CHECK(remove_marker(fx.markers, "script"), "could not reset the marker");
    kr = do_privileged_startx(MACH_PORT_NULL);
    CHECK(kr == KERN_FAILURE, "script below a group-writable parent must fail the request (kr=%d)", kr);
    CHECK(!marker_exists(fx.markers, "script"), "script below a group-writable parent ran");

    remove_tree(fx.root);
}

static void test_empty_directory_succeeds(void) {
    struct fixture fx;
    fixture_init(&fx);

    kern_return_t kr = fixture_run(&fx);
    CHECK(kr == KERN_SUCCESS, "empty script directory must not fail the request (kr=%d)", kr);

    remove_tree(fx.root);
}

#ifdef LAUNCH_JOBKEY_MACHSERVICES
/* The idle timer restarts when a request ends, so a long script does not count as idle time. */
static void test_idle_timer_restarts_after_scripts(void) {
    struct fixture fx;
    fixture_init(&fx);

    write_file(fx.scripts, "10-slow", "#!/bin/sh\nsleep 1\n", 0755);

    uint64_t before = idle_clock_ns();
    kern_return_t kr = fixture_run(&fx);
    CHECK(kr == KERN_SUCCESS, "slow script failed (kr=%d)", kr);

    /* The script ran for at least one second, so only a stamp taken after it ends is one second past `before`. */
    uint64_t lastmsg = atomic_load(&idle_globals.lastmsg);
    CHECK(lastmsg >= before + 1000000000ull,
          "idle timer was not restarted after the script (before=%llu, lastmsg=%llu)", (unsigned long long)before,
          (unsigned long long)lastmsg);

    remove_tree(fx.root);
}
#endif

/* A script that hangs is killed together with its children, and the later scripts still run. */
static void test_kills_hung_script(void) {
    struct fixture fx;
    fixture_init(&fx);

    char body[PATH_MAX * 2];
    snprintf(body, sizeof(body), "#!/bin/sh\nsleep 60 &\necho $! > '%s/child.pid'\nwait\n", fx.markers);
    write_file(fx.scripts, "10-hang", body, 0755);
    write_marker_script(fx.scripts, "20-after", fx.markers, "after", 0, 0755);

    unsigned saved_timeout = script_timeout;
    script_timeout = 10;
    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    kern_return_t kr = fixture_run(&fx);
    uint64_t elapsed_seconds = (clock_gettime_nsec_np(CLOCK_MONOTONIC) - start) / 1000000000ull;
    script_timeout = saved_timeout;

    CHECK(kr == KERN_FAILURE, "a script that timed out must fail the request (kr=%d)", kr);
    CHECK(marker_exists(fx.markers, "after"), "a timed-out script stopped the later scripts");
    CHECK(elapsed_seconds < 30, "the timeout did not stop the script (took %llu s)",
          (unsigned long long)elapsed_seconds);

    /* The child may need a moment to be reaped after the kill. Poll until a deadline. */
    char pid_path[PATH_MAX];
    snprintf(pid_path, sizeof(pid_path), "%s/child.pid", fx.markers);
    FILE *f = fopen(pid_path, "r");
    long child = 0;
    CHECK(f != NULL && fscanf(f, "%ld", &child) == 1 && child > 1, "the script did not record its child");
    if (f != NULL) {
        fclose(f);
    }
    if (child > 1) {
        bool gone = false;
        for (int i = 0; i < 3000 && !gone; i++) {
            gone = kill((pid_t)child, 0) == -1 && errno == ESRCH;
            if (!gone) {
                usleep(10000);
            }
        }
        CHECK(gone, "child process %ld of the timed-out script survived", child);
    }

    remove_tree(fx.root);
}

/* The daemon refuses a script directory below an untrusted parent, so the tests need a trusted TMPDIR. */
static bool temp_dir_is_trusted(void) {
    char path[PATH_MAX], resolved[PATH_MAX];

    make_temp_dir(path, sizeof(path));
    bool trusted = realpath(path, resolved) != NULL && ancestors_are_trusted(resolved);
    rmdir(path);
    return trusted;
}

int main(void) {
    if (!temp_dir_is_trusted()) {
        fprintf(stderr, "SKIP: a parent of TMPDIR is not owned by root or this user, or others can write it\n");
        return 77;
    }
    test_filters_non_regular_files();
    test_reports_script_failures();
    test_script_does_not_inherit_descriptors();
    test_ignored_sigchld();
    test_kills_hung_script();
    test_name_is_not_shell_syntax();
    test_rejects_untrusted_files();
    test_rejects_untrusted_directory();
    test_rejects_untrusted_parent();
    test_empty_directory_succeeds();
#ifdef LAUNCH_JOBKEY_MACHSERVICES
    test_idle_timer_restarts_after_scripts();
#endif

    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

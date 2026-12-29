/* SPDX-License-Identifier: MIT */

/* Runs do_privileged_startx() against temporary script directories. */

#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern const char *script_dir;
extern kern_return_t do_privileged_startx(mach_port_t test_port);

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

int main(void) {
    test_filters_non_regular_files();

    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

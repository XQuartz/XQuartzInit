/* SPDX-License-Identifier: MIT */

#include "lsx.h"

#include <errno.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

NS_ASSUME_NONNULL_BEGIN

void lsx_log(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

@implementation LSXResolver
@end

NSString *_Nullable lsx_resolve_app(LSXResolver *r, NSString *_Nullable *_Nonnull error)
{
    *error = nil;

    NSString *path = r.readPref(@LSX_PREF_APP_PATH);
    if (path.length > 0) {
        /* An explicit app path overrides the bundle identifier, even if the path is invalid. */
        if (r.isBundle(path)) {
            return path;
        }
        *error = [NSString stringWithFormat:@"%s \"%@\" is not an application bundle", LSX_PREF_APP_PATH, path];
        return nil;
    }

    NSString *bundle_id = r.readPref(@LSX_PREF_BUNDLE_ID);
    if (bundle_id.length == 0) {
        bundle_id = r.defaultBundleID;
    }

    NSString *result = r.findApp(bundle_id);
    if (result == nil) {
        *error = [NSString stringWithFormat:@"no application with the bundle identifier \"%@\"", bundle_id];
    }
    return result;
}

int lsx_spawn_and_wait(char *_Nullable const argv[_Nonnull], char *_Nullable const envp[_Nonnull])
{
    pid_t child;
    int status;

    if (argv[0] == NULL) {
        return 127;
    }

    int err = posix_spawnp(&child, argv[0], NULL, NULL, argv, envp);

    if (err != 0) {
        lsx_log("launchd_startx: cannot run %s: %s", argv[0], strerror(err));
        return 127;
    }
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            return 127;
        }
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1;
}

NS_ASSUME_NONNULL_END

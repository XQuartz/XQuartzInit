/* SPDX-License-Identifier: MIT */

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include "xqi_log.h"

#include <stddef.h>

#if defined(MAC_OS_X_VERSION_10_12) && MAC_OS_X_VERSION_MIN_REQUIRED >= MAC_OS_X_VERSION_10_12

#include <pthread.h>

static os_log_t xqi_oslog;
static const char *xqi_log_category = "default";

static void xqi_log_init_once(void)
{
    xqi_oslog = os_log_create(BUNDLE_ID_PREFIX, xqi_log_category);
}

void xqi_log_init(const char *label, const char *category)
{
    (void)label;
    if (category != NULL && category[0] != '\0') {
        xqi_log_category = category;
    }
    (void)xqi_log_get();
}

os_log_t xqi_log_get(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;

    pthread_once(&once, xqi_log_init_once);
    return xqi_oslog;
}

#else

#include <unistd.h>

void xqi_log_init(const char *label, const char *category)
{
    aslclient aslc;

    (void)category;
    aslc = asl_open(label, BUNDLE_ID_PREFIX, ASL_OPT_NO_DELAY);
    asl_log_descriptor(aslc, NULL, ASL_LEVEL_INFO, STDOUT_FILENO, ASL_LOG_DESCRIPTOR_WRITE);
    asl_log_descriptor(aslc, NULL, ASL_LEVEL_NOTICE, STDERR_FILENO, ASL_LOG_DESCRIPTOR_WRITE);
}

#endif

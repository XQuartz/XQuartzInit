/* SPDX-License-Identifier: MIT */

#ifndef XQI_LOG_H
#define XQI_LOG_H

#include <AvailabilityMacros.h>

/* Call before spawning threads to set the log category (os_log) or redirect stdout/stderr (ASL). */
void xqi_log_init(const char *label, const char *category);

#if defined(MAC_OS_X_VERSION_10_12) && MAC_OS_X_VERSION_MIN_REQUIRED >= MAC_OS_X_VERSION_10_12

#include <os/log.h>

os_log_t xqi_log_get(void);

#define xqi_log(fmt, ...)       os_log(xqi_log_get(), fmt, ##__VA_ARGS__)
#define xqi_log_info(fmt, ...)  os_log_info(xqi_log_get(), fmt, ##__VA_ARGS__)
#define xqi_log_debug(fmt, ...) os_log_debug(xqi_log_get(), fmt, ##__VA_ARGS__)
#define xqi_log_error(fmt, ...) os_log_error(xqi_log_get(), fmt, ##__VA_ARGS__)

#else

#include <asl.h>

#define xqi_log(fmt, ...)       asl_log(NULL, NULL, ASL_LEVEL_NOTICE, fmt, ##__VA_ARGS__)
#define xqi_log_info(fmt, ...)  asl_log(NULL, NULL, ASL_LEVEL_INFO, fmt, ##__VA_ARGS__)
#define xqi_log_debug(fmt, ...) asl_log(NULL, NULL, ASL_LEVEL_DEBUG, fmt, ##__VA_ARGS__)
#define xqi_log_error(fmt, ...) asl_log(NULL, NULL, ASL_LEVEL_ERR, fmt, ##__VA_ARGS__)

#endif

#endif

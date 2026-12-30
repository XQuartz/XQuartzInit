/* SPDX-License-Identifier: MIT */

#ifndef PRIVILEGED_STARTX_SERVER_H
#define PRIVILEGED_STARTX_SERVER_H

#include <launch.h>
#include <mach/mach.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

/* Directory that holds the scripts to run. */
extern const char *script_dir;

/* Seconds a script may run before it is killed. */
extern unsigned script_timeout;

#ifdef LAUNCH_JOBKEY_MACHSERVICES
/* State shared by the request thread and the idle thread. */
struct idle_globals {
    mach_port_t mp;
    long timeout;
    _Atomic uint64_t lastmsg; /* idle_clock_ns() at the last request start or end */
};

extern struct idle_globals idle_globals;

/* Monotonic time in nanoseconds, so a wall-clock step cannot change the idle time. */
uint64_t idle_clock_ns(void);
#endif

kern_return_t do_privileged_startx(mach_port_t test_port);

/* Whether every parent of the resolved directory is owned by root or this user and not writable by others. */
bool ancestors_are_trusted(const char *resolved);

#endif

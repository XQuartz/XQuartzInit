/* SPDX-License-Identifier: MIT */

/* Private header (not installed). Used by launchd_startx tests to check in over a test connection. */

#import <xpc/xpc.h>

#import "XQuartzInit.h"

NS_ASSUME_NONNULL_BEGIN

@interface XQICheckIn (XQIPrivate)

/// Performs a single check-in on an open connection without retries or retaining the connection. Set hasSockets to YES
/// when re-checking in after a job restart (no descriptor is returned, and *checkIn is set to nil on success).
+ (BOOL)checkInOnConnection:(xpc_connection_t)connection
                    timeout:(unsigned)seconds
                 hasSockets:(BOOL)hasSockets
                    checkIn:(XQICheckIn *_Nullable *_Nullable)checkIn
                      error:(NSError *_Nullable *_Nullable)error;

@end

NS_ASSUME_NONNULL_END

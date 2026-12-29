/* SPDX-License-Identifier: MIT */

#ifndef LSX_LAUNCH_H
#define LSX_LAUNCH_H

#include "lsx.h"

NS_ASSUME_NONNULL_BEGIN

/* Returns true if path is an application bundle. */
bool lsx_is_bundle(NSString *path);
/* Returns the path of the app matching bundle_id, or nil if none is found. */
NSString *_Nullable lsx_find_app(NSString *bundle_id);
/* Returns the integer XQuartzInitProtocol value from the app's Info.plist, or 0 if missing or invalid. */
int lsx_app_launch_protocol(NSString *path);
/* Launches the app, or reuses an already-running instance. For a new launch, done is called once with started=true
 * and again with the final result. */
void lsx_launch_app(NSString *path, LSXLaunchDone done);

NS_ASSUME_NONNULL_END

#endif

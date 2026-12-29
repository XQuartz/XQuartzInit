/* SPDX-License-Identifier: MIT */

/*
 * XQuartzInit: client library for launchd_startx.
 *
 * An X11 app checks in at startup to receive the launchd DISPLAY socket. Because this library and launchd_startx ship
 * in the same package, their wire protocol is private and may change with the package.
 */

#import <Foundation/Foundation.h>

/// Exports a symbol from the library; all other symbols are hidden.
#define XQI_EXPORT __attribute__((visibility("default")))

NS_ASSUME_NONNULL_BEGIN

XQI_EXPORT extern NSErrorDomain const XQIErrorDomain;

typedef NS_ERROR_ENUM(XQIErrorDomain, XQIErrorCode) {
    /// launchd_startx is not available because the LaunchAgent is not loaded.
    XQIErrorUnavailable = 1,
    /// launchd_startx did not respond in time.
    XQIErrorTimedOut = 2,
    /// launchd_startx refused the check-in, or its reply was invalid. NSUnderlyingErrorKey carries the POSIX error
    /// (also populated for XQIErrorBusy and XQIErrorUnsupported), and NSLocalizedDescriptionKey holds the message from
    /// launchd_startx.
    XQIErrorRefused = 3,
    /// Another process already holds the DISPLAY socket.
    XQIErrorBusy = 4,
    /// launchd_startx is running the legacy startup flow for an app that does not declare XQuartzInitProtocol.
    XQIErrorUnsupported = 5,
} NS_SWIFT_NAME(XQuartzInitError);

/// The result of checking in with launchd_startx.
///
/// The app must set the integer key `XQuartzInitProtocol` to 1 or higher in its Info.plist. Without it, launchd_startx
/// runs the legacy startup flow and check-in fails with `XQIErrorUnsupported`. This key is separate from the internal
/// XPC message version kept in sync between libXQuartzInit and launchd_startx.
NS_SWIFT_NAME(XQICheckIn)
XQI_EXPORT
@interface XQICheckIn : NSObject

/// The listening DISPLAY socket from launchd. The handle owns the file descriptor and closes it on deallocation.
/// FD_CLOEXEC is set so child processes do not inherit the socket.
@property (nonatomic, readonly) NSFileHandle *displaySocket;

/// The filesystem path of the socket, if known to launchd_startx.
@property (nonatomic, readonly, copy, nullable) NSString *displaySocketPath;

/// YES if launchd_startx launched the app because a client connected to the DISPLAY socket. In that case the user did
/// not open the app directly, so the app should not start its own default client.
@property (nonatomic, readonly) BOOL launchedForClient;

/// Checks in with launchd_startx and waits for a reply. This call blocks the calling thread; do not invoke it on the
/// main thread. On success, the library keeps its XPC connection open and re-registers this process as the socket
/// holder if launchd_startx restarts (logging to stderr if re-registration fails). The app retains the socket for the
/// lifetime of the process.
/// @param timeout Maximum wait time in seconds for the entire call, including waiting for another in-flight check-in
/// and retries. Rounded up to a whole second and clamped to [1, 3600]. Because an on-demand job can take several
/// seconds to respond, the library retries on a fresh connection with increasing per-attempt timeouts. After
/// XQIErrorTimedOut, the job may still consider this process the holder, so calling check-in again is safe.
/// @param error Set on failure with the reason the check-in did not succeed.
+ (nullable instancetype)checkInSynchronouslyWithTimeout:(NSTimeInterval)timeout
                                                   error:(NSError **)error
    NS_SWIFT_NAME(checkInSynchronously(timeout:));

/// Checks in asynchronously and invokes completionHandler on a global dispatch queue.
+ (void)checkInWithTimeout:(NSTimeInterval)timeout
         completionHandler:(void (^)(XQICheckIn *_Nullable checkIn, NSError *_Nullable error))completionHandler
    NS_SWIFT_NAME(checkIn(timeout:completionHandler:));

- (instancetype)init NS_UNAVAILABLE;
+ (instancetype)new NS_UNAVAILABLE;

@end

NS_ASSUME_NONNULL_END

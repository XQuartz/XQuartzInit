# The check-in protocol

The app connects to the Mach service `<prefix>.startx` with `xpc_connection_create_mach_service` and keeps the
connection open. It sends one request and receives one reply. The job reads the app's PID from the XPC connection.

## Request

```
version      int64   XQI_PROTOCOL_VERSION, or an older version supported by the job.
op           string  "checkin".
has_sockets  bool    Set when the app already holds the DISPLAY socket (for example, when re-checking in after
                     the job restarts). The job sends no descriptor in this case.
want         array   Optional. Names of the requested sockets, matching the environment variable that holds each
                     socket path. "DISPLAY" is the only supported name.
```

## Reply

```
version       int64  XQI_PROTOCOL_VERSION.
error         int64  0 on success, or a POSIX errno value (see below).
error_message string Present when error is non-zero. A human-readable error message the app can display to the
                     user. Error replies contain only version, error, and error_message. Success replies to
                     has_sockets requests contain only version and error.
sockets       dict   "DISPLAY": the listening descriptor, set with xpc_dictionary_set_fd. The descriptor does
                     not have FD_CLOEXEC set. The client MUST set FD_CLOEXEC so child processes do not inherit
                     the socket. libXQuartzInit does this automatically.
paths         dict   "DISPLAY": the filesystem path of the socket, present when known to the job.
launched_for  string "client" if the job launched the app; "checkin" if the app was already running. The app
                     starts its default client only for "checkin".
```

## Errors

```
EPROTO  The version or op is invalid, or the peer has exited.
ENOENT  The app requested a socket other than "DISPLAY", or the job has no socket and the app holds none.
EBUSY   Another process already holds the socket.
EAGAIN  Too many check-ins are waiting for the app launch to complete, or the job is exiting after ESTALE.
        The app can retry.
EMFILE  The job could not duplicate the descriptor. The app can retry.
ESTALE  The request version is newer than the job's protocol version. The job sends this reply and exits so
        launchd starts the newer job for the next message, and the library retries. The job exits when the
        client closes its connection, or after 2 seconds. A client cancels the connection and retries on a new
        one. If another process holds the socket, the job stays running and replies EBUSY instead.
ENOTSUP The job is running the legacy startup flow (for an app without XQuartzInitProtocol >= 1) and does not
        accept check-ins.
```

A repeat check-in from the current holder without `has_sockets` returns the descriptor again, allowing recovery from a
lost reply. The job keeps its own copy of the descriptor for the holder's lifetime, exits when the holder exits, and
lets launchd start a new job for the next client.

An app without `XQuartzInitProtocol` (`XQI_APP_PROTOCOL_KEY`) set to `1` (`XQI_APP_PROTOCOL_MIN`) or higher does not
use this protocol. The job runs the legacy flow for it and answers any check-in on the service with `ENOTSUP`.

# The privileged_startx protocol

The `privileged_startx` client connects to the Mach service `<prefix>.privileged_startx` with
`xpc_connection_create_mach_service` and sends `ping` followed by `run`. The LaunchDaemon runs every executable regular
file in its script directory as root, in name order, and replies once the last script finishes. Protocol constants are
defined in `privileged_startx/xqi_privileged.h`. Any local user can send a request; requests pass no arguments to the
scripts.

## Request

```
version  int64   XQI_PRIVILEGED_PROTOCOL_VERSION (1).
op       string  "ping": reply immediately without running scripts. The client sends this first because an older MIG
                 daemon never answers XPC messages. A ping resets the idle timer.
                 "run": run the scripts and reply after the last one finishes.
```

## Reply

```
version        int64   XQI_PRIVILEGED_PROTOCOL_VERSION. Included on error replies as well, so clients can distinguish a
                       protocol refusal from a reply by an older daemon.
error          int64   0 if every script succeeded, or a POSIX errno value (see below).
error_message  string  Present when error is non-zero. Names the first script that failed and the reason. Never
                       contains script output, which goes to the daemon's log only.
```

## Errors

```
EPROTO    The version or op is not supported.
EIO       A script failed, timed out, could not start, or was skipped after the batch limit expired. The daemon still
          runs the remaining scripts.
ENOENT    The script directory does not exist. No script runs.
ENOTDIR   The script directory is not a directory, or is a symbolic link. No script runs.
EPERM     The script directory or a parent directory fails ownership or write-permission checks. No script runs. Other
          errno values, such as EACCES, report a failure to read the script directory.
EAGAIN    Too many pending requests are queued. The client retries.
ECANCELED The daemon is shutting down and refuses requests until its running scripts finish and it exits. The client
          retries once per second for up to 670 seconds while waiting for launchd to start a new daemon.
ENOMEM    The daemon is out of memory.
```

## Versions

A daemon accepts only its own version and replies to any other with `EPROTO` and its own version. Version bumps require
updating the client and daemon together.

Installing a new client and daemon requires reloading the launchd job; the installer or user must do this. If an older
daemon is still running, the client's `ping` times out after 10 seconds and instructs the user to reload the job. A new
daemon started by launchd under an older plist lacks the updated `ExitTimeOut`, so launchd may terminate it mid-batch.

## Behavior

- All scripts in a batch share a 600-second limit. No script runs longer than that, and any script not yet started when
  the limit expires fails. A script that exceeds its limit receives SIGTERM, followed by SIGKILL to its process group
  5 seconds later.
- The daemon runs one batch of scripts at a time. Requests arriving during a run wait, and one subsequent batch
  satisfies all of them. At least one second passes between consecutive batch starts. A request waits for at most two
  batches, so the client allows 1270 seconds for a `run` reply.
- Client disconnection does not stop a running batch. Retrying `run` after a connection error can execute the scripts
  twice, so scripts must be idempotent.
- The daemon exits after `idle-timeout` seconds without a request, and after SIGTERM once running scripts finish and
  pending replies flush. The job plist sets `ExitTimeOut` to 640 seconds: a 600-second batch, 5 seconds of kill grace,
  5 seconds to flush replies, and a margin. While waiting to exit, the daemon refuses requests with `ECANCELED`. If a
  request arrives as the daemon exits, the client sees a connection error and retries once.
- A script without an interpreter line runs under `/bin/sh`.
- Scripts run with `PATH=/usr/bin:/bin:/usr/sbin:/sbin`, the daemon's umask (`022`), stdin from `/dev/null`, and no
  inherited file descriptors. The daemon refuses to run any script not owned by its effective user or writable by group
  or others, and reports it as an error.

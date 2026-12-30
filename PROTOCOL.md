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

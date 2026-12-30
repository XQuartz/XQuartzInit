# XQuartzInit

The launchd integration for XQuartz: the components that launch the X11 app and hand it the launchd `DISPLAY` socket.

- `libXQuartzInit`: client library that an X11 app links to check in with `launchd_startx` and receive the socket.
- `launchd_startx` (`user_startx/`): LaunchAgent job that launches the configured app and hands it the socket.
- `privileged_startx`: LaunchDaemon helper that prepares system directories and the font cache.

## History

These files originally lived in the `launchd/` directory of the [xinit](https://gitlab.freedesktop.org/xorg/app/xinit)
repository, from the initial launchd support in 2007 until their move here.
This repository preserves the history of that directory and omits all other files from xinit.
Paths are rewritten so `launchd/user_startx/startx.plist.cpp` in xinit is `user_startx/startx.plist.cpp` here.
Commit hashes differ from xinit, and xinit release tags are not copied.

The commit "meson: Build XQuartzInit standalone" makes this repository build on its own with meson.
The next commit ("launchd_startx: Add a new DISPLAY socket handoff and app launch protocol") introduces
`libXQuartzInit`, the check-in protocol, and the new `launchd_startx`.

**History before those commits is for reference only.** It does not build standalone because it depends on the rest of
the xinit tree (`config.h`, `startx`, and the top-level build files). Do not use it to build a release.

## Building a legacy version

To build the launchd programs as they existed before `libXQuartzInit`, build from the xinit repository instead.
Both builds below include `startx`, the legacy `startx` LaunchAgent flow, and `privileged_startx`.

```sh
git clone https://gitlab.freedesktop.org/xorg/app/xinit.git
cd xinit
```

With autotools, build the release `xinit-1.4.4`:

```sh
git checkout xinit-1.4.4
./autogen.sh --with-launchd --with-bundle-id-prefix=org.xquartz
make
```

With meson, build the last commit before `libXQuartzInit`, `e2762c3`
("startx: Accept byte-swapped clients on Darwin").
The meson build for `launchd/` is not included in any xinit release:

```sh
git checkout e2762c3
meson setup build -Dlaunchd=enabled -Dbundle-id-prefix=org.xquartz
meson compile -C build
```

See `configure.ac` and `meson.options` at those revisions in xinit for the legacy build option names.

## Protocol

See `PROTOCOL.md` for the check-in protocol between the app and `launchd_startx`.

## Building

XQuartzInit builds with meson on macOS only.
Building requires `mig` (from Xcode), the Foundation, CoreFoundation, CoreServices, and AppKit frameworks, and
`/usr/bin/cpp`.

```sh
meson setup build -Dprefix=/opt/X11 -Dbundle-id-prefix=org.xquartz
meson compile -C build
meson test -C build
meson install -C build
```

| Option | Default | Meaning |
|---|---|---|
| `bundle-id-prefix` | `org.x` | Prefix for launchd labels, the Mach service, and the socket key. |
| `launchd-app-bundle-id` | `<bundle-id-prefix>.X11` | Default app bundle identifier that `launchd_startx` launches. |
| `launchagents-xserver` | none | X server path passed to `startx` for apps without `XQuartzInitProtocol`. |
| `launchagents-dir` | `/Library/LaunchAgents` | Install directory for the LaunchAgent plist. |
| `launchdaemons-dir` | `/Library/LaunchDaemons` | Install directory for the LaunchDaemon plist. |
| `xinitdir` | `<prefix>/<sysconfdir>/X11/xinit` | xinit configuration directory (`privileged_startx.d` installs here). |

For apps that do not support the check-in protocol, the LaunchAgent runs `<bindir>/startx` from the xinit package.
Install xinit if you still need to support those apps.

`launchagents-dir` and `launchdaemons-dir` default to absolute system paths, so set `DESTDIR` (or override both
options) for an unprivileged staging install.

Clients link `libXQuartzInit` with `pkg-config XQuartzInit`. Swift clients pass the module map from
`pkg-config --variable=modulemap XQuartzInit` via `-fmodule-map-file`.

## privileged_startx scripts

`privileged_startx` runs the executable files in `privileged_startx.d` as root, in name order, when X11 starts.
The daemon refuses to run a script unless all of these hold:

- The script is a regular file (not a symlink) with the user execute bit set.
- The script is owned by the user the daemon runs as (root), and group and others cannot write it.
- The script directory is not a symlink and meets the same owner and write rules.
- Every parent of the script directory is owned by root or the daemon user, and group and others cannot write it
  (unless the sticky bit is set). A prefix such as a Homebrew `/usr/local` (`root:admin 0775`) fails this check.

A script that fails these checks makes the request fail, and the other scripts still run. A script directory or parent
that fails them makes the request fail before any script runs. An installation that runs `meson install` without root
leaves the scripts owned by that user, so the daemon refuses them.

A script starts with default signals and only stdin (`/dev/null`), stdout and stderr open. No shell runs it, so it needs
an interpreter line (`#!/bin/sh`). Each script runs in its own process group. The daemon kills the group of a script
that runs longer than 600 seconds. It does not kill children that a script leaves running after it exits.

## License

MIT. See `COPYING`. Each source file also states its license in its header.

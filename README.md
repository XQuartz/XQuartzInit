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

**History before that commit is for reference only.** It does not build standalone because it depends on the rest of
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

## Building

XQuartzInit builds with meson on macOS only.
Building requires `mig` (from Xcode) and `/usr/bin/cpp`.

```sh
meson setup build -Dprefix=/opt/X11 -Dbundle-id-prefix=org.xquartz
meson compile -C build
meson install -C build
```

| Option | Default | Meaning |
|---|---|---|
| `bundle-id-prefix` | `org.x` | Prefix for launchd labels, the Mach service, and the socket key. |
| `launchagents-xserver` | none | X server path passed to `startx`. |
| `launchagents-dir` | `/Library/LaunchAgents` | Install directory for the LaunchAgent plist. |
| `launchdaemons-dir` | `/Library/LaunchDaemons` | Install directory for the LaunchDaemon plist. |
| `xinitdir` | `<prefix>/<sysconfdir>/X11/xinit` | xinit configuration directory (`privileged_startx.d` installs here). |

`launchagents-dir` and `launchdaemons-dir` default to absolute system paths, so set `DESTDIR` (or override both
options) for an unprivileged staging install.

## License

MIT. See `COPYING`. Each source file also states its license in its header.

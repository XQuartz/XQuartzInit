# XQuartzInit

The launchd side of XQuartz: the pieces that start the X11 app and hand it the launchd `DISPLAY` socket.

- `libXQuartzInit`: the library that an X11 app links to check in with `launchd_startx` and receive the socket.
- `launchd_startx` (`user_startx/`): the LaunchAgent job. It launches the configured app and hands it the socket.
- `privileged_startx`: the LaunchDaemon helper that prepares the system directories and the font cache.

## History

These files lived in the `launchd/` directory of the [xinit](https://gitlab.freedesktop.org/xorg/app/xinit)
repository, from the first launchd support in 2007 until the move to this repository.
This repository keeps the history of that directory and drops the history of every file outside of it.
The paths are rewritten, so `launchd/user_startx/startx.plist.cpp` in xinit is `user_startx/startx.plist.cpp` here.
Commit hashes differ from the xinit repository, and the release tags of xinit are not copied.

The commit titled "launchd_startx: Add a new DISPLAY socket handoff and app launch protocol" introduces
`libXQuartzInit`, the check-in protocol and the new `launchd_startx`.
This repository builds from that commit on.

**The history before that commit is for information only.** It does not build on its own, because it depends on the
rest of the xinit tree (`config.h`, `startx` and the top-level build files).
Do not use it to build a release.

## Building a legacy version

To build the launchd programs as they were before `libXQuartzInit`, use the xinit repository instead of this one.
Both of these builds include `startx`, the `startx` LaunchAgent flow and `privileged_startx`.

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
The meson build of the `launchd/` directory is not in any release:

```sh
git checkout e2762c3
meson setup build -Dlaunchd=enabled -Dbundle-id-prefix=org.xquartz
meson compile -C build
```

The option names of the legacy builds are the ones that xinit documents in `configure.ac` and `meson.options` at
those revisions.

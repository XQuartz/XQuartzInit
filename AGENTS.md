# Instructions for agents

Read this file before changing code, tests, documentation, or git history in this repository.

## Code

- Library and check-in protocol symbols use the prefix `XQI` for types and macros and `xqi_` for functions.
  `launchd_startx` symbols use `LSX` and `lsx_`.
- `libXQuartzInit` and `user_startx` are Objective-C with ARC. Do not manually release XPC or dispatch objects.
  `privileged_startx` is C.
- Keep lines in source files (code and comments) to at most 120 columns. Wrap longer lines by hand.
- Indent with four spaces in C, Objective-C, Python, and meson files. Do not use tabs except in files that require
  them, such as Makefiles.
- Leave no trailing whitespace. End every file with a newline.
- Always use braces for `if`, `else`, `for`, `while`, and `do` statements, even for single-statement bodies.

## Objective-C

- Wrap every Objective-C header and implementation file in `NS_ASSUME_NONNULL_BEGIN` and `NS_ASSUME_NONNULL_END`. Mark
  every pointer that can be nil with `nullable` so nullability is accurate for Objective-C and Swift.

## Comments and text

- Comments explain why, not what. The code shows what.
- Keep comments short (at most about three lines). State the reason or invariant, and stop.
- Comments must stand alone. Never refer to a commit, patch series, review, or earlier version of the code.
- Write comments, commit messages, and documentation in clear, concise technical English: short sentences, active
  voice, simple tenses, and consistent terminology. Avoid filler adverbs and marketing language.

## Build and test

Build and test with meson. `README.md` gives the options.

    meson setup build -Dprefix=/opt/X11 -Dbundle-id-prefix=org.xquartz
    meson compile -C build
    meson test -C build --print-errorlogs

A sanitizer build uses a separate build directory:

    meson setup build-asan -Db_sanitize=address,undefined
    meson test -C build-asan --print-errorlogs

Save the full build output to a file. Do not cut it with `head` or `tail`.

Tests must not be flaky:

- Do not use blind sleeps. Wait for an event, or poll for a condition until a deadline.
- Give each wait a timeout large enough to hold on a loaded machine. Give each test a meson timeout of at least 60 s
  and at least five times its run time. Use `meson test -t N` to scale timeouts on a slow machine.
- A test that fails once and passes on a rerun has a bug. Find the cause and fix it.

## Commits

- Branches should follow the recipe development model rather than the worklog model:
  - See https://www.bitsnbites.eu/git-history-work-log-vs-recipe
  - No "fixup" or "cleanup" commits that patch earlier commits in the same series.
  - Each commit is one logical change. Split a commit that holds several logical changes into separate commits, but do
    not split below a meaningful unit (a new feature and its tests belong in one commit).
- Every commit must build and pass all tests.

Commit message format:

    <subsystem>: <brief description>

    <body>

    Fixes: https://github.com/XQuartz/XQuartzInit/issues/<number>
    Signed-off-by: Jeremy Huddleston Sequoia <jeremyhu@apple.com>

- Keep the title to at most 72 columns.
- Put a blank line after the title. Wrap body lines at 72 columns.
- Explain the reason for the change and the new behavior in the body. Use past tense for the old behavior. Keep the
  body to at most two short paragraphs, and do not repeat what the diff shows.
- Put a blank line before the trailer lines. The `Fixes` line is optional. Always include `Signed-off-by` by hand; do
  not use `git commit -s`.

## Safety

- Never run `launchctl bootstrap`, `kickstart`, `enable`, or `disable`. The user runs them.
- Do not start, stop, or drive an XQuartz app that the user is running.
- Never send synthetic keyboard or mouse events to the machine.
- Use `mktemp` for temporary files so parallel sessions do not collide.

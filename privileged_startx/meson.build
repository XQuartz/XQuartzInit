# SPDX-License-Identifier: MIT

privstartxdir = xinitdir / 'privileged_startx.d'

# Seconds without a request before the daemon exits.
idle_timeout = get_option('idle-timeout')

# Seconds launchd allows for exit after SIGTERM: batch (600), kill grace (5), reply flush (5), and margin.
# Verified by _Static_assert in server.c.
exit_timeout = 640

# The daemon code uses blocks with the plain C XPC and dispatch APIs.
privileged_c_args = ['-fblocks']

# The script runner and the XPC server, shared by the daemon and its tests.
xqi_privileged_core = static_library(
    'xqi_privileged_core',
    [config_h, 'runner.c', 'priv_server.c'],
    include_directories: [top_inc, common_inc],
    link_with: xqi_log,
    c_args: privileged_c_args + [f'-DBINDIR="@bindir@"'],
)

executable(
    'privileged_startx',
    [
        config_h,
        'server.c',
        'client.c',
        'privileged_startx.c',
    ],
    include_directories: [top_inc, common_inc],
    link_with: [xqi_privileged_core, xqi_log],
    c_args: privileged_c_args + [
        f'-DXINITDIR="@xinitdir@"',
        f'-DSCRIPTDIR="@privstartxdir@"',
        f'-DBINDIR="@bindir@"',
        f'-DIDLE_TIMEOUT=@idle_timeout@',
        f'-DEXIT_TIMEOUT=@exit_timeout@',
    ],
    install: true,
    install_dir: get_option('libexecdir'),
)

test(
    'privileged_startx_runner',
    executable(
        'privileged_startx_test',
        [config_h, 'privileged_startx_test.c'],
        include_directories: [top_inc, common_inc],
        link_with: [xqi_privileged_core, xqi_log],
        c_args: privileged_c_args + [f'-DBINDIR="@bindir@"'],
    ),
    timeout: 180,
)

test(
    'privileged_startx_xpc',
    executable(
        'privileged_startx_xpc_test',
        [config_h, 'privileged_startx_xpc_test.c'],
        include_directories: [top_inc, common_inc],
        link_with: [xqi_privileged_core, xqi_log],
        c_args: privileged_c_args,
    ),
    timeout: 180,
)

cpp_files_flags = [
    f'-D__libexecdir__=@launchd_libexecdir@',
    f'-DEXIT_TIMEOUT=@exit_timeout@',
    f'-DXINITDIR=@xinitdir@',
    f'-DSCRIPTDIR=@privstartxdir@',
    f'-DBINDIR=@bindir@',
    f'-DBUNDLE_ID_PREFIX=@bundleidprefix@',
]

foreach script : ['10-tmpdirs', '20-font_cache']
    custom_target(
        script,
        input: f'@script@.cpp',
        output: script,
        command: [
            cpp_rules, '@OUTPUT@', '@INPUT@', rawcpp, cpp_files_flags,
        ],
        install: true,
        install_dir: privstartxdir,
        install_mode: 'rwxr-xr-x',
        install_tag: 'runtime',
        build_by_default: true,
    )
endforeach

custom_target(
    'privileged_startx.plist',
    input: 'privileged_startx.plist.cpp',
    output: f'@bundleidprefix@.privileged_startx.plist',
    command: [
        cpp_rules, '@OUTPUT@', '@INPUT@', rawcpp, cpp_files_flags,
    ],
    install: true,
    install_dir: get_option('launchdaemons-dir'),
    install_mode: 'rw-r--r--',
    install_tag: 'runtime',
    build_by_default: true,
)

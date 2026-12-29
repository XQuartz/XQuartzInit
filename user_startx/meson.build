# SPDX-License-Identifier: MIT

frameworks = [
    dependency('appleframeworks', modules: ['Foundation', 'CoreFoundation', 'CoreServices', 'AppKit']),
]
lsx_objc_args = ['-fblocks', '-fobjc-arc']

lsx_core = static_library(
    'lsx_core',
    [config_h, 'lsx_core.m', 'lsx_util.m'],
    include_directories: [top_inc, common_inc, include_directories('../libXQuartzInit')],
    link_with: xqi_log,
    dependencies: dependency('appleframeworks', modules: ['Foundation']),
    objc_args: lsx_objc_args,
)

executable(
    'launchd_startx',
    [config_h, 'launchd_startx.m', 'lsx_launch.m'],
    include_directories: [top_inc, common_inc, include_directories('../libXQuartzInit')],
    link_with: lsx_core,
    dependencies: frameworks,
    objc_args: lsx_objc_args,
    install: true,
    install_dir: get_option('libexecdir'),
)

test(
    'lsx_core',
    executable(
        'lsx_core_test',
        [config_h, 'lsx_core_test.m', 'lsx_launch.m'],
        include_directories: [top_inc, include_directories('../libXQuartzInit')],
        link_with: [lsx_core, libXQuartzInit],
        dependencies: frameworks,
        objc_args: lsx_objc_args,
    ),
    timeout: 120,
)

cpp_files_flags = [
    f'-D__libexecdir__=@launchd_libexecdir@',
    f'-D__bindir__=@bindir@',
    f'-DBUNDLE_ID_PREFIX=@bundleidprefix@',
]

launchagentxserver = get_option('launchagents-xserver')
if launchagentxserver != ''
    cpp_files_flags += f'-DLAUNCHAGENT_XSERVER_PATH=@launchagentxserver@'
endif

custom_target(
    'startx.plist',
    input: 'startx.plist.cpp',
    output: f'@bundleidprefix@.startx.plist',
    command: [
        cpp_rules, '@OUTPUT@', '@INPUT@', rawcpp, cpp_files_flags,
    ],
    install: true,
    install_dir: get_option('launchagents-dir'),
    install_mode: 'rw-r--r--',
    install_tag: 'runtime',
    build_by_default: true,
)

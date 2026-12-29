# SPDX-License-Identifier: MIT

privstartxdir = xinitdir / 'privileged_startx.d'

# The MIG-generated sources for the privileged_startx Mach subsystem.
privileged_startx_mig = custom_target(
  'privileged_startx_mig',
  input: 'privileged_startx.defs',
  output: [
    'privileged_startxServer.h',
    'privileged_startxServer.c',
    'privileged_startx.h',
    'privileged_startxUser.c',
  ],
  command: [
    prog_mig,
    '-sheader', '@OUTPUT0@',
    '-server', '@OUTPUT1@',
    '-header', '@OUTPUT2@',
    '-user', '@OUTPUT3@',
    '@INPUT@',
  ],
)

# The script runner, shared by the daemon and its test.
xqi_privileged_core = static_library(
  'xqi_privileged_core',
  [config_h, 'runner.c'],
  include_directories: [top_inc, common_inc],
  link_with: xqi_log,
  c_args: ['-fblocks', f'-DBINDIR="@bindir@"'],
)

executable(
  'privileged_startx',
  [
    config_h,
    'server.c',
    'client.c',
    'privileged_startx.c',
    privileged_startx_mig[1],  # privileged_startxServer.c
    privileged_startx_mig[3],  # privileged_startxUser.c
  ],
  # privileged_startx_types.h, which the MIG-generated headers include, lives
  # in this directory; '..' matches the autotools -I$(srcdir)/..
  include_directories: [top_inc, common_inc, include_directories('.', '..')],
  link_with: [xqi_privileged_core, xqi_log],
  # The generated headers are inputs to the hand-written sources as well.
  sources: [privileged_startx_mig[0], privileged_startx_mig[2]],
  c_args: [
    f'-DXINITDIR="@xinitdir@"',
    f'-DSCRIPTDIR="@privstartxdir@"',
    f'-DBINDIR="@bindir@"',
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
    c_args: [f'-DBINDIR="@bindir@"'],
  ),
  timeout: 180,
)

cpp_files_flags = [
  f'-D__libexecdir__=@launchd_libexecdir@',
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

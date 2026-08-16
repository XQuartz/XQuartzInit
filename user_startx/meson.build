# SPDX-License-Identifier: MIT

executable(
  'launchd_startx',
  [config_h, 'launchd_startx.c'],
  include_directories: [top_inc, include_directories('..')],
  c_args: [
    f'-DXINITDIR="@xinitdir@"',
    f'-DBINDIR="@bindir@"',
  ],
  install: true,
  install_dir: get_option('libexecdir'),
)

cpp_files_flags = [
  f'-D__libexecdir__=@launchd_libexecdir@',
  f'-D__xinitrcdir__=@xinitdir@',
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
    cpp_rules, rawcpp, '@OUTPUT@', '@INPUT@', rawcpp_flags, cpp_files_flags,
  ],
  install: true,
  install_dir: get_option('launchagents-dir'),
  install_mode: 'rw-r--r--',
  install_tag: 'runtime',
  build_by_default: true,
)

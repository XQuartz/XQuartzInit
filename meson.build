# SPDX-License-Identifier: MIT

project(
    'XQuartzInit',
    'c',
    version: '1.0.0',
    license: 'MIT',
    meson_version: '>= 1.1.0',
    default_options: ['c_std=c11'],
)

if host_machine.system() != 'darwin'
    error('XQuartzInit is the launchd side of XQuartz and builds only on macOS.')
endif

cc = meson.get_compiler('c')

if cc.has_argument('-fno-strict-aliasing')
    add_project_arguments('-fno-strict-aliasing', language: ['c'])
endif

prefix = get_option('prefix')
bindir = prefix / get_option('bindir')

# Directory for xinitrc scripts and the privileged_startx.d subdirectory.
xinitdir = get_option('xinitdir')
if xinitdir == ''
    xinitdir = prefix / get_option('sysconfdir') / 'X11' / 'xinit'
else
    xinitdir = prefix / xinitdir
endif

bundleidprefix = get_option('bundle-id-prefix')

conf_header = configuration_data()
conf_header.set_quoted('BUNDLE_ID_PREFIX', bundleidprefix,
    description: 'Prefix to use for launchd identifiers')
config_h = configure_file(output: 'config.h', configuration: conf_header)
add_project_arguments('-DHAVE_CONFIG_H', language: ['c'])

# Include both the source and build directories so the generated config.h is found.
top_inc = include_directories('.')

prog_mig = find_program('mig')

# In meson, find_program('cpp') returns the C++ compiler, so specify /usr/bin/cpp directly. It needs neither -undef nor
# -traditional for the plists and scripts here.
rawcpp = '/usr/bin/cpp'
summary('raw preprocessor', rawcpp)

# Runs the raw preprocessor over a .cpp file and turns XCOMM into a comment.
cpp_rules = find_program('cpp-rules.sh')

# Paths baked into the launchd programs and plists. They must be fully resolved.
launchd_libexecdir = prefix / get_option('libexecdir')

subdir('privileged_startx')
subdir('user_startx')

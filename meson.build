# SPDX-License-Identifier: MIT

prog_mig = find_program('mig')

# Replacement for XORG_PROG_RAWCPP.  find_program('cpp') must not be used to
# locate the preprocessor: 'cpp' is Meson's name for the C++ compiler, so the
# [binaries] entry that $CXX or a machine file installs under that name wins over
# the PATH search and the lookup hands back e.g. clang++, which is useless here
# (https://github.com/mesonbuild/meson/issues/8434).  This subdirectory is only
# built on Darwin, where /usr/bin/cpp is always present and, unlike the raw
# preprocessors XORG_PROG_RAWCPP has to cope with elsewhere, needs neither -undef
# to keep it from substituting predefined macros such as 'unix' (which appears in
# the /tmp/.X11-unix paths that 10-tmpdirs creates) nor -traditional to keep it
# from collapsing the runs of whitespace that the plists are indented with.  So
# name it directly, as hw/xquartz/bundle/meson.build does in xserver.
rawcpp = '/usr/bin/cpp'
summary('raw preprocessor', rawcpp)

# Replacement for cpprules.in's implicit .cpp rule.
cpp_rules = find_program('cpp-rules.sh')

# Paths baked into the launchd programs and plists.  Unlike the '${exec_prefix}'
# style used for the startx script, these must be fully resolved.
launchd_libexecdir = prefix / get_option('libexecdir')
bundleidprefix = get_option('bundle-id-prefix')

subdir('privileged_startx')
subdir('user_startx')

# SPDX-License-Identifier: MIT

foundation_dep = dependency('appleframeworks', modules: ['Foundation'])

# Only XQuartzInit.h is public API; all other symbols are hidden. The launchd_startx tests link this library and use
# XQuartzInitPrivate.h.
libXQuartzInit = shared_library(
    'XQuartzInit',
    [config_h, 'XQuartzInit.m'],
    include_directories: [top_inc],
    dependencies: foundation_dep,
    objc_args: ['-fblocks', '-fobjc-arc', '-fvisibility=hidden'],
    version: meson.project_version(),
    install: true,
)

# Install the header in its own subdirectory. Give the module map a unique filename because includedir is shared with
# other packages; clients pass -fmodule-map-file=<includedir>/XQuartzInit.modulemap.
install_headers('XQuartzInit.h', subdir: 'XQuartzInit')
install_headers('XQuartzInit.modulemap')

# Clients find the library via pkg-config and include <XQuartzInit/XQuartzInit.h>. Swift clients pass the modulemap
# variable to the compiler with -fmodule-map-file.
import('pkgconfig').generate(
    libXQuartzInit,
    libraries: [foundation_dep],
    name: 'XQuartzInit',
    description: 'Check in with launchd_startx to receive the launchd DISPLAY socket',
    version: meson.project_version(),
    variables: ['modulemap=${includedir}/XQuartzInit.modulemap'],
)

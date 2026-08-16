# SPDX-License-Identifier: MIT

prog_mig = find_program('mig')
prog_sh = find_program('sh')

rawcpp = find_program('cpp', required: false)
if not rawcpp.found()
  # 'dirs' replaces the PATH search rather than extending it, so it is only
  # consulted as a fallback, matching AC_PATH_TOOL's $PATH:/bin:/usr/bin:... .
  rawcpp = find_program(
    'cpp',
    dirs: ['/bin', '/usr/bin', '/usr/lib', '/usr/libexec', '/usr/ccs/lib',
           '/usr/ccs/lbin', '/lib'],
  )
endif

# Replacement for XORG_PROG_RAWCPP.  The .cpp sources here are shell scripts and
# plists rather than C, so cpp has to be coaxed into behaving as a plain text
# preprocessor: -undef keeps it from substituting predefined macros such as
# 'unix' (which appears in the /tmp/.X11-unix paths that 10-tmpdirs creates),
# and -traditional keeps it from collapsing the runs of whitespace that the
# plists are indented with.  Under Cygwin 'unix' stays defined even with -undef,
# so -ansi is needed alongside it.
probe_cmd = 'echo \'@0@\' | \'@1@\' @2@ - 2>/dev/null | grep -c \'@3@\''

rawcpp_flags = []
foreach probe : [
  {
    'text': 'Does cpp redefine unix ?',
    'match': 'unix',
    'candidates': [[], ['-undef'], ['-undef', '-ansi']],
  },
  {
    'text': 'Does cpp preserve   "whitespace"?',
    'match': 'preserve   "',
    'candidates': [[], ['-traditional']],
  },
]
  usable = false
  foreach extra : probe['candidates']
    check = run_command(
      prog_sh,
      '-c',
      probe_cmd.format(
        probe['text'],
        rawcpp.full_path(),
        ' '.join(rawcpp_flags + extra),
        probe['match'],
      ),
      check: false,
    )
    if check.stdout().strip() == '1'
      rawcpp_flags += extra
      usable = true
      break
    endif
  endforeach
  if not usable
    error('@0@ is unusable as a raw preprocessor: it fails "@1@".'.format(
      rawcpp.full_path(), probe['text']))
  endif
endforeach
summary('raw preprocessor', ' '.join([rawcpp.full_path()] + rawcpp_flags))

# Replacement for cpprules.in's implicit .cpp rule.
cpp_rules = find_program('cpp-rules.sh')

# Paths baked into the launchd programs and plists.  Unlike the '${exec_prefix}'
# style used for the startx script, these must be fully resolved.
launchd_libexecdir = prefix / get_option('libexecdir')
bundleidprefix = get_option('bundle-id-prefix')

subdir('privileged_startx')
subdir('user_startx')

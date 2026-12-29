#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Meson replacement for cpprules.in's implicit .cpp rule.
#
# Usage: cpp-rules.sh <output> <input> <cpp> [cpp flags...]
#
# The raw preprocessor comes last because it may be more than one word (e.g.
# 'cc -E' where no standalone cpp exists).

set -e

if [ $# -lt 3 ] ; then
	echo "usage: $0 <output> <input> <cpp> [cpp flags...]" >&2
	exit 1
fi

OUTPUT="$1"
INPUT="$2"
shift 2

# Translate XCOMM into pound sign with sed, rather than passing -DXCOMM=XCOMM
# to cpp, because that trick does not work on all ANSI C preprocessors.
# Delete line numbers from the cpp output (-P is not portable, I guess).
# Allow XCOMM to be preceded by whitespace and provide a means of generating
# output lines with trailing backslashes.
# Allow XHASH to always be substituted, even in cases where XCOMM isn't.
TMP=$(mktemp)
trap 'rm -f "${TMP}"' EXIT INT TERM HUP
"$@" "${INPUT}" > "${TMP}"
sed \
	-e '/^\#  *[0-9][0-9]*  *.*$/d' \
	-e '/^\#line  *[0-9][0-9]*  *.*$/d' \
	-e '/^[ 	]*XCOMM$/s/XCOMM/\#/' \
	-e '/^[ 	]*XCOMM[^a-zA-Z0-9_]/s/XCOMM/\#/' \
	-e '/^[ 	]*XHASH/s/XHASH/\#/' \
	-e '/\@\@$/s/\@\@$/\\/' < "${TMP}" > "${OUTPUT}"

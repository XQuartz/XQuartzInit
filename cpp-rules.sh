#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Meson replacement for cpprules.in's implicit .cpp rule.
#
# Usage: cpp-rules.sh <rawcpp> <output> <input> [cpp flags...]

set -e

if [ $# -lt 3 ] ; then
	echo "usage: $0 <rawcpp> <output> <input> [cpp flags...]" >&2
	exit 1
fi

RAWCPP="$1"
OUTPUT="$2"
INPUT="$3"
shift 3

# Translate XCOMM into pound sign with sed, rather than passing -DXCOMM=XCOMM
# to cpp, because that trick does not work on all ANSI C preprocessors.
# Delete line numbers from the cpp output (-P is not portable, I guess).
# Allow XCOMM to be preceded by whitespace and provide a means of generating
# output lines with trailing backslashes.
# Allow XHASH to always be substituted, even in cases where XCOMM isn't.
"${RAWCPP}" "$@" "${INPUT}" | sed \
	-e '/^\#  *[0-9][0-9]*  *.*$/d' \
	-e '/^\#line  *[0-9][0-9]*  *.*$/d' \
	-e '/^[ 	]*XCOMM$/s/XCOMM/\#/' \
	-e '/^[ 	]*XCOMM[^a-zA-Z0-9_]/s/XCOMM/\#/' \
	-e '/^[ 	]*XHASH/s/XHASH/\#/' \
	-e '/\@\@$/s/\@\@$/\\/' > "${OUTPUT}"

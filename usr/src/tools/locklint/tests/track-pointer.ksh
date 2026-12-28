#!/bin/ksh
#
# This file and its contents are supplied under the terms of the
# Common Development and Distribution License ("CDDL"), version 1.0.
# You may only use this file in accordance with the terms of version
# 1.0 of the CDDL.
#
# A full copy of the text of the CDDL should have accompanied this
# source.  A copy of the CDDL is also available via the Internet at
# http://www.illumos.org/license/CDDL.
#

#
# Copyright 2026 Gordon W. Ross
#

#
# Each known registration must reach only its protected store.  With an
# unknown pointer or index both stores must remain reachable and diagnostic.
#

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
LOCKLINT=${LOCKLINT:-"$SCRIPT_DIR/../locklint"}
cd "$SCRIPT_DIR" || exit 1
failures=0

function check_root
{
	typeset root=$1 locked=$2 missing=$3
	typeset output=track-pointer-$root.out
	typeset member state diagnostic

	print "declare --root=true $root" |
	    "$LOCKLINT" --root-discovery=none --cf /dev/stdin \
	    --dump-protection-states track-pointer.c >"$output" 2>&1 || {
		print -u2 "$root: analysis failed (see $output)"
		return 1
	}

	state="states=1 lock=$locked .*unprotected=$missing "
	for member in off_data on_data; do
		diagnostic="'$member'.*\[unprotected-access\]\$"
		if ! grep -q "store member='$member'.*$state" "$output" ||
		    (( $(grep -c "$diagnostic" "$output") != missing )); then
			print -u2 "$root: unexpected $member state (see $output)"
			return 1
		fi
	done
	if (( $(grep -c 'warning:' "$output") != 2 * missing )); then
		print -u2 "$root: unexpected warnings (see $output)"
		return 1
	fi
	return 0
}

check_root known_pointers 1 0 || (( failures++ ))
check_root unknown_pointer 0 1 || (( failures++ ))
check_root known_elements 1 0 || (( failures++ ))
check_root braced_elements 1 0 || (( failures++ ))
check_root unknown_index 0 1 || (( failures++ ))
check_root known_conditions 1 0 || (( failures++ ))
check_root unknown_condition 0 1 || (( failures++ ))
exit "$failures"

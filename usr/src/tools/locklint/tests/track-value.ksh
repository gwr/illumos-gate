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
# Check each root separately so diagnostics at the shared stores cannot
# hide a missing branch in another case.
#

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
LOCKLINT=${LOCKLINT:-"$SCRIPT_DIR/../locklint"}
cd "$SCRIPT_DIR" || exit 1
failures=0

function check_root
{
	typeset root=$1 off=$2 on=$3 unprotected=$4
	typeset output=track-value-$root.out
	typeset off_count on_count off_missing on_missing warnings

	print "declare --root=true $root" |
	    "$LOCKLINT" --root-discovery=none --cf /dev/stdin \
	    --dump-protection-states track-value.c >"$output" 2>&1 || {
		print -u2 "$root: analysis failed (see $output)"
		exit 1
	}

	off_count=$(grep -c "store member='off_data'" "$output")
	on_count=$(grep -c "store member='on_data'" "$output")
	off_missing=$(grep -c "'off_data'.*\[unprotected-access\]\$" "$output")
	on_missing=$(grep -c "'on_data'.*\[unprotected-access\]\$" "$output")
	warnings=$(grep -c 'warning:' "$output")
	if (( off_count != off || on_count != on ||
	    off_missing != off * unprotected ||
	    on_missing != on * unprotected ||
	    warnings != (off + on) * unprotected )); then
		print -u2 "$root: off=$off_count on=$on_count" \
		    "missing=$off_missing,$on_missing (see $output)"
		(( failures++ ))
	fi
}

# Root, reachable off and on stores, warnings per store.
check_root known_zero       1 0 0
check_root known_nonzero    0 1 0
check_root unknown_value    1 1 1
check_root different_object 1 1 1
check_root conditional_init 1 1 1
check_root forward_known    0 1 0
check_root forward_other    1 1 1
check_root forward_async    1 0 1
check_root static_zero      1 0 0
check_root static_nonzero   0 1 0
check_root static_pair      1 1 0
check_root static_omitted   1 1 1
check_root bit_set          0 1 1
check_root bit_clear        1 0 1
check_root bit_unknown      1 1 1
check_root mode_match       0 1 1
check_root mode_mismatch    1 0 1
check_root mode_unknown     1 1 1
check_root copy_match       0 1 1
check_root copy_mismatch    1 0 1
check_root copy_unknown     1 1 1

exit "$failures"

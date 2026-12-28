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
# Analyze each root separately.  A known bit selects one protected store.
# An unknown endpoint or bit must expose both unprotected stores.
#

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
LOCKLINT=${LOCKLINT:-"$SCRIPT_DIR/../locklint"}
cd "$SCRIPT_DIR" || exit 1
failures=0

function check_root
{
	typeset root=$1 input=$2 output=$3 missing=$4
	typeset report=known-flags-$root.out
	typeset inputs outputs input_missing output_missing warnings

	print "declare --root=true $root" |
	    "$LOCKLINT" --root-discovery=none --cf /dev/stdin \
	    --dump-protection-states known-flags.c >"$report" 2>&1 || {
		print -u2 "$root: analysis failed (see $report)"
		return 1
	}

	inputs=$(grep -c "store member='input_data'" "$report")
	outputs=$(grep -c "store member='output_data'" "$report")
	input_missing=$(grep -c "'input_data'.*\[unprotected-access\]\$" "$report")
	output_missing=$(grep -c "'output_data'.*\[unprotected-access\]\$" "$report")
	warnings=$(grep -c 'warning:' "$report")
	if (( inputs != input || outputs != output ||
	    input_missing != missing || output_missing != missing ||
	    warnings != 2 * missing )); then
		print -u2 "$root: input=$inputs output=$outputs" \
		    "warnings=$warnings (see $report)"
		return 1
	fi
	return 0
}

# Root, reachable input and output stores, warnings per store.
check_root known_set        1 0 0 || (( failures++ ))
check_root known_clear      0 1 0 || (( failures++ ))
check_root unknown_endpoint 1 1 1 || (( failures++ ))
check_root unspecified_bit  1 1 1 || (( failures++ ))
exit "$failures"

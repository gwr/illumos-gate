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
# Require one warning at each marked store and no other warnings.
#

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
LOCKLINT=${LOCKLINT:-"$SCRIPT_DIR/../locklint"}
cd "$SCRIPT_DIR" || exit 1
report=invariant-store.out

print "declare --root=true check_stores" |
    "$LOCKLINT" --root-discovery=none --cf /dev/stdin invariant-store.c \
    >"$report" 2>&1 || {
	print -u2 "invariant-store: analysis failed (see $report)"
	exit 1
}

awk -F: '
    NR == FNR {
        if (/\/\* invariant-store \*\//)
            expected[FNR] = 1
        next
    }
    /warning:/ {
        if ($2 == " invariant-store.c" && $3 in expected &&
            /\[invariant-store\]$/) {
            delete expected[$3]
        } else {
            print "unexpected warning: " $0
            failed = 1
        }
    }
    END {
        for (line in expected) {
            print "invariant-store.c:" line ": missing invariant-store warning"
            failed = 1
        }
        exit failed
    }
' invariant-store.c "$report" >&2

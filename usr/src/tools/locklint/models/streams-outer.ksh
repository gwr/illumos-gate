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
# Check outer protection on each callback and retain the driver mutex
# diagnostic across qprocsoff() during exclusive close.
#

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
SRC=${SRC:-$(CDPATH= cd "$SCRIPT_DIR/../../.." && pwd)}
MODULE_DIR="$SRC/uts/intel/pseudo"
LOCKLINT="$SRC/tools/locklint/locklint"
MODEL="$SCRIPT_DIR/streams-dki-model.c"
INPUT="$SCRIPT_DIR/streams-outer.c"

run_case()
{
	name=$1
	install=$2
	held=$3
	oc_write=$4
	missing=$5
	waits=$6
	output="$SCRIPT_DIR/streams-outer-$name.raw"
	(
		cd "$MODULE_DIR" || exit 1
		"$LOCKLINT" --compat=osll --root-discovery=none \
		    --dump-protection-states \
		    --cf "$SCRIPT_DIR/streams-install-$install.cf" \
		    --cf "$SCRIPT_DIR/streams-module-lifecycle.cf" \
		    -D__sun -m64 -Ui386 -U__i386 -O2 \
		    -D_ASM_INLINES -std=gnu99 \
		    -D_KERNEL -D_SYSCALL32 -D_SYSCALL32_IMPL \
		    -D_ELF64 -D_DDI_STRICT -Dsun -D__sun -D__SVR4 -DDEBUG \
		    -DMODEL_MODULE_ENTRY -DMODEL_MODULE_LIFECYCLE \
		    "-D$name" -I../../intel -nostdinc -I../../common \
		    "$MODEL" "$INPUT"
	) >"$output" 2>&1 || {
		print -u2 "$name: analysis failed (see $output)"
		return 1
	}

	for op in open close read_put write_put read_service write_service; do
		case $op in
		open|close)	write_held=$oc_write ;;
		*)		write_held=0 ;;
		esac
		func=streams_lifecycle_$op
		site="member='outer_data' function=$func states=1"
		if ! grep -q "load $site lock=$held " "$output" ||
		    ! grep -q "store $site lock=$write_held " "$output"; then
			print -u2 "$name: wrong $op protection (see $output)"
			return 1
		fi
	done
	warnings=$(grep -c 'warning:' "$output")
	unprotected=$(grep -c '\[unprotected-access\]$' "$output")
	driver_waits=$(grep -c "'driver_lock' \[lock-held-during-wait\]\$" \
	    "$output")
	if (( warnings != missing + waits || unprotected != missing ||
	    driver_waits != waits )); then
		print -u2 "$name: unexpected diagnostics (see $output)"
		return 1
	fi
	rm -f "$output"
}

# Case, installation, outer held, open/close writer, missing locks, waits.
run_case TEST1 module 0 0 12 0 || exit $?
run_case TEST2 module 1 0 6 0 || exit $?
run_case TEST3 module 1 1 4 0 || exit $?
run_case TEST4 driver 1 0 6 0 || exit $?
run_case TEST5 driver 1 1 4 1 || exit $?
print "New locklint STREAMS outer perimeter entry works."

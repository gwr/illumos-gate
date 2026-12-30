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
# Only the cancelled queue's pair is exempt.  Check the other locks by
# name and confirm that both callbacks still run under the pair lock.
#

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
SRC=${SRC:-$(CDPATH= cd "$SCRIPT_DIR/../../.." && pwd)}
MODULE_DIR="$SRC/uts/intel/pseudo"
LOCKLINT="$SRC/tools/locklint/locklint"
MODEL="$SCRIPT_DIR/streams-dki-model.c"
INPUT="$SCRIPT_DIR/streams-qpair-cancel.c"
COMMANDS="$SCRIPT_DIR/streams-qpair-cancel.cf"

run_case()
{
	name=$1
	shift
	output="$SCRIPT_DIR/streams-qpair-cancel-$name.raw"

	(
		cd "$MODULE_DIR" || exit 1
		"$LOCKLINT" --compat=osll --root-discovery=none \
		    --dump-protection-states --cf "$COMMANDS" \
		    -D__sun -m64 -Ui386 -U__i386 -O2 \
		    -D_ASM_INLINES -std=gnu99 \
		    -D_KERNEL -D_SYSCALL32 -D_SYSCALL32_IMPL \
		    -D_ELF64 -D_DDI_STRICT -Dsun -D__sun -D__SVR4 -DDEBUG \
		    '-DMODEL_FLAGS=(D_MP|D_MTQPAIR|D_MTPUTSHARED)' "$@" \
		    -I../../intel -nostdinc -I../../common \
		    "$MODEL" "$INPUT"
	) >"$output" 2>&1 || {
		print -u2 "$name cancellation analysis failed (see $output)"
		return 1
	}

	for request in timer buffer; do
		site="store member='$request' function=${request}_callback"
		if ! grep -q "$site states=1 lock=1 " "$output"; then
			print -u2 "$name: wrong $request protection (see $output)"
			return 1
		fi
	done
	expected=0
	if [[ $name == other ]]; then
		expected=2
		for lock in other.perimeter pair.driver_lock; do
			if ! grep -Fq "lock '$lock' [lock-held-during-wait]" \
			    "$output"; then
				print -u2 "Missing $lock warning (see $output)"
				return 1
			fi
		done
	fi
	warnings=$(grep -c 'warning:' "$output")
	if (( warnings != expected )); then
		print -u2 "$name: $warnings warnings, expected $expected" \
		    "(see $output)"
		return 1
	fi
	rm -f "$output"
}

run_case pair || exit $?
run_case other -DCANCEL_HOLD_OTHER_LOCKS || exit $?

print "New locklint STREAMS cancellation exempts only the selected queue pair."

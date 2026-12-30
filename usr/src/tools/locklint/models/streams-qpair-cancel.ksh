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
# Check the pair and outer exemptions separately and together.  Both
# callbacks must retain protection, and unrelated locks must still warn.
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
		    "$@" -I../../intel -nostdinc -I../../common \
		    "$MODEL" "$INPUT"
	) >"$output" 2>&1 || {
		print -u2 "$name cancellation analysis failed (see $output)"
		return 1
	}

	access=store
	if [[ $name == outer-* ]]; then
		access=load
	fi
	for request in timer buffer; do
		site="$access member='$request' function=${request}_callback"
		if ! grep -q "$site states=1 lock=1 " "$output"; then
			print -u2 "$name: wrong $request protection (see $output)"
			return 1
		fi
	done
	expected=0
	if [[ $name == *-other ]]; then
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

pair='D_MP|D_MTQPAIR|D_MTPUTSHARED'
for mode in pair outer-reader outer-writer both-reader both-writer; do
	case $mode in
	pair)		flags=$pair ;;
	outer-reader)	flags='D_MP|D_MTOUTPERIM' ;;
	outer-writer)	flags='D_MP|D_MTOUTPERIM|D_MTOCEXCL' ;;
	both-reader)	flags="$pair|D_MTOUTPERIM" ;;
	both-writer)	flags="$pair|D_MTOUTPERIM|D_MTOCEXCL" ;;
	esac
	run_case "$mode" "-DMODEL_FLAGS=($flags)" || exit $?
	run_case "$mode-other" "-DMODEL_FLAGS=($flags)" \
	    -DCANCEL_HOLD_OTHER_LOCKS || exit $?
done

print "New locklint STREAMS cancellation scopes pair and outer exemptions."

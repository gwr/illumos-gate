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
# Check the queue and outer locks separately.  A reader protects the load
# in a read-modify-write operation.  Only a writer protects the store.
#

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
SRC=${SRC:-$(CDPATH= cd "$SCRIPT_DIR/../../.." && pwd)}
MODULE_DIR="$SRC/uts/intel/pseudo"
LOCKLINT="$SRC/tools/locklint/locklint"
MODEL="$SCRIPT_DIR/streams-dki-model.c"
INPUT="$SCRIPT_DIR/streams-perq-outer.c"

run_case()
{
	name=$1
	install=$2
	queue_write=$3
	outer_write=$4
	expected=$5
	output="$SCRIPT_DIR/streams-perq-outer-$name.raw"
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
		open|close)	inner=$queue_write; outer=$outer_write ;;
		*_put)		inner=$queue_write; outer=0 ;;
		*_service)	inner=1; outer=0 ;;
		esac
		site="function=streams_lifecycle_$op states=1"
		for member in queue_data outer_data; do
			case $member in
			queue_data)	writer=$inner ;;
			outer_data)	writer=$outer ;;
			esac
			access="member='$member' $site"
			if ! grep -q "load $access lock=1 " "$output" ||
			    ! grep -q "store $access lock=$writer " "$output"
			then
				print -u2 "$name: wrong $op $member mode" \
				    "(see $output)"
				return 1
			fi
		done
		case $op in
		*_service)
			access="member='wrong_side' $site"
			if ! grep -q "store $access lock=0 " "$output"; then
				print -u2 "$name: wrong $op peer (see $output)"
				return 1
			fi
			;;
		esac
	done
	warnings=$(grep -c 'warning:' "$output")
	missing=$(grep -c '\[unprotected-access\]$' "$output")
	if (( warnings != expected || missing != expected )); then
		print -u2 "$name: unexpected diagnostics (see $output)"
		return 1
	fi
	rm -f "$output"
}

# Case, installation, queue writer for put and open/close, outer writer
# for open/close, unprotected stores including both opposite queues.
run_case TEST1 module 1 0 8 || exit $?
run_case TEST2 driver 0 1 10 || exit $?
print "New locklint STREAMS queue and outer perimeters work together."

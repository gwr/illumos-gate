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
# Check both queue identities, shared entry and the close wait through
# mod_install().  Each service routine must miss the other queue's lock.
#

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
SRC=${SRC:-$(CDPATH= cd "$SCRIPT_DIR/../../.." && pwd)}
MODULE_DIR="$SRC/uts/intel/pseudo"
LOCKLINT="$SRC/tools/locklint/locklint"
MODEL="$SCRIPT_DIR/streams-dki-model.c"
INPUT="$SCRIPT_DIR/streams-perq.c"

run_case()
{
	name=$1
	install=$2
	held=$3
	missing=$4
	waits=$5
	shared=${6:-}
	output="$SCRIPT_DIR/streams-perq-$name.raw"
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
		case " $shared " in
		*" ${op##*_} "*)	write_held=0 ;;
		*)		write_held=$held ;;
		esac
		func=streams_lifecycle_$op
		site="member='data' function=$func states=1"
		if ! grep -q "load $site lock=$held " "$output" ||
		    ! grep -q "store $site lock=$write_held " "$output"; then
			print -u2 "$name: wrong $op protection (see $output)"
			return 1
		fi
		case $op in
		*_service)
			site="member='wrong_side' function=$func states=1"
			if ! grep -q "store $site lock=0 " "$output"; then
				print -u2 "$name: wrong $op peer (see $output)"
				return 1
			fi
			;;
		esac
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

# Case, installation, perimeter held, unprotected accesses (including
# the two opposite-side stores), driver wait warnings and shared entry.
run_case TEST1 module 0 14 0 || exit $?
run_case TEST2 module 1 2 0 || exit $?
run_case TEST3 module 1 4 0 put || exit $?
run_case TEST4 module 1 6 0 "put open close" || exit $?
run_case TEST5 driver 1 2 1 || exit $?
run_case TEST6 driver 1 6 0 "put open close" || exit $?
print "New locklint D_MTPERQ protects only the selected queue."

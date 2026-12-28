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
# Each callback must clear one read request and two write requests.
# D_MTPERQ distinguishes the registration queue from its partner.
# D_MTQPAIR checks the perimeter used by timod.
#

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
SRC=${SRC:-$(CDPATH= cd "$SCRIPT_DIR/../../.." && pwd)}
MODULE_DIR="$SRC/uts/intel/pseudo"
LOCKLINT="$SRC/tools/locklint/locklint"
MODEL="$SCRIPT_DIR/streams-dki-model.c"
INPUT="$SCRIPT_DIR/streams-recover.c"
COMMANDS="$SCRIPT_DIR/streams-recover.cf"

run_case()
{
	inner=$1
	output="$SCRIPT_DIR/streams-recover-$inner.raw"

	(
		cd "$MODULE_DIR" || exit 1
		"$LOCKLINT" --compat=osll --root-discovery=none \
		    --dump-protection-states --cf "$COMMANDS" \
		    -D__sun -m64 -Ui386 -U__i386 -O2 \
		    -D_ASM_INLINES -std=gnu99 \
		    -D_KERNEL -D_SYSCALL32 -D_SYSCALL32_IMPL \
		    -D_ELF64 -D_DDI_STRICT -Dsun -D__sun -D__SVR4 -DDEBUG \
		    "-DMODEL_FLAGS=(D_MP|$inner)" \
		    -I../../intel -nostdinc -I../../common \
		    "$MODEL" "$INPUT"
	) >"$output" 2>&1 || {
		print -u2 "$inner recovery analysis failed (see $output)"
		return 1
	}

	for request in buffer timer; do
		callback="function=recover_$request"
		read_site="store member='read_$request' $callback"
		write_site="store member='write_$request' $callback"
		if ! grep -q "$read_site states=1 lock=1 " "$output" ||
		    ! grep -q "$write_site states=2 lock=2 " "$output"; then
			print -u2 "$inner: wrong $request protection" \
			    "(see $output)"
			return 1
		fi
	done
	if ! grep -q 'function=wrong_pair states=1 .*unprotected=1 ' \
	    "$output" ||
	    (( $(grep -c 'warning:' "$output") != 1 ||
	    $(grep -c '\[unprotected-access\]$' "$output") != 1 )); then
		print -u2 "$inner: wrong cross-pair diagnostics (see $output)"
		return 1
	fi
	rm -f "$output"
}

run_case D_MTPERQ || exit $?
run_case D_MTQPAIR || exit $?

print "New locklint STREAMS recovery preserves both queue arguments."

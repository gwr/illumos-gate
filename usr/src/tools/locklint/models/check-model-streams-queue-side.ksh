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
# Check each put callback separately.  The wrong-side store must be
# unprotected for both callers and produce one diagnostic at that site.
#

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
SRC=${SRC:-$(CDPATH= cd "$SCRIPT_DIR/../../.." && pwd)}
MODULE_DIR="$SRC/uts/intel/pseudo"
LOCKLINT="$SRC/tools/locklint/locklint"
MODEL="$SCRIPT_DIR/streams-dki-model.c"
INPUT="$SCRIPT_DIR/check-model-streams-queue-side.c"
COMMANDS="$SCRIPT_DIR/streams-queue-side.cf"
OUTPUT="$SCRIPT_DIR/streams-queue-side.raw"

(
	cd "$MODULE_DIR" || exit 1
	"$LOCKLINT" --compat=osll --root-discovery=none \
	    --dump-protection-states --cf "$COMMANDS" \
	    -D__sun -m64 -Ui386 -U__i386 -O2 \
	    -D_ASM_INLINES -std=gnu99 \
	    -D_KERNEL -D_SYSCALL32 -D_SYSCALL32_IMPL \
	    -D_ELF64 -D_DDI_STRICT -Dsun -D__sun -D__SVR4 -DDEBUG \
	    -DMODEL_MODULE_ENTRY -I../../intel -nostdinc -I../../common \
	    "$MODEL" "$INPUT"
) >"$OUTPUT" 2>&1 || {
	print -u2 "STREAMS queue side analysis failed (see $OUTPUT)"
	exit 1
}

store="store member='q_count' function="
failures=0
for callback in queue_read_put queue_write_put; do
	protected=$(grep -c "$store$callback states=1 lock=1 " "$OUTPUT")
	if (( protected != 3 )); then
		print -u2 "$callback: $protected of 3 stores protected"
		(( failures++ ))
	fi
done

if ! grep -q "${store}wrong_side states=2 .*unprotected=2 " "$OUTPUT" ||
    (( failures != 0 || $(grep -c 'warning:' "$OUTPUT") != 1 ||
    $(grep -c '\[unprotected-access\]$' "$OUTPUT") != 1 )); then
	print -u2 "Unexpected STREAMS queue side diagnostics (see $OUTPUT)"
	exit 1
fi

rm -f "$OUTPUT"
print "New locklint STREAMS queue side and queue helpers work."

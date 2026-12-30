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
# Run the same mod_install() call with each installation target.
# Exactly one installer must reach a protected store through its argument.
# Asynchronous attachment must retain the selected table and flags
# without inheriting the installer's lock.
#

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
SRC=${SRC:-$(CDPATH= cd "$SCRIPT_DIR/../../.." && pwd)}
MODULE_DIR="$SRC/uts/intel/pseudo"
LOCKLINT="$SRC/tools/locklint/locklint"
MODEL="$SCRIPT_DIR/streams-dki-model.c"
INPUT="$SCRIPT_DIR/streams-install.c"

failures=0
for kind in module driver fmodsw cb_ops; do
	target=$kind
	input=$INPUT
	probe=locklint_install_$kind
	if [[ $kind == fmodsw ]]; then
		target=module
		input="$SCRIPT_DIR/streams-install-module.c"
		probe=use_streamtab
	elif [[ $kind == cb_ops ]]; then
		target=driver
		input="$SCRIPT_DIR/streams-install-driver.c"
		probe=use_streamtab
	fi
	commands="$SCRIPT_DIR/streams-install-$target.cf"
	output="$SCRIPT_DIR/streams-install-$kind.raw"
	(
		cd "$MODULE_DIR" || exit 1
		"$LOCKLINT" --compat=osll --root-discovery=none \
		    --dump-protection-states --cf "$commands" \
		    -D__sun -m64 -Ui386 -U__i386 -O2 \
		    -D_ASM_INLINES -std=gnu99 \
		    -D_KERNEL -D_SYSCALL32 -D_SYSCALL32_IMPL \
		    -D_ELF64 -D_DDI_STRICT -Dsun -D__sun -D__SVR4 -DDEBUG \
		    -I../../intel -nostdinc -I../../common \
		    "$MODEL" "$input"
	) >"$output" 2>&1 || {
		print -u2 "$kind installation analysis failed (see $output)"
		(( failures++ ))
		continue
	}

	store="store member='installed' function="
	if ! grep -q "$store$probe states=1 lock=1 " "$output" ||
	    (( $(grep -c "$store" "$output") != 1 )) ||
	    grep -q 'warning:' "$output"; then
		print -u2 "Unexpected $kind installation (see $output)"
		(( failures++ ))
		continue
	fi
	rm -f "$output"
done

(( failures == 0 )) || exit 1
print "New locklint STREAMS mod_install preserves linkage, flags and stream table."

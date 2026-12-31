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
# Run focused integration tests for the supplied locklint models.
#

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)

set -e
"$SCRIPT_DIR/check-kmod-ddi-blocking.ksh"
"$SCRIPT_DIR/check-kmod-ddi-callbacks.ksh"
"$SCRIPT_DIR/check-kmod-ddi-forwarding.ksh"
"$SCRIPT_DIR/check-kmod-streams-dispatch.ksh"
"$SCRIPT_DIR/check-model-streams-putnext.ksh"
"$SCRIPT_DIR/check-model-streams-perimeter.ksh"
"$SCRIPT_DIR/check-model-streams-perq.ksh"
"$SCRIPT_DIR/check-model-streams-qpair-put-outer.ksh"
"$SCRIPT_DIR/check-model-streams-perq-service.ksh"
"$SCRIPT_DIR/check-model-streams-qpair-service-outer.ksh"
"$SCRIPT_DIR/check-model-streams-perq-openclose.ksh"
"$SCRIPT_DIR/check-model-streams-qpair-openclose-outer.ksh"
"$SCRIPT_DIR/streams-install.ksh"
"$SCRIPT_DIR/check-model-streams-module-entry.ksh"
"$SCRIPT_DIR/check-model-streams-queue-side.ksh"
"$SCRIPT_DIR/check-model-streams-module-lifecycle.ksh"
"$SCRIPT_DIR/streams-qpair.ksh"
"$SCRIPT_DIR/streams-perq.ksh"
"$SCRIPT_DIR/streams-permod.ksh"
"$SCRIPT_DIR/streams-outer.ksh"
"$SCRIPT_DIR/streams-qpair-outer.ksh"
"$SCRIPT_DIR/streams-perq-outer.ksh"
"$SCRIPT_DIR/check-model-streams-service.ksh"
"$SCRIPT_DIR/check-model-streams-openclose.ksh"
"$SCRIPT_DIR/check-model-streams-qwriter.ksh"
"$SCRIPT_DIR/check-model-streams-perq-qwriter.ksh"
"$SCRIPT_DIR/check-model-streams-qpair-qwriter.ksh"
"$SCRIPT_DIR/check-model-streams-qwriter-nested.ksh"
"$SCRIPT_DIR/check-model-streams-qwriter-outer.ksh"
"$SCRIPT_DIR/check-model-streams-qcallback.ksh"
"$SCRIPT_DIR/streams-recover.ksh"
"$SCRIPT_DIR/check-model-streams-quntimeout.ksh"
"$SCRIPT_DIR/check-model-streams-qunbufcall.ksh"
"$SCRIPT_DIR/streams-qpair-cancel.ksh"
"$SCRIPT_DIR/check-kmod-sppp-qwriter.ksh"
"$SCRIPT_DIR/check-model-streams-qproc.ksh"
"$SCRIPT_DIR/check-model-streams-qproc-close.ksh"

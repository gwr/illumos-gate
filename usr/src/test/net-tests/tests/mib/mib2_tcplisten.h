/*
 * CDDL HEADER START
 *
 * The contents of this file are subject to the terms of the
 * Common Development and Distribution License (the "License").
 * You may not use this file except in compliance with the License.
 *
 * You can obtain a copy of the license at usr/src/OPENSOLARIS.LICENSE
 * or http://www.opensolaris.org/os/licensing.
 * See the License for the specific language governing permissions
 * and limitations under the License.
 *
 * When distributing Covered Code, include this CDDL HEADER in each
 * file and include the License file at usr/src/OPENSOLARIS.LICENSE.
 * If applicable, add the following below this CDDL HEADER, with the
 * fields enclosed by brackets "[]" replaced with your own identifying
 * information: Portions Copyright [yyyy] [name of copyright owner]
 *
 * CDDL HEADER END
 */
/*
 * Copyright 2026 RackTop Systems Inc.
 */

#ifndef _MIB2_TCPLISTEN_H
#define	_MIB2_TCPLISTEN_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * With wait set, *serialp is the serial to wait on.  On success it is
 * replaced with the current serial.  The input value is ignored without
 * wait.  Returns zero on success or an errno value on failure.
 *
 * The descriptor form requires an open /dev/arp descriptor and does not
 * close it.  Calls using that descriptor must be serialized with any other
 * STREAMS requests.  The convenience form opens and closes /dev/arp for the
 * call.
 */
extern int mib2_tcplisten_get_serial_fd(int, uint32_t *, boolean_t);
extern int mib2_tcplisten_get_serial(uint32_t *, boolean_t);

#ifdef __cplusplus
}
#endif

#endif /* _MIB2_TCPLISTEN_H */

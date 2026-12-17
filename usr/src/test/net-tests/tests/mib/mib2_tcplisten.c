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

#include <sys/types.h>
#include <sys/stropts.h>

#include <errno.h>
#include <fcntl.h>
#include <inet/mib2.h>
#include <stropts.h>
#include <unistd.h>

#include "mib2_tcplisten.h"

int
mib2_tcplisten_get_serial_fd(int fd, uint32_t *serialp, boolean_t wait)
{
	mib2_tcplisten_get_serial_t mtgs;
	struct strbuf ctl;
	int flags = 0;
	int ret;

	if (serialp == NULL)
		return (EINVAL);
	mtgs.mtgs_primitive = MIB2_TCPLISTEN_GET_SERIAL_REQ;
	mtgs.mtgs_serial = wait ? *serialp : 0;
	mtgs.mtgs_wait = wait;
	ctl.buf = (char *)&mtgs;
	ctl.len = sizeof (mtgs);
	ctl.maxlen = sizeof (mtgs);
	if (putmsg(fd, &ctl, NULL, 0) == -1)
		return (errno);

	ctl.len = 0;
	do {
		ret = getmsg(fd, &ctl, NULL, &flags);
	} while (ret == -1 && errno == EINTR);
	if (ret == -1)
		return (errno);
	if (ret != 0 || ctl.len != sizeof (mtgs) ||
	    mtgs.mtgs_primitive != MIB2_TCPLISTEN_GET_SERIAL_ACK)
		return (EPROTO);

	*serialp = mtgs.mtgs_serial;
	return (0);
}

int
mib2_tcplisten_get_serial(uint32_t *serialp, boolean_t wait)
{
	int error;
	int fd;

	if (serialp == NULL)
		return (EINVAL);
	if ((fd = open("/dev/arp", O_RDWR)) == -1)
		return (errno);
	error = mib2_tcplisten_get_serial_fd(fd, serialp, wait);
	if (close(fd) == -1 && error == 0)
		error = errno;
	return (error);
}

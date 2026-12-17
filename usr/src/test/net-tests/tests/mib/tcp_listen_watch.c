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
#include <sys/socket.h>
#include <sys/stropts.h>
#include <sys/tihdr.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inet/mib2.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stropts.h>
#include <unistd.h>

#include "mib2_tcplisten.h"

#define	WAIT_MSEC	10000

typedef struct serial_wait {
	pid_t	sw_pid;
	int	sw_fd;
} serial_wait_t;

typedef struct serial_result {
	uint32_t sr_serial;
	int	sr_error;
} serial_result_t;

static int
getmsg_intr(int fd, struct strbuf *ctl, struct strbuf *data, int *flags)
{
	int ret;

	do {
		ret = getmsg(fd, ctl, data, flags);
	} while (ret == -1 && errno == EINTR);
	return (ret);
}

static serial_wait_t
serial_wait_start(uint32_t serial, int inherited_fd)
{
	serial_wait_t wait;
	int fds[2];
	pid_t pid;

	if (pipe(fds) == -1)
		err(EXIT_FAILURE, "pipe");
	if ((pid = fork()) == -1)
		err(EXIT_FAILURE, "fork");
	if (pid == 0) {
		serial_result_t result = { .sr_serial = serial };
		ssize_t ret;
		int fd = -1;

		(void) close(fds[0]);
		if (inherited_fd != -1)
			(void) close(inherited_fd);
		if ((fd = open("/dev/arp", O_RDWR)) == -1) {
			result.sr_error = errno;
		} else {
			result.sr_error = mib2_tcplisten_get_serial_fd(fd,
			    &result.sr_serial, B_TRUE);
		}
		if (fd != -1)
			(void) close(fd);
		do {
			ret = write(fds[1], &result, sizeof (result));
		} while (ret == -1 && errno == EINTR);
		_exit(ret == (ssize_t)sizeof (result) ?
		    EXIT_SUCCESS : EXIT_FAILURE);
	}

	(void) close(fds[1]);
	wait.sw_pid = pid;
	wait.sw_fd = fds[0];
	return (wait);
}

static uint32_t
serial_wait_finish(serial_wait_t *wait)
{
	serial_result_t result;
	struct pollfd pfd = { .fd = wait->sw_fd, .events = POLLIN };
	ssize_t nread;
	int status;
	int ret;

	do {
		ret = poll(&pfd, 1, WAIT_MSEC);
	} while (ret == -1 && errno == EINTR);
	if (ret != 1) {
		(void) kill(wait->sw_pid, SIGKILL);
		(void) waitpid(wait->sw_pid, NULL, 0);
		if (ret == 0)
			errx(EXIT_FAILURE,
			    "timed out waiting for serial change");
		err(EXIT_FAILURE, "poll");
	}
	do {
		nread = read(wait->sw_fd, &result, sizeof (result));
	} while (nread == -1 && errno == EINTR);
	if (nread != (ssize_t)sizeof (result))
		errx(EXIT_FAILURE, "short serial result");
	(void) close(wait->sw_fd);
	if (waitpid(wait->sw_pid, &status, 0) != wait->sw_pid)
		err(EXIT_FAILURE, "waitpid");
	if (!WIFEXITED(status) || WEXITSTATUS(status) != EXIT_SUCCESS)
		errx(EXIT_FAILURE, "serial waiter failed");
	if (result.sr_error != 0) {
		errno = result.sr_error;
		err(EXIT_FAILURE, "mib2_tcplisten_get_serial_fd");
	}
	return (result.sr_serial);
}

static int
listener_create(in_addr_t *addrp, in_port_t *portp)
{
	struct sockaddr_in sin;
	socklen_t len = sizeof (sin);
	int fd;

	if ((fd = socket(AF_INET, SOCK_STREAM, 0)) == -1)
		err(EXIT_FAILURE, "socket");
	memset(&sin, 0, sizeof (sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(fd, (struct sockaddr *)&sin, sizeof (sin)) == -1)
		err(EXIT_FAILURE, "bind");
	if (getsockname(fd, (struct sockaddr *)&sin, &len) == -1)
		err(EXIT_FAILURE, "getsockname");
	if (listen(fd, 1) == -1)
		err(EXIT_FAILURE, "listen");
	*addrp = sin.sin_addr.s_addr;
	*portp = ntohs(sin.sin_port);
	return (fd);
}

static bool
mib_has_listener(in_addr_t addr, in_port_t port)
{
	uintptr_t buf[512 / sizeof (uintptr_t)];
	struct T_optmgmt_req *tor = (struct T_optmgmt_req *)buf;
	struct T_optmgmt_ack *toa = (struct T_optmgmt_ack *)buf;
	struct opthdr *hdr = (struct opthdr *)&tor[1];
	struct strbuf ctl, data;
	bool found = false;
	int fd;

	if ((fd = open("/dev/arp", O_RDWR)) == -1)
		err(EXIT_FAILURE, "open /dev/arp");
	if (ioctl(fd, I_PUSH, "tcp") == -1)
		err(EXIT_FAILURE, "I_PUSH tcp");

	tor->PRIM_type = T_SVR4_OPTMGMT_REQ;
	tor->OPT_offset = sizeof (*tor);
	tor->OPT_length = sizeof (*hdr);
	tor->MGMT_flags = T_CURRENT;
	hdr->level = MIB2_TCP;
	hdr->name = 0;
	hdr->len = 1;
	ctl.buf = (char *)buf;
	ctl.len = tor->OPT_offset + tor->OPT_length;
	if (putmsg(fd, &ctl, NULL, 0) == -1)
		err(EXIT_FAILURE, "putmsg MIB request");

	ctl.maxlen = sizeof (buf);
	for (;;) {
		mib2_tcpConnEntry_t *entry;
		size_t nentry;
		int flags = 0;
		int ret;

		ctl.len = 0;
		ret = getmsg_intr(fd, &ctl, NULL, &flags);
		if (ret == -1)
			err(EXIT_FAILURE, "getmsg MIB control");
		if ((size_t)ctl.len < sizeof (*toa) + sizeof (*hdr) ||
		    toa->PRIM_type != T_OPTMGMT_ACK ||
		    toa->MGMT_flags != T_SUCCESS) {
			errx(EXIT_FAILURE, "unexpected MIB response");
		}
		hdr = (struct opthdr *)&toa[1];
		if (ret == 0 && hdr->len == 0)
			break;
		if (ret != MOREDATA)
			errx(EXIT_FAILURE, "MIB response has no data");

		data.maxlen = hdr->len;
		data.len = 0;
		if ((data.buf = malloc(hdr->len == 0 ? 1 : hdr->len)) == NULL)
			err(EXIT_FAILURE, "malloc MIB data");
		flags = 0;
		if (getmsg_intr(fd, NULL, &data, &flags) != 0)
			err(EXIT_FAILURE, "getmsg MIB data");
		if (hdr->level != MIB2_TCP || hdr->name != MIB2_TCP_CONN) {
			free(data.buf);
			continue;
		}
		if (data.len % sizeof (*entry) != 0)
			errx(EXIT_FAILURE, "misaligned TCP MIB table");
		entry = (mib2_tcpConnEntry_t *)data.buf;
		nentry = data.len / sizeof (*entry);
		for (size_t i = 0; i < nentry; i++, entry++) {
			if (entry->tcpConnState == MIB2_TCP_listen &&
			    entry->tcpConnLocalAddress == addr &&
			    entry->tcpConnLocalPort == port) {
				found = true;
			}
		}
		free(data.buf);
	}
	(void) close(fd);
	return (found);
}

int
main(void)
{
	serial_wait_t wait;
	uint32_t serial;
	uint32_t changed;
	in_addr_t addr;
	in_port_t port;
	int error;
	int listener;

	if ((error = mib2_tcplisten_get_serial(&serial, B_FALSE)) != 0) {
		errno = error;
		err(EXIT_FAILURE, "mib2_tcplisten_get_serial");
	}

	wait = serial_wait_start(serial, -1);
	listener = listener_create(&addr, &port);
	changed = serial_wait_finish(&wait);
	if (changed == serial)
		errx(EXIT_FAILURE, "serial did not change after listen");
	if (!mib_has_listener(addr, port))
		errx(EXIT_FAILURE, "listener missing from TCP MIB");

	if ((error = mib2_tcplisten_get_serial(&serial, B_FALSE)) != 0) {
		errno = error;
		err(EXIT_FAILURE, "mib2_tcplisten_get_serial");
	}
	wait = serial_wait_start(serial, listener);
	(void) close(listener);
	changed = serial_wait_finish(&wait);
	if (changed == serial)
		errx(EXIT_FAILURE, "serial did not change after close");
	if (mib_has_listener(addr, port))
		errx(EXIT_FAILURE, "closed listener remains in TCP MIB");

	(void) printf("PASS: TCP listen MIB change notifications\n");
	return (EXIT_SUCCESS);
}

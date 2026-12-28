/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * http://www.illumos.org/license/CDDL.
 */

/*
 * Copyright 2026 Gordon W. Ross
 */

/*
 * As in tim_recover(), RD(q) selects the callback perimeter, but the
 * callback clears the request for the original queue, which can be WR(q).
 */

#include <sys/types.h>
#include <sys/conf.h>
#include <sys/note.h>
#include <sys/stream.h>
#include <sys/synch.h>
#include <sys/ddi.h>

struct recover_pair {
	krwlock_t perimeter;
	queue_t read_queue;
	queue_t write_queue;
	bufcall_id_t read_buffer;
	bufcall_id_t write_buffer;
	timeout_id_t read_timer;
	timeout_id_t write_timer;
};

_NOTE(KNOWN_FLAGS(recover_pair::read_queue.q_flag, QREADR, QREADR))
_NOTE(KNOWN_FLAGS(recover_pair::write_queue.q_flag, QREADR, 0))

/* Under D_MTPERQ the model uses the queue address as the lock. */
#if (MODEL_FLAGS & D_MTPERQ) != 0
#define	RECOVER_LOCK	recover_pair::read_queue
#else
#define	RECOVER_LOCK	recover_pair::perimeter
#endif
_NOTE(RWLOCK_PROTECTS_DATA(RECOVER_LOCK, recover_pair::{
    read_buffer write_buffer read_timer write_timer }))

#define	QUEUE_PAIR(q, member) \
	((struct recover_pair *)((char *)(q) - \
	    __builtin_offsetof(struct recover_pair, member)))

static struct recover_pair first, second;

static void
recover_buffer(void *arg)
{
	queue_t *q = arg;

	if (q->q_flag & QREADR)
		QUEUE_PAIR(q, read_queue)->read_buffer = 0;
	else
		QUEUE_PAIR(q, write_queue)->write_buffer = 0;
}

static void
recover_timer(void *arg)
{
	queue_t *q = arg;

	if (q->q_flag & QREADR)
		QUEUE_PAIR(q, read_queue)->read_timer = 0;
	else
		QUEUE_PAIR(q, write_queue)->write_timer = 0;
}

static void
recover(queue_t *q)
{
	if (qbufcall(RD(q), 1, BPRI_MED, recover_buffer, q) == 0)
		(void) qtimeout(RD(q), recover_timer, q, 1);
}

static void
wrong_pair(void *arg)
{
	queue_t *q = arg;

	QUEUE_PAIR(q, write_queue)->write_timer = 0;
}

void
streams_recover(void)
{
	recover(&first.read_queue);
	recover(&first.write_queue);
	recover(&second.write_queue);

	/* The first pair's perimeter cannot protect the second pair. */
	(void) qtimeout(&first.read_queue, wrong_pair, &second.write_queue, 1);
}

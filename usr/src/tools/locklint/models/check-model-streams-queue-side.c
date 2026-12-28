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
 * Check QREADR and the identities returned by RD, WR and OTHERQ.
 * Take the expected queue's lock independently of the helper under test.
 * Only wrong_side() should store through a queue whose lock is not held.
 */

#include <sys/types.h>
#include <sys/note.h>
#include <sys/stream.h>
#include <sys/synch.h>
#include <sys/ddi.h>

_NOTE(MUTEX_PROTECTS_DATA(queue::q_lock, queue::q_count))

static void
wrong_side(queue_t *q)
{
	q->q_count = 0;
}

int
queue_read_put(queue_t *q, mblk_t *mp)
{
	queue_t *rq, *wq, *other;

	if ((q->q_flag & QREADR) == 0) {
		q->q_count = 0;
		return (0);
	}

	rq = RD(q);
	wq = WR(q);
	other = OTHERQ(q);
	mutex_enter(&q->q_lock);
	rq->q_count = 0;
	wrong_side(other);
	mutex_exit(&q->q_lock);

	mutex_enter(&(q + 1)->q_lock);
	wq->q_count = 0;
	other->q_count = 0;
	mutex_exit(&(q + 1)->q_lock);
	return (0);
}

int
queue_write_put(queue_t *q, mblk_t *mp)
{
	queue_t *rq, *wq, *other;

	if (q->q_flag & QREADR) {
		q->q_count = 0;
		return (0);
	}

	rq = RD(q);
	wq = WR(q);
	other = OTHERQ(q);
	mutex_enter(&q->q_lock);
	wq->q_count = 0;
	wrong_side(other);
	mutex_exit(&q->q_lock);

	mutex_enter(&(q - 1)->q_lock);
	rq->q_count = 0;
	other->q_count = 0;
	mutex_exit(&(q - 1)->q_lock);
	return (0);
}

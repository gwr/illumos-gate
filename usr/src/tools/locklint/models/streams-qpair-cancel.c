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
 * Cancel requests on either queue under the pair or outer perimeter,
 * or both.  D_MTOCEXCL selects an outer writer as for close entry.
 * Both callbacks remain possible.  A second pair and a driver mutex
 * must still be reported across the cancellation waits.
 */

#include <sys/types.h>
#include <sys/conf.h>
#include <sys/note.h>
#include <sys/stream.h>
#include <sys/synch.h>
#include <sys/ddi.h>

struct cancel_pair {
	krwlock_t perimeter;
	queue_t read_queue;
	queue_t write_queue;
	volatile int timer;
	volatile int buffer;
	kmutex_t driver_lock;
};

_NOTE(KNOWN_FLAGS(cancel_pair::read_queue.q_flag, QREADR, QREADR))
_NOTE(KNOWN_FLAGS(cancel_pair::write_queue.q_flag, QREADR, 0))

#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
extern krwlock_t locklint_outer;
#endif

#if (MODEL_FLAGS & D_MTQPAIR) != 0
_NOTE(RWLOCK_PROTECTS_DATA(cancel_pair::perimeter,
    cancel_pair::{ timer buffer }))
#else
/* Outer-only callbacks enter as readers, even during exclusive close. */
_NOTE(RWLOCK_PROTECTS_DATA(locklint_outer, cancel_pair::{ timer buffer }))
#endif

static struct cancel_pair pair;
static kmutex_t probe_lock;
static int bad_mode;

_NOTE(MUTEX_PROTECTS_DATA(probe_lock, bad_mode))

#ifdef CANCEL_HOLD_OTHER_LOCKS
static struct cancel_pair other;
#endif

static void
timer_callback(void *arg)
{
	struct cancel_pair *p = arg;

#if (MODEL_FLAGS & D_MTQPAIR) != 0
	p->timer = 0;
#else
	(void) p->timer;
#endif
}

static void
buffer_callback(void *arg)
{
	struct cancel_pair *p = arg;

#if (MODEL_FLAGS & D_MTQPAIR) != 0
	p->buffer = 0;
#else
	(void) p->buffer;
#endif
}

static void
cancel_requests(queue_t *q)
{
	timeout_id_t timer;
	bufcall_id_t buffer;

	timer = qtimeout(q, timer_callback, &pair, 1);
	buffer = qbufcall(q, 1, BPRI_MED, buffer_callback, &pair);
	(void) quntimeout(q, timer);
	qunbufcall(q, buffer);
}

/* Check the retained mode without supplying a missing claim. */
void
streams_qpair_cancel(void)
{
#if (MODEL_FLAGS & D_MTOCEXCL) != 0
	rw_enter(&locklint_outer, RW_WRITER);
#elif (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_enter(&locklint_outer, RW_READER);
#endif
#ifdef CANCEL_HOLD_OTHER_LOCKS
	rw_enter(&other.perimeter, RW_WRITER);
	mutex_enter(&pair.driver_lock);
#endif
#if (MODEL_FLAGS & D_MTQPAIR) != 0
	rw_enter(&pair.perimeter, RW_READER);
	cancel_requests(&pair.read_queue);
	cancel_requests(&pair.write_queue);
	if (!rw_read_held(&pair.perimeter) || rw_write_held(&pair.perimeter))
		bad_mode = 1;
	rw_exit(&pair.perimeter);

	rw_enter(&pair.perimeter, RW_WRITER);
#endif
	cancel_requests(&pair.read_queue);
	cancel_requests(&pair.write_queue);
#if (MODEL_FLAGS & D_MTQPAIR) != 0
	if (!rw_write_held(&pair.perimeter))
		bad_mode = 1;
	rw_exit(&pair.perimeter);
#endif
#ifdef CANCEL_HOLD_OTHER_LOCKS
	mutex_exit(&pair.driver_lock);
	rw_exit(&other.perimeter);
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
#if (MODEL_FLAGS & D_MTOCEXCL) != 0
	if (!rw_write_held(&locklint_outer))
#else
	if (!rw_read_held(&locklint_outer) || rw_write_held(&locklint_outer))
#endif
		bad_mode = 1;
	rw_exit(&locklint_outer);
#endif
}

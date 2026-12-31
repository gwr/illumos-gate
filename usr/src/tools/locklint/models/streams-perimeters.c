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
 * The installed fmodsw determines whether the pair perimeter protects
 * each callback, including put and service on both sides after qprocson().
 * Use the callback names bound by streams-module-lifecycle.cf.
 */

#include <sys/types.h>
#include <sys/conf.h>
#include <sys/modctl.h>
#include <sys/note.h>
#include <sys/stream.h>
#include <sys/synch.h>

static struct streamtab streamtab;
#if defined(TEST1)
/* All six stores should be unprotected. */
static struct fmodsw fsw = { "test", &streamtab, D_MP };
#elif defined(TEST2)
/* The pair perimeter should protect all six stores. */
static struct fmodsw fsw = { "test", &streamtab, D_MP | D_MTQPAIR };
#else
#error "Select TEST1 or TEST2"
#endif

static struct modlstrmod modlstrmod = {
	&mod_strmodops, "perimeter test", &fsw
};
static struct modlinkage modlinkage = { MODREV_1, &modlstrmod, NULL };

int
_init(void)
{
	return (mod_install(&modlinkage));
}

/* Match the model's queue pair and add a protected member for the test. */
struct test_pair {
	krwlock_t perimeter;
	queue_t read_queue;
	queue_t write_queue;
	int data;
};

_NOTE(RWLOCK_PROTECTS_DATA(test_pair::perimeter, test_pair::data))

#define	PAIR_FROM(q, side) \
	((struct test_pair *)((char *)(q) - \
	    __builtin_offsetof(struct test_pair, side)))

int
streams_lifecycle_open(queue_t *q, dev_t *devp, int oflag, int sflag,
    cred_t *credp)
{
	PAIR_FROM(q, read_queue)->data = 1;
	qprocson(q);
	return (0);
}

int
streams_lifecycle_close(queue_t *q, int flag, cred_t *credp)
{
	qprocsoff(q);
	PAIR_FROM(q, read_queue)->data = 0;
	return (0);
}

int
streams_lifecycle_read_put(queue_t *q, mblk_t *mp)
{
	PAIR_FROM(q, read_queue)->data = 1;
	return (0);
}

int
streams_lifecycle_write_put(queue_t *q, mblk_t *mp)
{
	PAIR_FROM(q, write_queue)->data = 1;
	return (0);
}

int
streams_lifecycle_read_service(queue_t *q)
{
	PAIR_FROM(q, read_queue)->data = 1;
	return (0);
}

int
streams_lifecycle_write_service(queue_t *q)
{
	PAIR_FROM(q, write_queue)->data = 1;
	return (0);
}

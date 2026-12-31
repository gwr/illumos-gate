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
 * Each queue address represents a separate D_MTPERQ perimeter.  Open and
 * close use the read queue.  Service deliberately touches the other queue
 * as well, so taking both perimeters would hide a missing lock.
 */

#include <sys/types.h>
#include <sys/conf.h>
#include <sys/modctl.h>
#include <sys/note.h>
#include <sys/stream.h>
#include <sys/synch.h>
#include <sys/ddi.h>

struct test_queue {
	krwlock_t perimeter;
	int data;
	int wrong_side;
};

_NOTE(RWLOCK_PROTECTS_DATA(test_queue::perimeter,
    test_queue::{ data wrong_side }))

static struct streamtab streamtab;

#if defined(TEST1) || defined(TEST2) || defined(TEST3) || defined(TEST4)
static struct fmodsw fsw = {
	"test", &streamtab,
#if defined(TEST1)
	/* The pair's lock cannot satisfy a per-queue protection rule. */
	D_MP | D_MTQPAIR
#elif defined(TEST2)
	D_MP | D_MTPERQ
#elif defined(TEST3)
	D_MP | D_MTPERQ | D_MTPUTSHARED
#else
	D_MP | D_MTPERQ | D_MTPUTSHARED | _D_MTOCSHARED
#endif
};
static struct modlstrmod modlstrmod = {
	&mod_strmodops, "perq test", &fsw
};
static struct modlinkage modlinkage = { MODREV_1, &modlstrmod, NULL };
#elif defined(TEST5) || defined(TEST6)
static struct cb_ops cb_ops = {
	.cb_str = &streamtab,
#if defined(TEST5)
	.cb_flag = D_MP | D_MTPERQ
#else
	.cb_flag = D_MP | D_MTPERQ | D_MTPUTSHARED | _D_MTOCSHARED
#endif
};
static struct dev_ops dev_ops = { .devo_cb_ops = &cb_ops };
static struct modldrv modldrv = {
	&mod_driverops, "perq test", &dev_ops
};
static struct modlinkage modlinkage = { MODREV_1, &modldrv, NULL };
#else
#error "Select TEST1 through TEST6"
#endif

int
_init(void)
{
	return (mod_install(&modlinkage));
}

int
streams_lifecycle_open(queue_t *q, dev_t *devp, int oflag, int sflag,
    cred_t *credp)
{
	struct test_queue *state = (void *)q;

	state->data++;
	qprocson(q);
	return (0);
}

int
streams_lifecycle_close(queue_t *q, int flag, cred_t *credp)
{
	struct test_queue *state = (void *)q;

#if defined(TEST5)
	/* Only the driver mutex should be reported across the wait. */
	static kmutex_t driver_lock;

	mutex_enter(&driver_lock);
#endif
	qprocsoff(q);
#if defined(TEST5)
	mutex_exit(&driver_lock);
#endif
	state->data--;
	return (0);
}

int
streams_lifecycle_read_put(queue_t *q, mblk_t *mp)
{
	struct test_queue *state = (void *)q;

	state->data++;
	return (0);
}

int
streams_lifecycle_write_put(queue_t *q, mblk_t *mp)
{
	struct test_queue *state = (void *)q;

	state->data++;
	return (0);
}

int
streams_lifecycle_read_service(queue_t *q)
{
	struct test_queue *state = (void *)q;
	struct test_queue *other = (void *)OTHERQ(q);

	state->data++;
	other->wrong_side = 0;
	return (0);
}

int
streams_lifecycle_write_service(queue_t *q)
{
	struct test_queue *state = (void *)q;
	struct test_queue *other = (void *)OTHERQ(q);

	state->data++;
	other->wrong_side = 0;
	return (0);
}

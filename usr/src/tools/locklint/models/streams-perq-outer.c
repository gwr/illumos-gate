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
 * Check each queue's own perimeter and the module-wide outer perimeter
 * independently.  Service also writes the opposite queue's data to make
 * sure outer entry leaves that queue unprotected.
 */

#include <sys/types.h>
#include <sys/conf.h>
#include <sys/modctl.h>
#include <sys/note.h>
#include <sys/stream.h>
#include <sys/synch.h>
#include <sys/ddi.h>

static struct streamtab streamtab;

#if defined(TEST1)
/* Exclusive queue entry and shared outer entry for all operations. */
static struct fmodsw fsw = {
	"test", &streamtab, D_MP | D_MTPERQ | D_MTOUTPERIM
};
static struct modlstrmod modlstrmod = {
	&mod_strmodops, "queue and outer test", &fsw
};
static struct modlinkage modlinkage = { MODREV_1, &modlstrmod, NULL };
#elif defined(TEST2)
/* Shared queue entry for put and open/close, exclusive outer open/close. */
static struct cb_ops cb_ops = {
	.cb_str = &streamtab,
	.cb_flag = D_MP | D_MTPERQ | D_MTOUTPERIM |
	    D_MTPUTSHARED | _D_MTOCSHARED | D_MTOCEXCL
};
static struct dev_ops dev_ops = { .devo_cb_ops = &cb_ops };
static struct modldrv modldrv = {
	&mod_driverops, "queue and outer test", &dev_ops
};
static struct modlinkage modlinkage = { MODREV_1, &modldrv, NULL };
#else
#error "Select TEST1 or TEST2"
#endif

int
_init(void)
{
	return (mod_install(&modlinkage));
}

/* The model uses the queue address as the per-queue lock. */
struct test_queue {
	krwlock_t perimeter;
	int queue_data;
	int wrong_side;
};

_NOTE(RWLOCK_PROTECTS_DATA(test_queue::perimeter,
    test_queue::{ queue_data wrong_side }))

extern krwlock_t locklint_outer;
static int outer_data;
_NOTE(RWLOCK_PROTECTS_DATA(locklint_outer, outer_data))

int
streams_lifecycle_open(queue_t *q, dev_t *devp, int oflag, int sflag,
    cred_t *credp)
{
	struct test_queue *state = (void *)q;

	state->queue_data++;
	outer_data++;
	qprocson(q);
	return (0);
}

int
streams_lifecycle_close(queue_t *q, int flag, cred_t *credp)
{
	struct test_queue *state = (void *)q;

	qprocsoff(q);
	state->queue_data--;
	outer_data--;
	return (0);
}

int
streams_lifecycle_read_put(queue_t *q, mblk_t *mp)
{
	struct test_queue *state = (void *)q;

	state->queue_data++;
	outer_data++;
	return (0);
}

int
streams_lifecycle_write_put(queue_t *q, mblk_t *mp)
{
	struct test_queue *state = (void *)q;

	state->queue_data++;
	outer_data++;
	return (0);
}

int
streams_lifecycle_read_service(queue_t *q)
{
	struct test_queue *state = (void *)q;
	struct test_queue *other = (void *)OTHERQ(q);

	state->queue_data++;
	outer_data++;
	other->wrong_side = 0;
	return (0);
}

int
streams_lifecycle_write_service(queue_t *q)
{
	struct test_queue *state = (void *)q;
	struct test_queue *other = (void *)OTHERQ(q);

	state->queue_data++;
	outer_data++;
	other->wrong_side = 0;
	return (0);
}

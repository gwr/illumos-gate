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
 * Exercise the pair and outer perimeters together.  Open and close enter
 * one as a reader and the other as a writer.  Check both claims in each
 * callback by updating data protected separately by each perimeter.
 */

#include <sys/types.h>
#include <sys/conf.h>
#include <sys/modctl.h>
#include <sys/note.h>
#include <sys/stream.h>
#include <sys/synch.h>

static struct streamtab streamtab;

#if defined(TEST1)
/* Shared pair entry for put and open/close, exclusive outer open/close. */
static struct fmodsw fsw = {
	"test", &streamtab, D_MP | D_MTQPAIR | D_MTOUTPERIM |
	    D_MTPUTSHARED | _D_MTOCSHARED | D_MTOCEXCL
};
static struct modlstrmod modlstrmod = {
	&mod_strmodops, "pair and outer test", &fsw
};
static struct modlinkage modlinkage = { MODREV_1, &modlstrmod, NULL };
#elif defined(TEST2)
/* Exclusive pair entry and shared outer entry for all operations. */
static struct cb_ops cb_ops = {
	.cb_str = &streamtab,
	.cb_flag = D_MP | D_MTQPAIR | D_MTOUTPERIM
};
static struct dev_ops dev_ops = { .devo_cb_ops = &cb_ops };
static struct modldrv modldrv = {
	&mod_driverops, "pair and outer test", &dev_ops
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

/* Match the model's queue pair and add a protected member for the test. */
struct test_pair {
	krwlock_t perimeter;
	queue_t read_queue;
	queue_t write_queue;
	int pair_data;
};

_NOTE(RWLOCK_PROTECTS_DATA(test_pair::perimeter, test_pair::pair_data))

extern krwlock_t locklint_outer;
static int outer_data;
_NOTE(RWLOCK_PROTECTS_DATA(locklint_outer, outer_data))

#define	PAIR_FROM(q, side) \
	((struct test_pair *)((char *)(q) - \
	    __builtin_offsetof(struct test_pair, side)))

int
streams_lifecycle_open(queue_t *q, dev_t *devp, int oflag, int sflag,
    cred_t *credp)
{
	PAIR_FROM(q, read_queue)->pair_data++;
	outer_data++;
	qprocson(q);
	return (0);
}

int
streams_lifecycle_close(queue_t *q, int flag, cred_t *credp)
{
	qprocsoff(q);
	PAIR_FROM(q, read_queue)->pair_data--;
	outer_data--;
	return (0);
}

int
streams_lifecycle_read_put(queue_t *q, mblk_t *mp)
{
	PAIR_FROM(q, read_queue)->pair_data++;
	outer_data++;
	return (0);
}

int
streams_lifecycle_write_put(queue_t *q, mblk_t *mp)
{
	PAIR_FROM(q, write_queue)->pair_data++;
	outer_data++;
	return (0);
}

int
streams_lifecycle_read_service(queue_t *q)
{
	PAIR_FROM(q, read_queue)->pair_data++;
	outer_data++;
	return (0);
}

int
streams_lifecycle_write_service(queue_t *q)
{
	PAIR_FROM(q, write_queue)->pair_data++;
	outer_data++;
	return (0);
}

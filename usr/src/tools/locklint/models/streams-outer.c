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
 * Check the outer perimeter without an inner perimeter.  Each callback
 * reads and writes the same data.  D_MTOCEXCL should protect only the
 * open and close writes, even when open calls qprocson().
 */

#include <sys/types.h>
#include <sys/conf.h>
#include <sys/modctl.h>
#include <sys/note.h>
#include <sys/stream.h>
#include <sys/synch.h>

extern krwlock_t locklint_outer;
static int outer_data;
_NOTE(RWLOCK_PROTECTS_DATA(locklint_outer, outer_data))

static struct streamtab streamtab;

#if defined(TEST1) || defined(TEST2) || defined(TEST3)
static struct fmodsw fsw = {
	"test", &streamtab,
#if defined(TEST1)
	D_MP
#elif defined(TEST2)
	D_MP | D_MTOUTPERIM
#else
	D_MP | D_MTOUTPERIM | D_MTOCEXCL
#endif
};
static struct modlstrmod modlstrmod = {
	&mod_strmodops, "outer test", &fsw
};
static struct modlinkage modlinkage = { MODREV_1, &modlstrmod, NULL };
#elif defined(TEST4) || defined(TEST5)
static struct cb_ops cb_ops = {
	.cb_str = &streamtab,
#if defined(TEST4)
	.cb_flag = D_MP | D_MTOUTPERIM
#else
	.cb_flag = D_MP | D_MTOUTPERIM | D_MTOCEXCL
#endif
};
static struct dev_ops dev_ops = { .devo_cb_ops = &cb_ops };
static struct modldrv modldrv = {
	&mod_driverops, "outer test", &dev_ops
};
static struct modlinkage modlinkage = { MODREV_1, &modldrv, NULL };
#else
#error "Select TEST1 through TEST5"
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
	outer_data++;
	qprocson(q);
	return (0);
}

int
streams_lifecycle_close(queue_t *q, int flag, cred_t *credp)
{
#if defined(TEST5)
	/* Only the driver mutex should be reported across the wait. */
	static kmutex_t driver_lock;

	mutex_enter(&driver_lock);
#endif
	qprocsoff(q);
#if defined(TEST5)
	mutex_exit(&driver_lock);
#endif
	outer_data--;
	return (0);
}

int
streams_lifecycle_read_put(queue_t *q, mblk_t *mp)
{
	outer_data++;
	return (0);
}

int
streams_lifecycle_write_put(queue_t *q, mblk_t *mp)
{
	outer_data++;
	return (0);
}

int
streams_lifecycle_read_service(queue_t *q)
{
	outer_data++;
	return (0);
}

int
streams_lifecycle_write_service(queue_t *q)
{
	outer_data++;
	return (0);
}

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
 * All queues access the same module data.  Only a module-wide perimeter
 * can protect it.  Shared entry protects the read but not the write in
 * each increment or decrement.  Use the names in streams-module-lifecycle.cf.
 */

#include <sys/types.h>
#include <sys/conf.h>
#include <sys/modctl.h>
#include <sys/note.h>
#include <sys/stream.h>
#include <sys/synch.h>

extern krwlock_t locklint_inner;
static int module_data;
_NOTE(RWLOCK_PROTECTS_DATA(locklint_inner, module_data))

static struct streamtab streamtab;

#if defined(TEST1) || defined(TEST2) || defined(TEST5) || defined(TEST6) || \
    defined(TEST7)
#if defined(TEST1)
/* A queue-pair perimeter leaves all accesses unprotected. */
static struct fmodsw fsw = { "test", &streamtab, D_MP | D_MTQPAIR };
#elif defined(TEST2)
static struct fmodsw fsw = { "test", &streamtab, D_MP | D_MTPERMOD };
#elif defined(TEST5)
static struct fmodsw fsw = {
	"test", &streamtab, D_MP | D_MTPERMOD | D_MTPUTSHARED
};
#elif defined(TEST6)
static struct fmodsw fsw = {
	"test", &streamtab, D_MP | D_MTPERMOD | D_MTPUTSHARED | _D_MTOCSHARED
};
#else
static struct fmodsw fsw = {
	"test", &streamtab, D_MP | D_MTPERMOD | D_MTPUTSHARED | _D_MTSVCSHARED
};
#endif
static struct modlstrmod modlstrmod = {
	&mod_strmodops, "permod test", &fsw
};
static struct modlinkage modlinkage = { MODREV_1, &modlstrmod, NULL };
#elif defined(TEST3) || defined(TEST4) || defined(TEST8) || defined(TEST9)
static struct cb_ops cb_ops = {
	.cb_str = &streamtab,
#if defined(TEST8)
	.cb_flag = D_MP | D_MTPERMOD | D_MTPUTSHARED | _D_MTSVCSHARED
#elif defined(TEST9)
	.cb_flag = D_MP | D_MTPERMOD | D_MTPUTSHARED | _D_MTSVCSHARED |
	    _D_MTOCSHARED
#else
	.cb_flag = D_MP | D_MTPERMOD
#endif
};
static struct dev_ops dev_ops = { .devo_cb_ops = &cb_ops };
static struct modldrv modldrv = {
	&mod_driverops, "permod test", &dev_ops
};
static struct modlinkage modlinkage = { MODREV_1, &modldrv, NULL };
#else
#error "Select TEST1 through TEST9"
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
	module_data++;
	qprocson(q);
	return (0);
}

int
streams_lifecycle_close(queue_t *q, int flag, cred_t *credp)
{
#if defined(TEST4)
	/* Only the driver mutex should be reported across the wait. */
	static kmutex_t driver_lock;

	mutex_enter(&driver_lock);
#endif
	qprocsoff(q);
#if defined(TEST4)
	mutex_exit(&driver_lock);
#endif
	module_data--;
	return (0);
}

int
streams_lifecycle_read_put(queue_t *q, mblk_t *mp)
{
	module_data++;
	return (0);
}

int
streams_lifecycle_write_put(queue_t *q, mblk_t *mp)
{
	module_data++;
	return (0);
}

int
streams_lifecycle_read_service(queue_t *q)
{
	module_data++;
	return (0);
}

int
streams_lifecycle_write_service(queue_t *q)
{
	module_data++;
	return (0);
}

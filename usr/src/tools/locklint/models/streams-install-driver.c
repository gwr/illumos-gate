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
 * Follow consms's linkage through mod_installdrv() to the driver's cb_ops.
 * Only the expected table's lock is held.  Unknown flags also reach the
 * other table, exposing a missing flag binding.
 */

#include <sys/types.h>
#include <sys/conf.h>
#include <sys/modctl.h>
#include <sys/note.h>
#include <sys/stream.h>
#include <sys/synch.h>

struct driver_probe {
	struct streamtab table;
	kmutex_t lock;
	int installed;
};

_NOTE(MUTEX_PROTECTS_DATA(driver_probe::lock, driver_probe::installed))

/* The stream table is first so cb_str can use the whole object's address. */
static struct driver_probe consms_str_info, other;
static struct cb_ops cb_consms_ops = {
	.cb_str = (struct streamtab *)&consms_str_info,
	.cb_flag = D_MP | D_MTPERMOD
};
static struct dev_ops consms_ops = {
	.devo_cb_ops = &cb_consms_ops
};
static struct modldrv modldrv = {
	&mod_driverops, "consms", &consms_ops
};
static struct modlinkage modlinkage = { MODREV_1, &modldrv, NULL };

static void
check_table(struct streamtab *table)
{
	struct driver_probe *p = (struct driver_probe *)table;

	p->installed = 1;
}

static void
check_cb_ops(struct cb_ops *cb)
{
	if (cb->cb_flag == (D_MP | D_MTPERMOD))
		check_table(cb->cb_str);
	else
		check_table(&other.table);
}

static void
check_driver(struct dev_ops *ops)
{
	check_cb_ops(ops->devo_cb_ops);
}

int
locklint_install_driver(void *arg)
{
	struct modldrv *modl = arg;

	check_driver(modl->drv_dev_ops);
	return (0);
}

int
_init(void)
{
	int error;

	mutex_enter(&consms_str_info.lock);
	error = mod_install(&modlinkage);
	mutex_exit(&consms_str_info.lock);
	return (error);
}

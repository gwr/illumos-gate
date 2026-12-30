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
 * Stand in for mod_installstrmod() and mod_installdrv().  Only the selected
 * installer should reach its store.  The lock held by _init() protects that
 * store only if mod_install() passes the object named by ml_linkage[0].
 */

#include <sys/types.h>
#include <sys/modctl.h>
#include <sys/note.h>
#include <sys/synch.h>

struct install_probe {
	kmutex_t lock;
	int installed;
};

_NOTE(MUTEX_PROTECTS_DATA(install_probe::lock, install_probe::installed))

static struct install_probe probe;
static struct modlinkage modlinkage = { MODREV_1, &probe, NULL };

int
locklint_install_module(void *arg)
{
	struct install_probe *p = arg;

	p->installed = 1;
	return (0);
}

int
locklint_install_driver(void *arg)
{
	struct install_probe *p = arg;

	p->installed = 1;
	return (0);
}

int
_init(void)
{
	int error;

	mutex_enter(&probe.lock);
	error = mod_install(&modlinkage);
	mutex_exit(&probe.lock);
	return (error);
}

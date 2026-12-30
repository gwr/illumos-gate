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
 * Follow timod's linkage through mod_installstrmod() to a later module
 * push.  qattach_module() must receive the flags and stream table without
 * inheriting the lock held by _init().  Unknown flags reach the other
 * table, whose lock is never held.
 */

#include <sys/types.h>
#include <sys/conf.h>
#include <sys/modctl.h>
#include <sys/note.h>
#include <sys/stream.h>
#include <sys/synch.h>

struct module_probe {
	struct streamtab table;
	kmutex_t lock;
	int installed;
};

_NOTE(MUTEX_PROTECTS_DATA(module_probe::lock, module_probe::installed))

/* The stream table is first so f_str can use the whole object's address. */
static struct module_probe timinfo, other;
static struct fmodsw fsw = {
	"timod", (struct streamtab *)&timinfo, D_MTQPAIR | D_MP
};
static struct modlstrmod modlstrmod = {
	&mod_strmodops, "transport interface str mod", &fsw
};
static struct modlinkage modlinkage = { MODREV_1, &modlstrmod, NULL };

static void
use_streamtab(struct streamtab *table)
{
	struct module_probe *p = (struct module_probe *)table;

	p->installed = 1;
}

static void
qattach_module(struct fmodsw *fp)
{
	mutex_enter(&timinfo.lock);
	if (fp->f_flag == (D_MP | D_MTQPAIR))
		use_streamtab(fp->f_str);
	else
		use_streamtab(&other.table);
	mutex_exit(&timinfo.lock);
}

_NOTE(ASYNC_ENTRY(qattach_module))

int
locklint_install_module(void *arg)
{
	struct modlstrmod *modl = arg;

	qattach_module(modl->strmod_fmodsw);
	return (0);
}

int
_init(void)
{
	int error;

	mutex_enter(&timinfo.lock);
	error = mod_install(&modlinkage);
	mutex_exit(&timinfo.lock);
	return (error);
}

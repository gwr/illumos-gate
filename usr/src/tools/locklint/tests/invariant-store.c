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
 * Only the marked stores contradict established values.  Resolve the
 * enclosing objects through the caller's bindings in both helpers.
 */

#define	_NOTE(arg)
#define	INPUT	0x10
#define	BUSY	0x20

struct config {
	int mode;
	int *target;
};

struct endpoint {
	unsigned int flags;
};

struct pair {
	struct endpoint input;
	struct endpoint output;
};

static int first, second;
static struct config active = { .mode = 0, .target = &first };
static struct config pending;
static struct pair ports;

_NOTE(TRACK_VALUE(config::mode))
_NOTE(TRACK_VALUE(config::target))
_NOTE(KNOWN_FLAGS(pair::input.flags, INPUT, INPUT))
_NOTE(KNOWN_FLAGS(pair::output.flags, INPUT, 0))

static void
preserve(struct config *cfg, struct endpoint *in, struct endpoint *out)
{
	cfg->mode = 0;
	cfg->target = &first;
	in->flags |= BUSY;
	out->flags &= ~BUSY;
}

static void
change(struct config *cfg, struct endpoint *in, struct endpoint *out)
{
	cfg->mode = 1;			/* invariant-store */
	cfg->target = &second;		/* invariant-store */
	in->flags &= ~INPUT;		/* invariant-store */
	out->flags |= INPUT;		/* invariant-store */
}

void
check_stores(int mode, struct endpoint *unknown)
{
	pending.mode = 1;
	pending.target = &second;
	preserve(&active, &ports.input, &ports.output);
	change(&active, &ports.input, &ports.output);
	active.mode = mode;
	unknown->flags |= INPUT;
}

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
 * Each root reaches operate(), directly or through forwarding helpers.
 * Only a known assignment to the supplied object on every path to the
 * call can exclude a branch.
 */

#define	_NOTE(arg)

typedef struct mutex {
	int opaque;
} mutex_t;

struct widget {
	int flags;
};

extern void mutex_enter(mutex_t *);
extern void mutex_exit(mutex_t *);
extern struct widget first, second;

static mutex_t off_lock, on_lock;
static int off_data, on_data;

_NOTE(TRACK_VALUE(widget::flags))
_NOTE(MUTEX_PROTECTS_DATA(off_lock, off_data))
_NOTE(MUTEX_PROTECTS_DATA(on_lock, on_data))

static void
operate(struct widget *w)
{
	if (w->flags)
		on_data = 1;
	else
		off_data = 1;
}

void
known_zero(void)
{
	first.flags = 0;
	mutex_enter(&off_lock);
	operate(&first);
	mutex_exit(&off_lock);
}

void
known_nonzero(void)
{
	first.flags = 1;
	mutex_enter(&on_lock);
	operate(&first);
	mutex_exit(&on_lock);
}

void
unknown_value(int flags)
{
	first.flags = flags;
	operate(&first);
}

void
different_object(void)
{
	first.flags = 1;
	operate(&second);
}

void
conditional_init(int initialize)
{
	if (initialize)
		first.flags = 1;
	operate(&first);
}

/* Only operate() reads flags.  The helpers pass the pointer unchanged. */
static void
forward(struct widget *unused, struct widget *w)
{
	(void) unused;
	operate(w);
}

void
forward_known(void)
{
	first.flags = 1;
	mutex_enter(&on_lock);
	forward(&second, &first);
	mutex_exit(&on_lock);
}

void
forward_other(void)
{
	first.flags = 1;
	forward(&first, &second);
}

static void
worker(struct widget *w)
{
	operate(w);
}

_NOTE(ASYNC_ENTRY(worker))

static void
submit(struct widget *w)
{
	worker(w);
}

/* The worker must see zero but must not inherit off_lock. */
void
forward_async(void)
{
	first.flags = 0;
	mutex_enter(&off_lock);
	submit(&first);
	mutex_exit(&off_lock);
}

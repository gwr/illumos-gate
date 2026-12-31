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
 * Each root tests flags in a callee, directly or through forwarding helpers.
 * Only a known value for the supplied object's flags can exclude a branch.
 */

#define	_NOTE(arg)

typedef struct mutex {
	int opaque;
} mutex_t;

struct widget {
	int tag;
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

/* The forwarding helpers pass the pointer unchanged to operate(). */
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

/* An omitted member may still be initialized before registration. */
static struct widget disabled = { .flags = 0 };
static struct widget enabled = { 0, 2 | 4 };
static struct widget pending = { .tag = 1 };

void
static_zero(void)
{
	mutex_enter(&off_lock);
	operate(&disabled);
	mutex_exit(&off_lock);
}

void
static_nonzero(void)
{
	mutex_enter(&on_lock);
	operate(&enabled);
	mutex_exit(&on_lock);
}

void
static_pair(void)
{
	static_zero();
	static_nonzero();
}

void
static_omitted(void)
{
	operate(&pending);
}

/*
 * The 0x4 flag is independent of the two low mode bits.  Both enabled
 * and other_mode include 0x2, but only enabled has mode 2.
 */
static struct widget other_mode = { .flags = 1 | 2 };

static void
test_bit(struct widget *w)
{
	if (w->flags & 4)
		on_data = 1;
	else
		off_data = 1;
}

void
bit_set(void)
{
	test_bit(&enabled);
}

void
bit_clear(void)
{
	test_bit(&other_mode);
}

void
bit_unknown(void)
{
	test_bit(&pending);
}

static void
test_mode(struct widget *w)
{
	if ((w->flags & 3) == 2)
		on_data = 1;
	else
		off_data = 1;
}

void
mode_match(void)
{
	test_mode(&enabled);
}

void
mode_mismatch(void)
{
	test_mode(&other_mode);
}

void
mode_unknown(void)
{
	test_mode(&pending);
}

/* Copy a bound member into a different tracked member before the call. */
struct config {
	int flags;
};

_NOTE(TRACK_VALUE(config::flags))

static struct config mode_two = { 2 | 4 };
static struct config mode_three = { 1 | 2 };

static void
configure(struct config *cfg)
{
	first.flags = cfg->flags;
	test_mode(&first);
}

void
copy_match(void)
{
	configure(&mode_two);
}

void
copy_mismatch(void)
{
	configure(&mode_three);
}

void
copy_unknown(struct config *cfg)
{
	configure(cfg);
}

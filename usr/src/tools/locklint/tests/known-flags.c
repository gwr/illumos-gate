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
 * Both endpoints use the same flags field.  Only the enclosing pair and
 * the selected member establish INPUT.  BUSY remains unknown on either.
 */

#define	_NOTE(arg)
#define	INPUT	0x10
#define	BUSY	0x20

typedef struct mutex {
	int opaque;
} mutex_t;

struct endpoint {
	int tag;
	unsigned int flags;
};

struct pair {
	struct endpoint input;
	struct endpoint output;
};

extern void mutex_enter(mutex_t *);
extern void mutex_exit(mutex_t *);

static struct pair ports;
static mutex_t input_lock, output_lock;
static int input_data, output_data;

_NOTE(KNOWN_FLAGS(pair::input.flags, INPUT, INPUT))
_NOTE(KNOWN_FLAGS(pair::output.flags, INPUT, 0))
_NOTE(MUTEX_PROTECTS_DATA(input_lock, input_data))
_NOTE(MUTEX_PROTECTS_DATA(output_lock, output_data))

static void
operate(struct endpoint *ep)
{
	if (ep->flags & INPUT)
		input_data = 1;
	else
		output_data = 1;
}

void
known_set(void)
{
	mutex_enter(&input_lock);
	operate(&ports.input);
	mutex_exit(&input_lock);
}

void
known_clear(void)
{
	mutex_enter(&output_lock);
	operate(&ports.output);
	mutex_exit(&output_lock);
}

void
unknown_endpoint(struct endpoint *ep)
{
	operate(ep);
}

static void
check_busy(struct endpoint *ep)
{
	if (ep->flags & BUSY)
		input_data = 1;
	else
		output_data = 1;
}

void
unspecified_bit(void)
{
	check_busy(&ports.input);
}

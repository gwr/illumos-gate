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
 * Two registrations pass different widgets through the same call site.
 * Select each registration directly or through an array of pointers.
 * The selected widget determines which lock the caller needs to hold.
 */

#define	_NOTE(arg)

typedef struct mutex {
	int opaque;
} mutex_t;

struct widget {
	int flags;
};

struct registration {
	int tag;
	struct widget *widget;
};

struct linkage {
	int revision;
	void *entries[3];
};

extern void mutex_enter(mutex_t *);
extern void mutex_exit(mutex_t *);
extern struct registration external;

static mutex_t off_lock, on_lock;
static int off_data, on_data;

_NOTE(TRACK_VALUE(linkage::entries))
_NOTE(TRACK_VALUE(registration::widget))
_NOTE(TRACK_VALUE(widget::flags))
_NOTE(MUTEX_PROTECTS_DATA(off_lock, off_data))
_NOTE(MUTEX_PROTECTS_DATA(on_lock, on_data))

static struct widget disabled = { .flags = 0 };
static struct widget enabled = { .flags = 6 };
static struct registration first = { .widget = &disabled };
static struct registration second = { .widget = &enabled };
static struct linkage links = { 1, &first, &second, 0 };
static struct linkage braced = { 1, { &first, &second, 0 } };
static struct linkage omitted = { 1, &first, &second };

static void
operate(struct widget *w)
{
	if (w->flags == 6)
		on_data = 1;
	else
		off_data = 1;
}

static void
install(struct registration *r)
{
	operate(r->widget);
}

void
known_pointers(void)
{
	mutex_enter(&off_lock);
	install(&first);
	mutex_exit(&off_lock);
	mutex_enter(&on_lock);
	install(&second);
	mutex_exit(&on_lock);
}

void
unknown_pointer(void)
{
	install(&external);
}

static void
install_both(struct linkage *l)
{
	mutex_enter(&off_lock);
	install(l->entries[0]);
	mutex_exit(&off_lock);
	mutex_enter(&on_lock);
	install(l->entries[1]);
	mutex_exit(&on_lock);
}

void
known_elements(void)
{
	install_both(&links);
}

void
braced_elements(void)
{
	install_both(&braced);
}

/* Either registration is possible.  Exclude the null terminator. */
void
unknown_index(unsigned int index)
{
	install(links.entries[index & 1]);
}

/* Only an explicit terminator establishes that this element is null. */
static void
check_terminator(struct linkage *l)
{
	if (l->entries[2] != 0)
		on_data = 1;
	else
		off_data = 1;
}

void
known_conditions(void)
{
	mutex_enter(&on_lock);
	if (links.entries[0])
		on_data = 1;
	else
		off_data = 1;
	mutex_exit(&on_lock);

	mutex_enter(&off_lock);
	check_terminator(&links);
	mutex_exit(&off_lock);
}

void
unknown_condition(void)
{
	check_terminator(&omitted);
}

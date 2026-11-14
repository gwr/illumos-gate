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
 * Verify scoped exemptions from held-during-wait diagnostics.  Exemptions
 * suppress only the named held lock, cross ordinary calls, end at OFF, and
 * remain conservative when active on only one control-flow path.
 */

#ifdef __lock_lint
#include <sys/condvar.h>
#include <sys/mutex.h>
#include <sys/note.h>
#else
#define	_NOTE(arg)

typedef struct kmutex {
	int opaque;
} kmutex_t;

typedef struct kcondvar {
	int opaque;
} kcondvar_t;
#endif

extern void mutex_enter(kmutex_t *);
extern void mutex_exit(kmutex_t *);
extern void cv_wait(kcondvar_t *, kmutex_t *);

static kmutex_t exempt_lock;
static kmutex_t other_lock;
static kmutex_t wait_lock;
static kcondvar_t wait_cv;

/*
 * Keep the actual condition wait in a helper so callers also exercise
 * interprocedural exemption propagation.
 */
static void
wait_in_exempt_helper(void)
{
	mutex_enter(&wait_lock);
	cv_wait(&wait_cv, &wait_lock);
	mutex_exit(&wait_lock);
}

static void
wait_in_conditional_helper(void)
{
	mutex_enter(&wait_lock);
	cv_wait(&wait_cv, &wait_lock);
	mutex_exit(&wait_lock);
}

void
wait_without_exemption(void)
{
	mutex_enter(&exempt_lock);
	mutex_enter(&wait_lock);
	cv_wait(&wait_cv, &wait_lock);
	mutex_exit(&wait_lock);
	mutex_exit(&exempt_lock);
}

void
wait_with_exemption(void)
{
	mutex_enter(&exempt_lock);
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(exempt_lock))
	wait_in_exempt_helper();
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(exempt_lock))
	mutex_exit(&exempt_lock);
}

void
wait_with_exemption_and_other_lock(void)
{
	mutex_enter(&exempt_lock);
	mutex_enter(&other_lock);
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(exempt_lock))
	mutex_enter(&wait_lock);
	cv_wait(&wait_cv, &wait_lock);
	mutex_exit(&wait_lock);
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(exempt_lock))
	mutex_exit(&other_lock);
	mutex_exit(&exempt_lock);
}

void
wait_after_exemption(void)
{
	mutex_enter(&exempt_lock);
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(exempt_lock))
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(exempt_lock))
	mutex_enter(&wait_lock);
	cv_wait(&wait_cv, &wait_lock);
	mutex_exit(&wait_lock);
	mutex_exit(&exempt_lock);
}

void
wait_with_conditional_exemption(int exempt)
{
	mutex_enter(&exempt_lock);
	if (exempt) {
		_NOTE(HELD_DURING_WAIT_EXEMPT_ON(exempt_lock))
		wait_in_conditional_helper();
		_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(exempt_lock))
	} else {
		wait_in_conditional_helper();
	}
	mutex_exit(&exempt_lock);
}

/* Unheld permissions neither require nor establish a claim. */
static int unheld_permission_data;
_NOTE(MUTEX_PROTECTS_DATA(exempt_lock, unheld_permission_data))

void
wait_with_unheld_permission(void)
{
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(exempt_lock))
	unheld_permission_data = 1;
	wait_in_exempt_helper();
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(exempt_lock))
}

#ifndef __lock_lint
typedef struct krwlock {
	int opaque;
} krwlock_t;
typedef enum krw {
	RW_WRITER,
	RW_READER
} krw_t;
#else
#include <sys/rwlock.h>
#endif

extern void rw_enter(krwlock_t *, krw_t);
extern void rw_exit(krwlock_t *);
static krwlock_t permitted_rwlock;
static int permitted_rwdata;
_NOTE(RWLOCK_PROTECTS_DATA(permitted_rwlock, permitted_rwdata))

/* Reader permission preserves reads but cannot authorize a modifying access. */
int
wait_with_reader_permission(void)
{
	int value;

	rw_enter(&permitted_rwlock, RW_READER);
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(permitted_rwlock))
	wait_in_exempt_helper();
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(permitted_rwlock))
	value = permitted_rwdata;
	permitted_rwdata = 1;
	rw_exit(&permitted_rwlock);
	return (value);
}

void
wait_with_writer_permission(void)
{
	rw_enter(&permitted_rwlock, RW_WRITER);
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(permitted_rwlock))
	wait_in_exempt_helper();
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(permitted_rwlock))
	permitted_rwdata = 2;
	rw_exit(&permitted_rwlock);
}

/* An absent permitted lock must not hide another held lock at the wait. */
void
wait_with_unheld_permission_and_other_lock(void)
{
	mutex_enter(&other_lock);
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(exempt_lock))
	wait_in_exempt_helper();
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(exempt_lock))
	mutex_exit(&other_lock);
}

/* An opaque pointer is not evidence of a claim and requires no predicate. */
void
wait_with_opaque_permission(kmutex_t *lock)
{
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(*lock))
	wait_in_exempt_helper();
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(*lock))
}

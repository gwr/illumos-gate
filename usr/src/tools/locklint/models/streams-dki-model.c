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
 * Model single-module STREAMS framework entry for locklint analysis.
 *
 * MODEL_PREFIX names this model instance.  Installation uses f_flag or
 * cb_flag to select the inner perimeter and sharing modes.  The outer
 * perimeter can stand alone or accompany a queue-pair perimeter.
 * Standalone entry tests still select the perimeter with MODEL_FLAGS.
 * MODEL_MODULE_ENTRY enables exact read- and write-side operation vectors
 * when the command file supplies callback targets for implemented members
 * and no-lock contracts for null members.
 *
 * The accompanying analysis command file supplies policy for the selected
 * unchanged module.  Its target declarations associate indirect qinit and
 * model operation-vector calls with that module's callbacks; discriminant
 * declarations preserve exact dispatch choices across calls; roots select
 * the entry paths to analyze; and entry-lock assertions describe framework
 * state for callbacks that remain independently reachable.  This policy
 * belongs in the command file rather than this shared model or production
 * source because callback names and selected entry paths vary by module.
 */

#include <sys/types.h>
#include <sys/conf.h>
#include <sys/modctl.h>
#include <sys/note.h>
#include <sys/stream.h>
#include <sys/synch.h>

#ifndef MODEL_PREFIX
#define	MODEL_PREFIX	locklint_
#endif

#ifndef MODEL_FLAGS
#define	MODEL_FLAGS	D_MP
#endif

/*
 * MODEL_FLAGS must follow devflg_to_qflag() in os/strsubr.c.  Start with
 * D_MP, then choose no inner perimeter or one scope: D_MTPERQ per queue,
 * D_MTQPAIR per pair, or D_MTPERMOD across the module's instances.
 * D_MTPERMOD encodes both scope bits; OR-ing D_MTPERQ and D_MTQPAIR selects
 * module-wide scope, not two independent perimeters.  D_MTOUTPERIM may be
 * added to D_MP alone or queue/queue-pair scope, but not D_MTPERMOD.  The
 * outer perimeter is shared across the module's instances.
 *
 * Inner entry is normally writer-held.  D_MTPUTSHARED selects shared put
 * entry and requires an inner perimeter.  _D_MTOCSHARED and _D_MTCBSHARED
 * select shared open/close and callback entry, respectively; both require
 * D_MTPUTSHARED.  _D_MTSVCSHARED selects shared service entry and requires
 * both D_MTPERMOD and D_MTPUTSHARED.  Queue/queue-pair service stays exclusive.
 * Normal outer entry is reader-held.  D_MTOCEXCL selects outer writer entry
 * for open/close and requires D_MTOUTPERIM.
 *
 * Configuration checks below are partial.  An analyzable synthetic lock
 * sequence does not establish a valid illumos configuration; model acceptance
 * alone is not evidence that a flag combination is supported by the kernel.
 */

#if defined(MODEL_MODULE_LIFECYCLE) && !defined(MODEL_MODULE_ENTRY)
#error "MODEL_MODULE_LIFECYCLE requires MODEL_MODULE_ENTRY"
#endif

#define	MODEL_CAT_(left, right)	left##right
#define	MODEL_CAT(left, right)	MODEL_CAT_(left, right)
#define	MODEL_NAME(name)	MODEL_CAT(MODEL_PREFIX, name)

/*
 * A per-queue perimeter has the queue address as its model-only lock
 * identity.  The cast is analyzed but never executed; it avoids a runtime
 * instance map while preserving aliases and distinguishing different queues.
 */
#define	MODEL_PERQ_LOCK(q)	((krwlock_t *)(void *)(q))

struct MODEL_NAME(qpair) {
	krwlock_t perimeter;
	queue_t read_queue;
	queue_t write_queue;
	int flags;
};

_NOTE(TRACK_VALUE(MODEL_NAME(qpair)::flags))

/* QREADR is fixed for the life of the pair.  Other flags may change. */
_NOTE(KNOWN_FLAGS(MODEL_NAME(qpair)::read_queue.q_flag, QREADR, QREADR))
_NOTE(KNOWN_FLAGS(MODEL_NAME(qpair)::write_queue.q_flag, QREADR, 0))

/*
 * Model a single linkage entry.  The command file selects the equivalent
 * of mod_installstrmod() or mod_installdrv() for MODL_INSTALL().
 */
_NOTE(TRACK_VALUE(modlinkage::ml_linkage))
_NOTE(TRACK_VALUE(modlstrmod::strmod_fmodsw))
_NOTE(TRACK_VALUE(fmodsw::f_flag))
_NOTE(TRACK_VALUE(fmodsw::f_str))
_NOTE(TRACK_VALUE(modldrv::drv_dev_ops))
_NOTE(TRACK_VALUE(dev_ops::devo_cb_ops))
_NOTE(TRACK_VALUE(cb_ops::cb_flag))
_NOTE(TRACK_VALUE(cb_ops::cb_str))

struct MODEL_NAME(install_ops) {
	int (*install)(void *);
};

static struct MODEL_NAME(install_ops) MODEL_NAME(install_ops);

int
mod_install(struct modlinkage *modlp)
{
	if (modlp->ml_linkage[0] == NULL)
		return (-1);
	return ((*MODEL_NAME(install_ops).install)(modlp->ml_linkage[0]));
}

#ifdef MODEL_MODULE_ENTRY
/*
 * Side-specific operation-vector entry uses a direct member call so command
 * policy can bind its exact target.  These expressions retain the concrete
 * inner-perimeter identity around that call without forwarding the callback
 * through another function.
 */
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTQPAIR
#define	MODEL_MODULE_HAS_INNER	1
#define	MODEL_READ_INNER_LOCK(q) \
	(&((struct MODEL_NAME(qpair) *)((char *)(q) - \
	    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue)))->perimeter)
#define	MODEL_WRITE_INNER_LOCK(q) \
	(&((struct MODEL_NAME(qpair) *)((char *)(q) - \
	    __builtin_offsetof(struct MODEL_NAME(qpair), write_queue)))->perimeter)
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
#define	MODEL_MODULE_HAS_INNER	1
#define	MODEL_READ_INNER_LOCK(q)	MODEL_PERQ_LOCK(q)
#define	MODEL_WRITE_INNER_LOCK(q)	MODEL_PERQ_LOCK(q)
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD
#define	MODEL_MODULE_HAS_INNER	1
#define	MODEL_READ_INNER_LOCK(q)	(&MODEL_NAME(inner))
#define	MODEL_WRITE_INNER_LOCK(q)	(&MODEL_NAME(inner))
#else
#define	MODEL_MODULE_HAS_INNER	0
#endif

#if (MODEL_FLAGS & D_MTPUTSHARED) != 0
#define	MODEL_PUT_INNER_MODE	RW_READER
#else
#define	MODEL_PUT_INNER_MODE	RW_WRITER
#endif

#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD && \
    (MODEL_FLAGS & _D_MTSVCSHARED) != 0
#define	MODEL_SERVICE_INNER_MODE	RW_READER
#else
#define	MODEL_SERVICE_INNER_MODE	RW_WRITER
#endif

#if (MODEL_FLAGS & _D_MTOCSHARED) != 0
#define	MODEL_OPENCLOSE_INNER_MODE	RW_READER
#else
#define	MODEL_OPENCLOSE_INNER_MODE	RW_WRITER
#endif

/*
 * Distinct model operation-vector types let command policy associate
 * callbacks with one queue side without changing the production qinit
 * objects or the linkage of their static functions.
 */
struct MODEL_NAME(read_ops) {
	int (*qi_putp)(queue_t *, mblk_t *);
	int (*qi_srvp)(queue_t *);
	int (*qi_qopen)(queue_t *, dev_t *, int, int, cred_t *);
	int (*qi_qclose)(queue_t *, int, cred_t *);
};

struct MODEL_NAME(write_ops) {
	int (*qi_putp)(queue_t *, mblk_t *);
	int (*qi_srvp)(queue_t *);
	int (*qi_qopen)(queue_t *, dev_t *, int, int, cred_t *);
	int (*qi_qclose)(queue_t *, int, cred_t *);
};
#endif

krwlock_t MODEL_NAME(inner);
krwlock_t MODEL_NAME(outer);
static struct qinit *MODEL_NAME(qinit);
#ifdef MODEL_MODULE_ENTRY
static struct MODEL_NAME(read_ops) MODEL_NAME(read_ops);
static struct MODEL_NAME(write_ops) MODEL_NAME(write_ops);
static struct MODEL_NAME(qpair) MODEL_NAME(module_pair);
#endif
static queue_t MODEL_NAME(queue);
static mblk_t MODEL_NAME(message);
static dev_t MODEL_NAME(device);
static cred_t *MODEL_NAME(credential);
static volatile int MODEL_NAME(call_direct);
static volatile timeout_id_t MODEL_NAME(timeout_id);
static volatile bufcall_id_t MODEL_NAME(bufcall_id);
static kmutex_t MODEL_NAME(qprocsoff_mutex);
static kcondvar_t MODEL_NAME(qprocsoff_cv);
static kmutex_t MODEL_NAME(qcancel_mutex);
static kcondvar_t MODEL_NAME(qcancel_cv);
static volatile clock_t MODEL_NAME(quntimeout_result);

#ifdef MODEL_MODULE_LIFECYCLE
static void MODEL_NAME(module_enabled)(queue_t *);
#endif

/*
 * The read queue immediately precedes the write queue.  Use explicit
 * branches so each return preserves a constant displacement from q.
 */
queue_t *
RD(queue_t *q)
{
	if (q->q_flag & QREADR)
		return (q);
	return (q - 1);
}

queue_t *
WR(queue_t *q)
{
	if (q->q_flag & QREADR)
		return (q + 1);
	return (q);
}

queue_t *
OTHERQ(queue_t *q)
{
	if (q->q_flag & QREADR)
		return (q + 1);
	return (q - 1);
}

/*
 * Enabling queue processing has no caller-visible lock or blocking effect.
 * A complete module analysis also starts independently scheduled put and
 * service entry for the exact queue pair.
 */
void
qprocson(queue_t *q)
{
#ifdef MODEL_MODULE_LIFECYCLE
	MODEL_NAME(module_enabled)(q);
#endif
}

/*
 * Disabling queue processing can wait for active put and service procedures
 * to drain.  A private wait preserves every lock retained by the caller
 * without exposing STREAMS implementation locks as part of the model.  The
 * scoped exemptions permit only the selected framework perimeters across
 * that wait.  With installed flags, close can hold the read queue, pair,
 * module or outer perimeter.  Exemptions for absent locks have no effect.
 */
#if defined(MODEL_MODULE_LIFECYCLE) && \
	(MODEL_FLAGS & D_MTPERMOD) != D_MTPERMOD
#define	MODEL_WAIT_INSTANCE	1
static void
MODEL_NAME(qprocsoff_wait)(krwlock_t *instance_perimeter)
#else
#define	MODEL_WAIT_INSTANCE	0
static void
MODEL_NAME(qprocsoff_wait)(void)
#endif
{
	mutex_enter(&MODEL_NAME(qprocsoff_mutex));
#if defined(MODEL_MODULE_LIFECYCLE) || (MODEL_FLAGS & D_MTOUTPERIM) != 0
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(MODEL_NAME(outer)))
#endif
#if defined(MODEL_MODULE_LIFECYCLE) || (MODEL_FLAGS & D_MTPERMOD) == D_MTPERMOD
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(MODEL_NAME(inner)))
#endif
#if MODEL_WAIT_INSTANCE
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(*instance_perimeter))
#endif
	cv_wait(&MODEL_NAME(qprocsoff_cv), &MODEL_NAME(qprocsoff_mutex));
#if MODEL_WAIT_INSTANCE
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(*instance_perimeter))
#endif
#if defined(MODEL_MODULE_LIFECYCLE) || (MODEL_FLAGS & D_MTPERMOD) == D_MTPERMOD
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(MODEL_NAME(inner)))
#endif
#if defined(MODEL_MODULE_LIFECYCLE) || (MODEL_FLAGS & D_MTOUTPERIM) != 0
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(MODEL_NAME(outer)))
#endif
	mutex_exit(&MODEL_NAME(qprocsoff_mutex));
}

void
qprocsoff(queue_t *q)
{
#if MODEL_WAIT_INSTANCE && (MODEL_FLAGS & D_MTPERMOD) != D_MTPERQ
	struct MODEL_NAME(qpair) *pair =
	    (void *)((char *)q -
	    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue));

	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(*MODEL_PERQ_LOCK(q)))
	MODEL_NAME(qprocsoff_wait)(&pair->perimeter);
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(*MODEL_PERQ_LOCK(q)))
#elif MODEL_WAIT_INSTANCE
	MODEL_NAME(qprocsoff_wait)(MODEL_PERQ_LOCK(q));
#else
	MODEL_NAME(qprocsoff_wait)();
#endif
}

static void MODEL_NAME(qpair_qwriter_invoke)(queue_t *, mblk_t *,
    void (*)(queue_t *, mblk_t *));
void MODEL_NAME(qpair_qwriter)(queue_t *, mblk_t *,
    void (*)(queue_t *, mblk_t *));

/*
 * Use QREADR to locate the D_MTQPAIR perimeter and pass the original
 * queue to the PERIM_INNER callback.
 */
static void
MODEL_NAME(qpair_qwriter_invoke)(queue_t *q, mblk_t *mp,
    void (*func)(queue_t *, mblk_t *))
{
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTQPAIR
	if (q->q_flag & QREADR) {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue));

		rw_enter(&pair->perimeter, RW_WRITER);
		(*func)(q, mp);
		rw_exit(&pair->perimeter);
	} else {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), write_queue));

		rw_enter(&pair->perimeter, RW_WRITER);
		(*func)(q, mp);
		rw_exit(&pair->perimeter);
	}
#else
	(*func)(q, mp);
#endif
}

/*
 * Invoke qwriter under the selected exclusive perimeter.  Queue-pair
 * entry uses the pair containing the queue, per-queue entry uses the
 * queue address, and module-wide entry uses the synthetic perimeter.
 */
static void
MODEL_NAME(qwriter_invoke)(queue_t *q, mblk_t *mp, void (*func)(),
    int perimeter)
{
	if (perimeter == PERIM_INNER) {
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTQPAIR
		MODEL_NAME(qpair_qwriter_invoke)(q, mp,
		    (void (*)(queue_t *, mblk_t *))func);
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
		rw_enter(MODEL_PERQ_LOCK(q), RW_WRITER);
		(*func)(q, mp);
		rw_exit(MODEL_PERQ_LOCK(q));
#else
		rw_enter(&MODEL_NAME(inner), RW_WRITER);
		(*func)(q, mp);
		rw_exit(&MODEL_NAME(inner));
#endif
	} else {
		rw_enter(&MODEL_NAME(outer), RW_WRITER);
		(*func)(q, mp);
		rw_exit(&MODEL_NAME(outer));
	}
}

/*
 * Deferred qwriter entry retains exact arguments but not locks held by the
 * scheduling thread.
 */
static void
MODEL_NAME(qwriter_deferred)(queue_t *q, mblk_t *mp, void (*func)(),
    int perimeter)
{
	MODEL_NAME(qwriter_invoke)(q, mp, func, perimeter);
}

_NOTE(ASYNC_ENTRY(MODEL_NAME(qwriter_deferred)))

/*
 * Model qwriter's possible immediate and deferred callback execution.
 * For D_MTQPAIR, QREADR identifies the queue's side within the pair.
 * Inner entry tries to upgrade its reader claim.  Success retains writer
 * ownership until the enclosing framework entry exits.  Failure preserves
 * the reader claim and schedules fresh asynchronous entry.  Already-exclusive
 * entry needs neither another acquisition nor deferred execution.
 * Acquiring/releasing around an immediate inner callback would lose the
 * enclosing entry's claim, including during nested inner qwriter calls.
 * Outer-only entry instead restores its reader claim after immediate
 * execution.  An existing outer writer claim requires deferred execution.
 */
void
qwriter(queue_t *q, mblk_t *mp, void (*func)(), int perimeter)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0 && \
	(MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == 0
	if (perimeter == PERIM_OUTER) {
		if (MODEL_NAME(call_direct) &&
		    !rw_write_held(&MODEL_NAME(outer)) &&
		    rw_tryupgrade(&MODEL_NAME(outer))) {
			(*func)(q, mp);
			rw_downgrade(&MODEL_NAME(outer));
		} else {
			MODEL_NAME(qwriter_deferred)(q, mp, func, perimeter);
		}
		return;
	}
#endif
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTQPAIR
	if (perimeter == PERIM_INNER) {
		MODEL_NAME(qpair_qwriter)(q, mp,
		    (void (*)(queue_t *, mblk_t *))func);
		return;
	}
#endif
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD || \
	(MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
	if (perimeter == PERIM_INNER) {
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
		if (rw_write_held(MODEL_PERQ_LOCK(q)) ||
		    rw_tryupgrade(MODEL_PERQ_LOCK(q))) {
#else
		if (rw_write_held(&MODEL_NAME(inner)) ||
		    rw_tryupgrade(&MODEL_NAME(inner))) {
#endif
			(*func)(q, mp);
		} else {
			MODEL_NAME(qwriter_deferred)(q, mp, func, perimeter);
		}
		return;
	}
#endif
	if (MODEL_NAME(call_direct))
		MODEL_NAME(qwriter_invoke)(q, mp, func, perimeter);
	MODEL_NAME(qwriter_deferred)(q, mp, func, perimeter);
}

/*
 * Deferred qwriter execution retains the call's queue, message, and
 * callback bindings but starts without locks held by the scheduling thread.
 */
static void
MODEL_NAME(qpair_qwriter_deferred)(queue_t *q, mblk_t *mp,
    void (*func)(queue_t *, mblk_t *))
{
	MODEL_NAME(qpair_qwriter_invoke)(q, mp, func);
}

_NOTE(ASYNC_ENTRY(MODEL_NAME(qpair_qwriter_deferred)))

/*
 * Model qwriter's immediate upgrade or deferred PERIM_INNER callback for
 * D_MTQPAIR.  Derive each side separately to preserve the containing pair's
 * identity.  Only deferred execution acquires a fresh perimeter claim;
 * immediate writer ownership lasts until the enclosing entry exits.
 */
void
MODEL_NAME(qpair_qwriter)(queue_t *q, mblk_t *mp,
    void (*func)(queue_t *, mblk_t *))
{
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTQPAIR
	if (q->q_flag & QREADR) {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue));

		if (rw_write_held(&pair->perimeter) ||
		    rw_tryupgrade(&pair->perimeter)) {
			(*func)(q, mp);
		} else {
			MODEL_NAME(qpair_qwriter_deferred)(q, mp, func);
		}
	} else {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), write_queue));

		if (rw_write_held(&pair->perimeter) ||
		    rw_tryupgrade(&pair->perimeter)) {
			(*func)(q, mp);
		} else {
			MODEL_NAME(qpair_qwriter_deferred)(q, mp, func);
		}
	}
#else
	if (MODEL_NAME(call_direct))
		MODEL_NAME(qpair_qwriter_invoke)(q, mp, func);
	MODEL_NAME(qpair_qwriter_deferred)(q, mp, func);
#endif
}

#if (MODEL_FLAGS & _D_MTCBSHARED) != 0
#define	MODEL_QCALLBACK_INNER_MODE	RW_READER
#else
#define	MODEL_QCALLBACK_INNER_MODE	RW_WRITER
#endif

/*
 * Use the registration queue's side to locate its D_MTQPAIR perimeter.
 */
static void
MODEL_NAME(qpair_qcallback_invoke)(queue_t *q, void (*func)(void *),
    void *argument)
{
	if (q->q_flag & QREADR) {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue));

		rw_enter(&pair->perimeter, MODEL_QCALLBACK_INNER_MODE);
		(*func)(argument);
		rw_exit(&pair->perimeter);
	} else {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), write_queue));

		rw_enter(&pair->perimeter, MODEL_QCALLBACK_INNER_MODE);
		(*func)(argument);
		rw_exit(&pair->perimeter);
	}
}

/*
 * Enter a qtimeout() or qbufcall() callback under the queue-associated
 * perimeter.  The outer perimeter is always shared.  _D_MTCBSHARED selects
 * shared inner entry.  For D_MTQPAIR, use the registration queue's QREADR
 * bit to locate the pair.  The callback argument may be a different queue.
 * If the side is unknown, both paths remain reachable.
 */
static void
MODEL_NAME(qcallback_invoke)(queue_t *q, void (*func)(void *),
    void *argument)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTQPAIR
	MODEL_NAME(qpair_qcallback_invoke)(q, func, argument);
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
	rw_enter(MODEL_PERQ_LOCK(q), MODEL_QCALLBACK_INNER_MODE);
	(*func)(argument);
	rw_exit(MODEL_PERQ_LOCK(q));
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD
	rw_enter(&MODEL_NAME(inner), MODEL_QCALLBACK_INNER_MODE);
	(*func)(argument);
	rw_exit(&MODEL_NAME(inner));
#else
	(*func)(argument);
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

/*
 * A queue-bound callback retains its callback, argument, and queue bindings,
 * but starts independently of all locks held by the scheduling thread.
 */
static void
MODEL_NAME(qcallback_deferred)(queue_t *q, void (*func)(void *),
    void *argument)
{
	MODEL_NAME(qcallback_invoke)(q, func, argument);
}

_NOTE(ASYNC_ENTRY(MODEL_NAME(qcallback_deferred)))

timeout_id_t
qtimeout(queue_t *q, void (*func)(void *), void *argument, clock_t ticks)
{
	(void) ticks;
	MODEL_NAME(qcallback_deferred)(q, func, argument);
	return (MODEL_NAME(timeout_id));
}

/*
 * Both cancellation APIs can block on another cancellation or callback
 * completion.  A private condition wait exposes the ordinary caller-lock
 * obligation without changing caller ownership.
 * qcallbwrapper can bypass entry for a matching cancellation while blocked
 * on the registered syncq.  Exempt tracked reader or writer claims on
 * the selected inner perimeter and the module's outer perimeter.
 * An unheld lock needs no exemption.
 * Other perimeters and driver locks remain diagnostic because an already
 * executing callback may need them.
 * The bypass is not a guarantee against request-level reentrant cancellation
 * cycles.
 */
static void
MODEL_NAME(qcancel_block)(krwlock_t *inner)
{
	(void) inner;
	mutex_enter(&MODEL_NAME(qcancel_mutex));
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(MODEL_NAME(outer)))
#endif
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) != 0
	_NOTE(HELD_DURING_WAIT_EXEMPT_ON(*inner))
#endif
	cv_wait(&MODEL_NAME(qcancel_cv), &MODEL_NAME(qcancel_mutex));
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) != 0
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(*inner))
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	_NOTE(HELD_DURING_WAIT_EXEMPT_OFF(MODEL_NAME(outer)))
#endif
	mutex_exit(&MODEL_NAME(qcancel_mutex));
}

/*
 * Pass the lock as a formal parameter so the wait annotations use the
 * caller's lock identity, including the offset recovered through RD().
 */
static void
MODEL_NAME(qcancel_wait)(queue_t *q)
{
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTQPAIR
	queue_t *rq = RD(q);
	struct MODEL_NAME(qpair) *pair = (void *)((char *)rq -
	    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue));

	MODEL_NAME(qcancel_block)(&pair->perimeter);
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
	MODEL_NAME(qcancel_block)(MODEL_PERQ_LOCK(q));
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD
	(void) q;
	MODEL_NAME(qcancel_block)(&MODEL_NAME(inner));
#else
	(void) q;
	MODEL_NAME(qcancel_block)(NULL);
#endif
}

/*
 * IDs and return values do not suppress independently reachable callbacks or
 * establish lifetime ordering; keep the clock_t result unconstrained.
 */
clock_t
quntimeout(queue_t *q, timeout_id_t id)
{
	(void) id;
	MODEL_NAME(qcancel_wait)(q);
	return (MODEL_NAME(quntimeout_result));
}

bufcall_id_t
qbufcall(queue_t *q, size_t size, uint_t priority, void (*func)(void *),
    void *argument)
{
	(void) size;
	(void) priority;
	MODEL_NAME(qcallback_deferred)(q, func, argument);
	return (MODEL_NAME(bufcall_id));
}

/* Cancellation retains caller locks without removing callback entry paths. */
void
qunbufcall(queue_t *q, bufcall_id_t id)
{
	(void) id;
	MODEL_NAME(qcancel_wait)(q);
}

/*
 * Enter the selected module's put procedure from the framework, establishing
 * its configured perimeter state.  Outbound putnext delivery must not use
 * this sequence because the selected module does not own the destination's
 * perimeter.
 */
static void
MODEL_NAME(put_entry)(struct qinit *qinit, queue_t *q, mblk_t *mp)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
#if (MODEL_FLAGS & D_MTPUTSHARED) != 0
	rw_enter(MODEL_PERQ_LOCK(q), RW_READER);
#else
	rw_enter(MODEL_PERQ_LOCK(q), RW_WRITER);
#endif
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD
#if (MODEL_FLAGS & D_MTPUTSHARED) != 0
	rw_enter(&MODEL_NAME(inner), RW_READER);
#else
	rw_enter(&MODEL_NAME(inner), RW_WRITER);
#endif
#endif
	(*qinit->qi_putp)(q, mp);
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
	rw_exit(MODEL_PERQ_LOCK(q));
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD
	rw_exit(&MODEL_NAME(inner));
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

void
MODEL_NAME(put)(void)
{
	MODEL_NAME(put_entry)(MODEL_NAME(qinit), &MODEL_NAME(queue),
	    &MODEL_NAME(message));
}

/*
 * Enter a D_MTQPAIR put procedure under the perimeter shared by the concrete
 * read and write queues, nested inside the optional module outer perimeter.
 * Branch-local fixed offsets preserve both the exact queue passed to the
 * callback and the identity of its containing pair.
 */
void
MODEL_NAME(qpair_put)(queue_t *q, int side,
    int (*putp)(queue_t *, mblk_t *), mblk_t *mp)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTQPAIR
	if (side == 0) {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue));

#if (MODEL_FLAGS & D_MTPUTSHARED) != 0
		rw_enter(&pair->perimeter, RW_READER);
#else
		rw_enter(&pair->perimeter, RW_WRITER);
#endif
		(*putp)(q, mp);
		rw_exit(&pair->perimeter);
	} else {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), write_queue));

#if (MODEL_FLAGS & D_MTPUTSHARED) != 0
		rw_enter(&pair->perimeter, RW_READER);
#else
		rw_enter(&pair->perimeter, RW_WRITER);
#endif
		(*putp)(q, mp);
		rw_exit(&pair->perimeter);
	}
#else
	(*putp)(q, mp);
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

/*
 * Model putnext's possible immediate downstream put procedure without adding
 * perimeter ownership.  Caller-held locks remain visible through the call;
 * neighboring-module perimeters are outside the selected-module boundary.
 * Registered qi_putp procedures retain independent entry contexts for later
 * delivery when the analysis policy enables those roots.
 */
void
putnext(queue_t *q, mblk_t *mp)
{
	queue_t *next = q->q_next;

	if (MODEL_NAME(call_direct))
		(*next->q_qinfo->qi_putp)(next, mp);
}

/*
 * Enter a D_MTQPAIR service procedure as a writer under the perimeter shared
 * by the concrete read and write queues, nested inside the optional module
 * outer perimeter.  STREAMS does not support shared service entry for
 * queue-pair perimeters.
 */
void
MODEL_NAME(qpair_service)(queue_t *q, int side, int (*srvp)(queue_t *))
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTQPAIR
	if (side == 0) {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue));

		rw_enter(&pair->perimeter, RW_WRITER);
		(*srvp)(q);
		rw_exit(&pair->perimeter);
	} else {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), write_queue));

		rw_enter(&pair->perimeter, RW_WRITER);
		(*srvp)(q);
		rw_exit(&pair->perimeter);
	}
#else
	(*srvp)(q);
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

/*
 * Model framework service-procedure entry using the module's selected inner
 * mode and shared outer-perimeter entry.
 */
void
MODEL_NAME(service)(void)
{
	queue_t *q = &MODEL_NAME(queue);

#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
	rw_enter(MODEL_PERQ_LOCK(q), RW_WRITER);
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD
#if (MODEL_FLAGS & _D_MTSVCSHARED) != 0
	rw_enter(&MODEL_NAME(inner), RW_READER);
#else
	rw_enter(&MODEL_NAME(inner), RW_WRITER);
#endif
#endif
	(*MODEL_NAME(qinit)->qi_srvp)(q);
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
	rw_exit(MODEL_PERQ_LOCK(q));
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD
	rw_exit(&MODEL_NAME(inner));
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

/*
 * Enter a D_MTQPAIR open procedure under the perimeter shared by the
 * concrete read and write queues, nested inside the optional module outer
 * perimeter.  Branch-local fixed offsets preserve the pair identity while
 * the original queue is passed to the callback.
 */
void
MODEL_NAME(qpair_open)(queue_t *q, int side,
    int (*openp)(queue_t *, dev_t *, int, int, cred_t *), dev_t *devp,
    int oflag, int sflag, cred_t *credp)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
#if (MODEL_FLAGS & D_MTOCEXCL) != 0
	rw_enter(&MODEL_NAME(outer), RW_WRITER);
#else
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#endif
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTQPAIR
	if (side == 0) {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue));

#if (MODEL_FLAGS & _D_MTOCSHARED) != 0
		rw_enter(&pair->perimeter, RW_READER);
#else
		rw_enter(&pair->perimeter, RW_WRITER);
#endif
		(*openp)(q, devp, oflag, sflag, credp);
		rw_exit(&pair->perimeter);
	} else {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), write_queue));

#if (MODEL_FLAGS & _D_MTOCSHARED) != 0
		rw_enter(&pair->perimeter, RW_READER);
#else
		rw_enter(&pair->perimeter, RW_WRITER);
#endif
		(*openp)(q, devp, oflag, sflag, credp);
		rw_exit(&pair->perimeter);
	}
#else
	(*openp)(q, devp, oflag, sflag, credp);
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

/*
 * Enter a D_MTQPAIR close procedure under the same pair-relative perimeter
 * and inner and outer modes as open entry.
 */
void
MODEL_NAME(qpair_close)(queue_t *q, int side,
    int (*closep)(queue_t *, int, cred_t *), int flag, cred_t *credp)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
#if (MODEL_FLAGS & D_MTOCEXCL) != 0
	rw_enter(&MODEL_NAME(outer), RW_WRITER);
#else
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#endif
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTQPAIR
	if (side == 0) {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue));

#if (MODEL_FLAGS & _D_MTOCSHARED) != 0
		rw_enter(&pair->perimeter, RW_READER);
#else
		rw_enter(&pair->perimeter, RW_WRITER);
#endif
		(*closep)(q, flag, credp);
		rw_exit(&pair->perimeter);
	} else {
		struct MODEL_NAME(qpair) *pair =
		    (void *)((char *)q -
		    __builtin_offsetof(struct MODEL_NAME(qpair), write_queue));

#if (MODEL_FLAGS & _D_MTOCSHARED) != 0
		rw_enter(&pair->perimeter, RW_READER);
#else
		rw_enter(&pair->perimeter, RW_WRITER);
#endif
		(*closep)(q, flag, credp);
		rw_exit(&pair->perimeter);
	}
#else
	(*closep)(q, flag, credp);
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

/*
 * Model framework open-procedure entry using the open/close-specific inner
 * and outer modes.
 */
void
MODEL_NAME(open)(void)
{
	queue_t *q = &MODEL_NAME(queue);

#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
#if (MODEL_FLAGS & D_MTOCEXCL) != 0
	rw_enter(&MODEL_NAME(outer), RW_WRITER);
#else
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#endif
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
#if (MODEL_FLAGS & _D_MTOCSHARED) != 0
	rw_enter(MODEL_PERQ_LOCK(q), RW_READER);
#else
	rw_enter(MODEL_PERQ_LOCK(q), RW_WRITER);
#endif
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD
#if (MODEL_FLAGS & _D_MTOCSHARED) != 0
	rw_enter(&MODEL_NAME(inner), RW_READER);
#else
	rw_enter(&MODEL_NAME(inner), RW_WRITER);
#endif
#endif
	(*MODEL_NAME(qinit)->qi_qopen)(q, &MODEL_NAME(device), 0, 0,
	    MODEL_NAME(credential));
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
	rw_exit(MODEL_PERQ_LOCK(q));
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD
	rw_exit(&MODEL_NAME(inner));
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

/*
 * Model framework close-procedure entry using the open/close-specific inner
 * and outer modes.
 */
void
MODEL_NAME(close)(void)
{
	queue_t *q = &MODEL_NAME(queue);

#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
#if (MODEL_FLAGS & D_MTOCEXCL) != 0
	rw_enter(&MODEL_NAME(outer), RW_WRITER);
#else
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#endif
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
#if (MODEL_FLAGS & _D_MTOCSHARED) != 0
	rw_enter(MODEL_PERQ_LOCK(q), RW_READER);
#else
	rw_enter(MODEL_PERQ_LOCK(q), RW_WRITER);
#endif
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD
#if (MODEL_FLAGS & _D_MTOCSHARED) != 0
	rw_enter(&MODEL_NAME(inner), RW_READER);
#else
	rw_enter(&MODEL_NAME(inner), RW_WRITER);
#endif
#endif
	(*MODEL_NAME(qinit)->qi_qclose)(q, 0, MODEL_NAME(credential));
#if (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERQ
	rw_exit(MODEL_PERQ_LOCK(q));
#elif (MODEL_FLAGS & (D_MTPERQ | D_MTQPAIR)) == D_MTPERMOD
	rw_exit(&MODEL_NAME(inner));
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

#ifdef MODEL_MODULE_ENTRY
/*
 * Enter one callback selected from the model-only read operation vector.
 * D_MTQPAIR uses the concrete read side; other inner-perimeter modes use
 * their ordinary queue- or module-relative entry.
 */
static void
MODEL_NAME(read_put)(queue_t *q, mblk_t *mp)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#if MODEL_MODULE_HAS_INNER
	rw_enter(MODEL_READ_INNER_LOCK(q), MODEL_PUT_INNER_MODE);
#endif
	(*MODEL_NAME(read_ops).qi_putp)(q, mp);
#if MODEL_MODULE_HAS_INNER
	rw_exit(MODEL_READ_INNER_LOCK(q));
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

static void
MODEL_NAME(read_service)(queue_t *q)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#if MODEL_MODULE_HAS_INNER
	rw_enter(MODEL_READ_INNER_LOCK(q), MODEL_SERVICE_INNER_MODE);
#endif
	(*MODEL_NAME(read_ops).qi_srvp)(q);
#if MODEL_MODULE_HAS_INNER
	rw_exit(MODEL_READ_INNER_LOCK(q));
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

static void
MODEL_NAME(read_open)(queue_t *q, dev_t *devp, int oflag, int sflag,
    cred_t *credp)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
#if (MODEL_FLAGS & D_MTOCEXCL) != 0
	rw_enter(&MODEL_NAME(outer), RW_WRITER);
#else
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#endif
#if MODEL_MODULE_HAS_INNER
	rw_enter(MODEL_READ_INNER_LOCK(q), MODEL_OPENCLOSE_INNER_MODE);
#endif
	(*MODEL_NAME(read_ops).qi_qopen)(q, devp, oflag, sflag, credp);
#if MODEL_MODULE_HAS_INNER
	rw_exit(MODEL_READ_INNER_LOCK(q));
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

static void
MODEL_NAME(read_close)(queue_t *q, int flag, cred_t *credp)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
#if (MODEL_FLAGS & D_MTOCEXCL) != 0
	rw_enter(&MODEL_NAME(outer), RW_WRITER);
#else
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#endif
#if MODEL_MODULE_HAS_INNER
	rw_enter(MODEL_READ_INNER_LOCK(q), MODEL_OPENCLOSE_INNER_MODE);
#endif
	(*MODEL_NAME(read_ops).qi_qclose)(q, flag, credp);
#if MODEL_MODULE_HAS_INNER
	rw_exit(MODEL_READ_INNER_LOCK(q));
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

/*
 * Enter one callback selected from the model-only write operation vector.
 * The read and write vector types deliberately remain distinct command-file
 * target selectors.
 */
static void
MODEL_NAME(write_put)(queue_t *q, mblk_t *mp)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#if MODEL_MODULE_HAS_INNER
	rw_enter(MODEL_WRITE_INNER_LOCK(q), MODEL_PUT_INNER_MODE);
#endif
	(*MODEL_NAME(write_ops).qi_putp)(q, mp);
#if MODEL_MODULE_HAS_INNER
	rw_exit(MODEL_WRITE_INNER_LOCK(q));
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

static void
MODEL_NAME(write_service)(queue_t *q)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#if MODEL_MODULE_HAS_INNER
	rw_enter(MODEL_WRITE_INNER_LOCK(q), MODEL_SERVICE_INNER_MODE);
#endif
	(*MODEL_NAME(write_ops).qi_srvp)(q);
#if MODEL_MODULE_HAS_INNER
	rw_exit(MODEL_WRITE_INNER_LOCK(q));
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

static void
MODEL_NAME(write_open)(queue_t *q, dev_t *devp, int oflag, int sflag,
    cred_t *credp)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
#if (MODEL_FLAGS & D_MTOCEXCL) != 0
	rw_enter(&MODEL_NAME(outer), RW_WRITER);
#else
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#endif
#if MODEL_MODULE_HAS_INNER
	rw_enter(MODEL_WRITE_INNER_LOCK(q), MODEL_OPENCLOSE_INNER_MODE);
#endif
	(*MODEL_NAME(write_ops).qi_qopen)(q, devp, oflag, sflag, credp);
#if MODEL_MODULE_HAS_INNER
	rw_exit(MODEL_WRITE_INNER_LOCK(q));
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

static void
MODEL_NAME(write_close)(queue_t *q, int flag, cred_t *credp)
{
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
#if (MODEL_FLAGS & D_MTOCEXCL) != 0
	rw_enter(&MODEL_NAME(outer), RW_WRITER);
#else
	rw_enter(&MODEL_NAME(outer), RW_READER);
#endif
#endif
#if MODEL_MODULE_HAS_INNER
	rw_enter(MODEL_WRITE_INNER_LOCK(q), MODEL_OPENCLOSE_INNER_MODE);
#endif
	(*MODEL_NAME(write_ops).qi_qclose)(q, flag, credp);
#if MODEL_MODULE_HAS_INNER
	rw_exit(MODEL_WRITE_INNER_LOCK(q));
#endif
#if (MODEL_FLAGS & D_MTOUTPERIM) != 0
	rw_exit(&MODEL_NAME(outer));
#endif
}

/*
 * Exercise every configured queue-side operation for one concrete module
 * instance.  Analysis policy declares this static function as a root only
 * when validating complete operation-vector entry.
 */
static void
MODEL_NAME(module_entry)(void)
{
	MODEL_NAME(read_put)(&MODEL_NAME(module_pair).read_queue,
	    &MODEL_NAME(message));
	MODEL_NAME(write_put)(&MODEL_NAME(module_pair).write_queue,
	    &MODEL_NAME(message));
	MODEL_NAME(read_service)(&MODEL_NAME(module_pair).read_queue);
	MODEL_NAME(write_service)(&MODEL_NAME(module_pair).write_queue);
	MODEL_NAME(read_open)(&MODEL_NAME(module_pair).read_queue,
	    &MODEL_NAME(device), 0, 0, MODEL_NAME(credential));
	MODEL_NAME(write_open)(&MODEL_NAME(module_pair).write_queue,
	    &MODEL_NAME(device), 0, 0, MODEL_NAME(credential));
	MODEL_NAME(read_close)(&MODEL_NAME(module_pair).read_queue, 0,
	    MODEL_NAME(credential));
	MODEL_NAME(write_close)(&MODEL_NAME(module_pair).write_queue, 0,
	    MODEL_NAME(credential));
}

#ifdef MODEL_MODULE_LIFECYCLE
/*
 * Sparse expands these inline calls before locklint analysis.  This keeps
 * the installed flags visible in the caller and the store to pair->flags
 * in the same function as the indirect qi_qopen call.
 */
static inline void
MODEL_NAME(inner_open)(queue_t *q, krwlock_t *lock, int flags)
{
	if (flags & _D_MTOCSHARED)
		rw_enter(lock, RW_READER);
	else
		rw_enter(lock, RW_WRITER);
	(*MODEL_NAME(read_ops).qi_qopen)(q, &MODEL_NAME(device), 0, 0,
	    MODEL_NAME(credential));
	rw_exit(lock);
}

static inline void
MODEL_NAME(inner_close)(queue_t *q, krwlock_t *lock, int flags)
{
	if (flags & _D_MTOCSHARED)
		rw_enter(lock, RW_READER);
	else
		rw_enter(lock, RW_WRITER);
	MODEL_NAME(read_close)(q, 0, MODEL_NAME(credential));
	rw_exit(lock);
}

/*
 * Test for the outer perimeter once so that entry and exit stay paired
 * even when the flags are unknown.  Open and close take separate claims.
 */
static inline void
MODEL_NAME(open_close)(queue_t *q, krwlock_t *lock, int flags)
{
	if (flags & D_MTOUTPERIM) {
		if (flags & D_MTOCEXCL)
			rw_enter(&MODEL_NAME(outer), RW_WRITER);
		else
			rw_enter(&MODEL_NAME(outer), RW_READER);
		MODEL_NAME(inner_open)(q, lock, flags);
		rw_exit(&MODEL_NAME(outer));
		if (flags & D_MTOCEXCL)
			rw_enter(&MODEL_NAME(outer), RW_WRITER);
		else
			rw_enter(&MODEL_NAME(outer), RW_READER);
		MODEL_NAME(inner_close)(q, lock, flags);
		rw_exit(&MODEL_NAME(outer));
	} else {
		MODEL_NAME(inner_open)(q, lock, flags);
		MODEL_NAME(inner_close)(q, lock, flags);
	}
}

/* The queue's QREADR bit selects the operation vector for put and service. */
static inline void
MODEL_NAME(inner_put)(queue_t *q, krwlock_t *lock, int flags)
{
	if (flags & D_MTPUTSHARED)
		rw_enter(lock, RW_READER);
	else
		rw_enter(lock, RW_WRITER);
	if (q->q_flag & QREADR)
		MODEL_NAME(read_put)(q, &MODEL_NAME(message));
	else
		MODEL_NAME(write_put)(q, &MODEL_NAME(message));
	rw_exit(lock);
}

static inline void
MODEL_NAME(inner_service)(queue_t *q, krwlock_t *lock)
{
	rw_enter(lock, RW_WRITER);
	if (q->q_flag & QREADR)
		MODEL_NAME(read_service)(q);
	else
		MODEL_NAME(write_service)(q);
	rw_exit(lock);
}

/*
 * Represent arbitrary put and service delivery while this exact queue pair
 * is enabled.  qprocson() receives the read queue by interface contract, so
 * test the saved flags here before deriving the write queue.  Each callback
 * enters and leaves the perimeter independently.
 */
static void
MODEL_NAME(module_enabled)(queue_t *q)
{
	struct MODEL_NAME(qpair) *pair =
	    (void *)((char *)q -
	    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue));

	if ((pair->flags & D_MTPERMOD) == D_MTQPAIR) {
		krwlock_t *lock = &pair->perimeter;
		queue_t *wq = &pair->write_queue;

		if (pair->flags & D_MTOUTPERIM) {
			rw_enter(&MODEL_NAME(outer), RW_READER);
			MODEL_NAME(inner_put)(q, lock, pair->flags);
			rw_exit(&MODEL_NAME(outer));
			rw_enter(&MODEL_NAME(outer), RW_READER);
			MODEL_NAME(inner_put)(wq, lock, pair->flags);
			rw_exit(&MODEL_NAME(outer));
			rw_enter(&MODEL_NAME(outer), RW_READER);
			MODEL_NAME(inner_service)(q, lock);
			rw_exit(&MODEL_NAME(outer));
			rw_enter(&MODEL_NAME(outer), RW_READER);
			MODEL_NAME(inner_service)(wq, lock);
			rw_exit(&MODEL_NAME(outer));
		} else {
			MODEL_NAME(inner_put)(q, lock, pair->flags);
			MODEL_NAME(inner_put)(wq, lock, pair->flags);
			MODEL_NAME(inner_service)(q, lock);
			MODEL_NAME(inner_service)(wq, lock);
		}
		return;
	}
	if ((pair->flags & D_MTPERMOD) == D_MTPERMOD) {
		if (pair->flags & D_MTPUTSHARED)
			rw_enter(&MODEL_NAME(inner), RW_READER);
		else
			rw_enter(&MODEL_NAME(inner), RW_WRITER);
		MODEL_NAME(read_put)(q, &MODEL_NAME(message));
		rw_exit(&MODEL_NAME(inner));
		if (pair->flags & D_MTPUTSHARED)
			rw_enter(&MODEL_NAME(inner), RW_READER);
		else
			rw_enter(&MODEL_NAME(inner), RW_WRITER);
		MODEL_NAME(write_put)(&pair->write_queue, &MODEL_NAME(message));
		rw_exit(&MODEL_NAME(inner));
		if (pair->flags & _D_MTSVCSHARED)
			rw_enter(&MODEL_NAME(inner), RW_READER);
		else
			rw_enter(&MODEL_NAME(inner), RW_WRITER);
		MODEL_NAME(read_service)(q);
		rw_exit(&MODEL_NAME(inner));
		if (pair->flags & _D_MTSVCSHARED)
			rw_enter(&MODEL_NAME(inner), RW_READER);
		else
			rw_enter(&MODEL_NAME(inner), RW_WRITER);
		MODEL_NAME(write_service)(&pair->write_queue);
		rw_exit(&MODEL_NAME(inner));
		return;
	}
	if ((pair->flags & D_MTPERMOD) == D_MTPERQ) {
		queue_t *wq = &pair->write_queue;

		if (pair->flags & D_MTPUTSHARED)
			rw_enter(MODEL_PERQ_LOCK(q), RW_READER);
		else
			rw_enter(MODEL_PERQ_LOCK(q), RW_WRITER);
		MODEL_NAME(read_put)(q, &MODEL_NAME(message));
		rw_exit(MODEL_PERQ_LOCK(q));
		if (pair->flags & D_MTPUTSHARED)
			rw_enter(MODEL_PERQ_LOCK(wq), RW_READER);
		else
			rw_enter(MODEL_PERQ_LOCK(wq), RW_WRITER);
		MODEL_NAME(write_put)(wq, &MODEL_NAME(message));
		rw_exit(MODEL_PERQ_LOCK(wq));
		rw_enter(MODEL_PERQ_LOCK(q), RW_WRITER);
		MODEL_NAME(read_service)(q);
		rw_exit(MODEL_PERQ_LOCK(q));
		rw_enter(MODEL_PERQ_LOCK(wq), RW_WRITER);
		MODEL_NAME(write_service)(wq);
		rw_exit(MODEL_PERQ_LOCK(wq));
		return;
	}
	if (pair->flags & D_MTOUTPERIM) {
		rw_enter(&MODEL_NAME(outer), RW_READER);
		MODEL_NAME(read_put)(q, &MODEL_NAME(message));
		rw_exit(&MODEL_NAME(outer));
		rw_enter(&MODEL_NAME(outer), RW_READER);
		MODEL_NAME(write_put)(&pair->write_queue, &MODEL_NAME(message));
		rw_exit(&MODEL_NAME(outer));
		rw_enter(&MODEL_NAME(outer), RW_READER);
		MODEL_NAME(read_service)(q);
		rw_exit(&MODEL_NAME(outer));
		rw_enter(&MODEL_NAME(outer), RW_READER);
		MODEL_NAME(write_service)(&pair->write_queue);
		rw_exit(&MODEL_NAME(outer));
		return;
	}
	MODEL_NAME(read_put)(q, &MODEL_NAME(message));
	MODEL_NAME(write_put)(&pair->write_queue, &MODEL_NAME(message));
	MODEL_NAME(read_service)(q);
	MODEL_NAME(write_service)(&pair->write_queue);
}

_NOTE(ASYNC_ENTRY(MODEL_NAME(module_enabled)))

/*
 * Keep the flag store in the function that calls qi_qopen.  Locklint can
 * pass a local store through an indirect call, but can forward an incoming
 * binding only through a direct call.  Both helpers derive the pair from
 * the same read queue that the open routine passes to qprocson().
 */
static void
MODEL_NAME(module_open_close)(struct fmodsw *fp, queue_t *q)
{
	struct MODEL_NAME(qpair) *pair =
	    (void *)((char *)q -
	    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue));

	pair->flags = fp->f_flag;
	if ((fp->f_flag & D_MTPERMOD) == D_MTQPAIR) {
		MODEL_NAME(open_close)(q, &pair->perimeter, fp->f_flag);
	} else if ((fp->f_flag & D_MTPERMOD) == D_MTPERMOD) {
		if (fp->f_flag & _D_MTOCSHARED)
			rw_enter(&MODEL_NAME(inner), RW_READER);
		else
			rw_enter(&MODEL_NAME(inner), RW_WRITER);
		(*MODEL_NAME(read_ops).qi_qopen)(q, &MODEL_NAME(device), 0, 0,
		    MODEL_NAME(credential));
		rw_exit(&MODEL_NAME(inner));
		if (fp->f_flag & _D_MTOCSHARED)
			rw_enter(&MODEL_NAME(inner), RW_READER);
		else
			rw_enter(&MODEL_NAME(inner), RW_WRITER);
		MODEL_NAME(read_close)(q, 0, MODEL_NAME(credential));
		rw_exit(&MODEL_NAME(inner));
	} else if ((fp->f_flag & D_MTPERMOD) == D_MTPERQ) {
		if (fp->f_flag & _D_MTOCSHARED)
			rw_enter(MODEL_PERQ_LOCK(q), RW_READER);
		else
			rw_enter(MODEL_PERQ_LOCK(q), RW_WRITER);
		(*MODEL_NAME(read_ops).qi_qopen)(q, &MODEL_NAME(device), 0, 0,
		    MODEL_NAME(credential));
		rw_exit(MODEL_PERQ_LOCK(q));
		if (fp->f_flag & _D_MTOCSHARED)
			rw_enter(MODEL_PERQ_LOCK(q), RW_READER);
		else
			rw_enter(MODEL_PERQ_LOCK(q), RW_WRITER);
		MODEL_NAME(read_close)(q, 0, MODEL_NAME(credential));
		rw_exit(MODEL_PERQ_LOCK(q));
	} else if (fp->f_flag & D_MTOUTPERIM) {
		if (fp->f_flag & D_MTOCEXCL)
			rw_enter(&MODEL_NAME(outer), RW_WRITER);
		else
			rw_enter(&MODEL_NAME(outer), RW_READER);
		(*MODEL_NAME(read_ops).qi_qopen)(q, &MODEL_NAME(device), 0, 0,
		    MODEL_NAME(credential));
		rw_exit(&MODEL_NAME(outer));
		if (fp->f_flag & D_MTOCEXCL)
			rw_enter(&MODEL_NAME(outer), RW_WRITER);
		else
			rw_enter(&MODEL_NAME(outer), RW_READER);
		MODEL_NAME(read_close)(q, 0, MODEL_NAME(credential));
		rw_exit(&MODEL_NAME(outer));
	} else {
		(*MODEL_NAME(read_ops).qi_qopen)(q, &MODEL_NAME(device), 0, 0,
		    MODEL_NAME(credential));
		MODEL_NAME(read_close)(q, 0, MODEL_NAME(credential));
	}
}

/* Driver attachment supplies the same perimeter flags through cb_ops. */
static void
MODEL_NAME(driver_open_close)(struct cb_ops *cb, queue_t *q)
{
	struct MODEL_NAME(qpair) *pair =
	    (void *)((char *)q -
	    __builtin_offsetof(struct MODEL_NAME(qpair), read_queue));

	pair->flags = cb->cb_flag;
	if ((cb->cb_flag & D_MTPERMOD) == D_MTQPAIR) {
		MODEL_NAME(open_close)(q, &pair->perimeter, cb->cb_flag);
	} else if ((cb->cb_flag & D_MTPERMOD) == D_MTPERMOD) {
		if (cb->cb_flag & _D_MTOCSHARED)
			rw_enter(&MODEL_NAME(inner), RW_READER);
		else
			rw_enter(&MODEL_NAME(inner), RW_WRITER);
		(*MODEL_NAME(read_ops).qi_qopen)(q, &MODEL_NAME(device), 0, 0,
		    MODEL_NAME(credential));
		rw_exit(&MODEL_NAME(inner));
		if (cb->cb_flag & _D_MTOCSHARED)
			rw_enter(&MODEL_NAME(inner), RW_READER);
		else
			rw_enter(&MODEL_NAME(inner), RW_WRITER);
		MODEL_NAME(read_close)(q, 0, MODEL_NAME(credential));
		rw_exit(&MODEL_NAME(inner));
	} else if ((cb->cb_flag & D_MTPERMOD) == D_MTPERQ) {
		if (cb->cb_flag & _D_MTOCSHARED)
			rw_enter(MODEL_PERQ_LOCK(q), RW_READER);
		else
			rw_enter(MODEL_PERQ_LOCK(q), RW_WRITER);
		(*MODEL_NAME(read_ops).qi_qopen)(q, &MODEL_NAME(device), 0, 0,
		    MODEL_NAME(credential));
		rw_exit(MODEL_PERQ_LOCK(q));
		if (cb->cb_flag & _D_MTOCSHARED)
			rw_enter(MODEL_PERQ_LOCK(q), RW_READER);
		else
			rw_enter(MODEL_PERQ_LOCK(q), RW_WRITER);
		MODEL_NAME(read_close)(q, 0, MODEL_NAME(credential));
		rw_exit(MODEL_PERQ_LOCK(q));
	} else if (cb->cb_flag & D_MTOUTPERIM) {
		if (cb->cb_flag & D_MTOCEXCL)
			rw_enter(&MODEL_NAME(outer), RW_WRITER);
		else
			rw_enter(&MODEL_NAME(outer), RW_READER);
		(*MODEL_NAME(read_ops).qi_qopen)(q, &MODEL_NAME(device), 0, 0,
		    MODEL_NAME(credential));
		rw_exit(&MODEL_NAME(outer));
		if (cb->cb_flag & D_MTOCEXCL)
			rw_enter(&MODEL_NAME(outer), RW_WRITER);
		else
			rw_enter(&MODEL_NAME(outer), RW_READER);
		MODEL_NAME(read_close)(q, 0, MODEL_NAME(credential));
		rw_exit(&MODEL_NAME(outer));
	} else {
		(*MODEL_NAME(read_ops).qi_qopen)(q, &MODEL_NAME(device), 0, 0,
		    MODEL_NAME(credential));
		MODEL_NAME(read_close)(q, 0, MODEL_NAME(credential));
	}
}

/* A later module push starts without the installer's locks. */
static void
MODEL_NAME(qattach_module)(struct fmodsw *fp)
{
	MODEL_NAME(module_open_close)(fp, &MODEL_NAME(module_pair).read_queue);
}

_NOTE(ASYNC_ENTRY(MODEL_NAME(qattach_module)))

static int
MODEL_NAME(install_module)(void *arg)
{
	struct modlstrmod *modl = arg;

	MODEL_NAME(qattach_module)(modl->strmod_fmodsw);
	return (0);
}

/*
 * A later driver open starts with the installed cb_ops and none of the
 * installer's locks.
 */
static void
MODEL_NAME(qattach_driver)(struct cb_ops *cb)
{
	MODEL_NAME(driver_open_close)(cb, &MODEL_NAME(module_pair).read_queue);
}

_NOTE(ASYNC_ENTRY(MODEL_NAME(qattach_driver)))

/*
 * Pass dev_ops through a separate call so locklint can resolve one
 * tracked pointer at a time.
 */
static void
MODEL_NAME(install_dev_ops)(struct dev_ops *ops)
{
	MODEL_NAME(qattach_driver)(ops->devo_cb_ops);
}

static int
MODEL_NAME(install_driver)(void *arg)
{
	struct modldrv *modl = arg;

	MODEL_NAME(install_dev_ops)(modl->drv_dev_ops);
	return (0);
}
#endif
#endif

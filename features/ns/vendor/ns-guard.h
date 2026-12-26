/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef DS_NS_GUARD_H
#define DS_NS_GUARD_H
#include <linux/err.h>
#include "port/ipc-backend.h"

/*
 * Entry guards shared by every dnsk_ns hook replacement.
 *
 * The module replaces many kernel functions directly.  A task that enters a
 * replacement can be preempted, sleep, or block inside module text, so every
 * installed replacement must be observable by the unload protocol:
 *
 *   DS_GUARD_RETURN(fail) / DS_GUARD_VOID()
 *       Take a module reference and bump ds_ns_inflight.  Once quiesce or
 *       module teardown starts the entry is refused and returns the caller's
 *       fail-closed value without executing the body.  The matching leave
 *       runs on every return path through the compiler cleanup attribute, so
 *       the in-flight count cannot leak and the module reference makes a bare
 *       rmmod return EAGAIN while the call is parked in module text.
 *
 *   DS_GUARD_HOLD()
 *       Track the call in ds_ns_inflight without taking a module reference
 *       or refusing.  Used only for paths that MUST run to completion even
 *       during unload (RCU/workqueue callbacks, refcount and namespace
 *       release, mandatory scheduler/exec state updates, and pure idmapping,
 *       capability, ownership, and limit checks whose refusal or failure would
 *       corrupt an in-progress kernel operation).  The quiesce and
 *       post-restore drains still wait for these calls before the module text
 *       or origin trampolines are freed.
 */
struct ds_ns_guard {
	bool active;
};

static inline void ds_ns_guard_exit(struct ds_ns_guard *guard)
{
	if (guard->active)
		ds_ns_leave();
}

struct ds_ns_hold_guard {
	bool active;
};

static inline bool ds_ns_hold_enter(void)
{
	ds_ns_hold();
	return true;
}

static inline void ds_ns_hold_exit(struct ds_ns_hold_guard *guard)
{
	if (guard->active)
		ds_ns_unhold();
}

#define DS_GUARD_RETURN(fail) \
	struct ds_ns_guard __ds_ns_guard \
		__attribute__((__cleanup__(ds_ns_guard_exit))) = { \
			.active = ds_ns_enter(), \
		}; \
	if (!__ds_ns_guard.active) \
		return fail

#define DS_GUARD_VOID() DS_GUARD_RETURN((void)0)

#define DS_GUARD_HOLD() \
	struct ds_ns_hold_guard __ds_ns_hold \
		__attribute__((__cleanup__(ds_ns_hold_exit))) = { \
			.active = ds_ns_hold_enter(), \
		}

#endif

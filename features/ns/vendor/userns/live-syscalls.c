// SPDX-License-Identifier: GPL-2.0-only
#include "ns-guard.h"
#include <linux/cred.h>
#include <linux/user_namespace.h>
#include <linux/syscalls.h>
SYSCALL_DEFINE0(ds_getuid)
{
	DS_GUARD_RETURN(-EAGAIN);
	return from_kuid_munged(current_user_ns(), current_uid());
}
SYSCALL_DEFINE0(ds_geteuid)
{
	DS_GUARD_RETURN(-EAGAIN);
	return from_kuid_munged(current_user_ns(), current_euid());
}
SYSCALL_DEFINE0(ds_getgid)
{
	DS_GUARD_RETURN(-EAGAIN);
	return from_kgid_munged(current_user_ns(), current_gid());
}
SYSCALL_DEFINE0(ds_getegid)
{
	DS_GUARD_RETURN(-EAGAIN);
	return from_kgid_munged(current_user_ns(), current_egid());
}

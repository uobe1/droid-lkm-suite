# dnsk_ns (development)

Vendored Droidspaces-LKM 6.12 PID/IPC namespace implementation.

- Build target: `android16-6.12` only for now.
- Loader: `dnskctl load ns` passes `gki=1 activate=1`.
- Status: development; no release/tag claim.
- Core status bridge is optional: with core loaded first, `/proc/dnsk/status` shows the
  `ns` feature row; without core the namespace implementation still works.
- `activate=0` loads and unloads cleanly; `tests/device/core-bridge-smoke.sh` verifies
  the bridge and the core pin/unpin order.
- Unload uses two-phase quiesce plus in-flight references: `ds_port_exit` first
  quiesces (`ds_ns_quiesce()`: block every IPC/PID entry, take an RCU grace,
  then wait the `ds_ns_inflight` counter to zero) and only then restores the
  hooks and frees code.  The drain has no timeout escape: while callers remain
  it logs the count periodically and keeps waiting, because `module_exit`
  cannot veto unload.  Every installed replacement in `port/hooks.c` (inline
  hooks, syscall slots, callbacks, and the `/proc/*/ns` directory operations),
  plus the module-owned `/proc/*/ns` link and `proc_ns_operations` callbacks,
  enters the shared accounting through the cleanup macros in
  `vendor/ns-guard.h` (or the paired legacy `ds_ns_enter`/`ds_ns_leave` or
  `ds_ns_hold`/`ds_ns_unhold` calls): `DS_GUARD_RETURN` takes a
  `try_module_get()` reference and fails closed once quiesce starts, while
  `DS_GUARD_HOLD` tracks paths that must run to completion (RCU/workqueue
  callbacks, refcount/namespace release, exec updates, and pure
  idmapping/capability/ownership/limit checks).  A bare `rmmod` therefore
  answers `EAGAIN` while any guarded caller is still inside module text --
  `stop_machine()`/`synchronize_rcu()` alone cannot see a task parked in a
  blocking socket receive, overlay/mount path, or `do_exit` body.
  `tests/host/test_ns_hook_unload_guards.py` enumerates those hook tables and
  callbacks and fails if a new entry lacks a guard or an explicit exemption
  rationale.  Leftover per-task IPC state is inert heap and is reported, not
  WARNed, on unload.
- **No real hot unload or hot reload path is implemented.** The two-phase
  guard only makes a bare `rmmod` return `EAGAIN` while guarded callers are
  still inside module text, which prevents freeing module text under a live
  caller but does not make unload converge on a live system.
  On a real device, long-lived Android system service threads block inside the
  guarded userns unix/netlink receive replacements and hold module references,
  keeping `ds_ns_inflight` non-zero.
  `dnskctl unload ns` therefore stays `EAGAIN` and never reaches module exit.
  The QEMU concurrent gate passes only after its test workloads stop and has
  no equivalent permanent system services, so it does not prove live-device
  hot unload.
  E5 remains unverified on the device.
  While `DS_USERNS_LIVE` is active, the unload path still runs
  `ds_userns_pre_restore_drain()` before restoring hooks.
  It runs `rcu_barrier()` and flushes `userns_workqueue` while waiting for
  `live_namespaces` to reach zero, so pending superblock, FUSE and credential
  teardown callbacks run through the module replacements.
  A real-device load and a FUSE user-namespace smoke passed; unload and reload
  did not.

Pre-existing tasks and pidfd setns: with `CONFIG_SYSVIPC=n` the kernel's
`init_nsproxy.ipc_ns` is NULL by construction (its initializer is guarded by
`CONFIG_SYSVIPC`/`CONFIG_POSIX_MQUEUE`) and the stock `copy_ipcs()` stub
propagates that NULL, so a task created before the module has nothing to
join and pidfd `setns(CLONE_NEWIPC)` fails closed (EINVAL).  Such a task is
not in some other IPC namespace - the kernel cannot create one - so its real
namespace is the backend's initial namespace, the same object
`copy_ipcs()`/`ds_current_ipc_ns()` already fall back to.  On activation the
module installs that namespace into the kernel's own `init_nsproxy` and into
every nsproxy that exists at load time (RCU walk, one `task_lock`-protected
reference per nsproxy).  Unload raises `ds_ipc_quiescing` while the hooks are
still installed, clears those pointers and drops their references, then
removes the hooks and destroys the backend, so a task created during teardown
never picks up a reference the teardown walk cannot see.  `validate_nsset()`
keeps failing closed on a NULL `ipc_ns` as a guard.  The walk iterates task
group leaders; threads share the leader's nsproxy on this kernel, unless one
individually switched a *different* namespace type before the module loaded
(the IPC namespace itself cannot exist yet), in which case that thread stays
fail-closed.

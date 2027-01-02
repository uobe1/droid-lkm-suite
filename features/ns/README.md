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
- **Init-user-namespace socket pass-through.** The sleep-capable socket hooks
  (`netlink_recvmsg`, `__scm_send`, `unix_dgram_recvmsg`,
  `unix_seqpacket_recvmsg`, `__unix_dgram_recvmsg`,
  `unix_stream_read_generic`) are dispatched by small stubs in persistent
  executable memory, retired and never freed on unload.  The stub compares
  `current->cred->user_ns` with `init_user_ns`: init-ns callers tail-jump to a
  relocated native prologue in the same persistent block with no module frame
  and no module reference, so ordinary system service threads blocked in
  receive no longer pin the module; other callers still enter the guarded,
  fail-closed module body.  The QEMU concurrent gate keeps persistent
  init-ns unix/netlink readers alive across `rmmod dnsk_ns`, reload, and a
  second unload, requiring the full cycle to converge (`DNSK_INITNS_HOLD_OK`,
  `DNSK_RELOAD_CYCLE_OK`).
- **No real hot unload or hot reload path is verified on device.** The guard
  only makes a bare `rmmod` answer `EAGAIN` while guarded callers are still
  inside module text; new callers fail closed after quiesce starts.  Calls
  from non-init user namespaces that sleep in module text can still make
  unload wait until they leave.  A real-device load and a FUSE
  user-namespace smoke passed; live-device unload and reload were not
  re-verified, so E5 remains unverified on the device.
  While `DS_USERNS_LIVE` is active, the unload path runs
  `ds_userns_pre_restore_drain()` before restoring hooks.
  It runs `rcu_barrier()` and flushes `userns_workqueue` while waiting for
  `live_namespaces` to reach zero, so pending superblock, FUSE and credential
  teardown callbacks run through the module replacements.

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

# SPDX-License-Identifier: GPL-3.0-only
"""Ordering / counter guard for unloading dnsk_ns with concurrent callers.

This is the regression test for the real-device panic: a task that was
still *inside* a module-resident path (fork/clone into a new pid/ipc namespace,
a blocking SYSVIPC/POSIX-mqueue syscall, or the module's full ``do_exit``
replacement) when ``rmmod dnsk_ns`` freed the module text.  ``stop_machine()``
only covers the instant the entry is restored and ``synchronize_rcu()`` only
covers RCU read sections; neither waits for a task parked in module text.

Two layers are pinned here:

1. A *model* of the unload protocol that a bare ``rmmod`` cannot bypass:
   every sleep-capable module entry holds an observable in-flight reference
   (and a module reference), so ``module_exit`` is provably entered only when
   ``inflight == 0``; quiesce blocks new entries, takes an RCU grace, then
   blocks until the counter drains.  The model also reproduces the old
   fail-open drain (``wait_event_timeout`` returning ``-EBUSY`` and
   ``ds_port_exit`` continuing to free text with callers still in flight),
   which panics when those callers resume into freed text.
2. Source guards on the C, so the model's premises cannot silently rot:
   the counter exists and is wired into the lifecycle + blocking-syscall
   entries, ``ds_port_exit`` quiesces *before* it unhooks, the drain loops
   until zero with no timeout escape, and ``ds_ipc_backend_exit`` no longer
   WARNs-and-tears-down on live task state.

The model reproduces the historical failure (freeing while a caller is still
in module text => panic) and proves the new order forbids it.  It is a model,
not kernel execution: only the QEMU/device differential can prove runtime
behaviour, but this fails loudly if the ordering regresses.
"""

import threading
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PORT = ROOT / "features" / "ns" / "vendor" / "port"
IPC_TASK_C = PORT / "ipc-task.c"
IPC_BACKEND_H = PORT / "ipc-backend.h"
MAIN_C = PORT / "main.c"
FORK_C = PORT / "fork.c"
NSPROXY_C = PORT / "nsproxy.c"
PID_ALLOC_C = PORT / "pid_alloc.c"
EXIT_C = PORT / "exit.c"
MSG_C = PORT / "msg.c"
MQUEUE_C = PORT / "mqueue.c"
SEM_C = PORT / "sem.c"
SHM_C = PORT / "shm.c"
CORE_HOOK_C = ROOT / "core" / "dnsk_hook_api.c"
USER_NS_C = (
    ROOT / "features" / "ns" / "vendor" / "userns" / "user_namespace.c"
)


# --------------------------------------------------------------------------
# 1. Model of the unload protocol.
# --------------------------------------------------------------------------
class Module:
    """Very small model of the parts of the module that matter here.

    ``inflight`` mirrors ``ds_ns_inflight``.  ``module_refs`` mirrors the
    ``try_module_get`` reference; a nonzero module refcount makes bare
    ``rmmod`` answer EAGAIN.  ``text_freed`` records the moment the module
    text is unmapped and ``inflight_at_free`` the counter at that instant.
    """

    def __init__(self):
        self.inflight = 0
        self.module_refs = 0
        self.quiescing = False
        self.text_freed = False
        self.panicked = False
        self.inflight_at_free = None
        self.quiesce_started = threading.Event()
        self._cv = threading.Condition()

    # --- entry side (ds_ns_enter / ds_ns_leave) -------------------------
    def enter(self):
        """Sleep-capable entry.  Refused once quiescing / module going."""
        with self._cv:
            if self.quiescing:
                return False
            self.module_refs += 1
            self.inflight += 1
            # re-check after publish, exactly like ds_ns_enter's smp_mb window
            if self.quiescing:
                self.inflight -= 1
                self.module_refs -= 1
                return False
            return True

    def leave(self):
        with self._cv:
            assert self.inflight > 0, "unbalanced ds_ns_leave"
            assert self.module_refs > 0, "unbalanced module reference"
            self.inflight -= 1
            self.module_refs -= 1
            if self.inflight == 0:
                self._cv.notify_all()

    def hold(self):
        """ds_ns_hold(): hold-only path (do_exit/free_nsproxy/exec), no pin."""
        with self._cv:
            self.inflight += 1

    def unhold(self):
        with self._cv:
            assert self.inflight > 0, "unbalanced ds_ns_unhold"
            self.inflight -= 1
            if self.inflight == 0:
                self._cv.notify_all()

    # --- rmmod / module_exit -------------------------------------------
    def rmmod(self):
        """delete_module(2): refuses while module refcount != 0."""
        with self._cv:
            if self.module_refs != 0:
                return "EAGAIN"
            return "ok"

    def module_exit(self, order):
        """Run the exit path.  ``order`` is 'new', 'old' or 'old_timeout'."""
        if order == "old":
            # historical bug: unhook + free first, quiesce/live accounting
            # only afterwards (ds_ipc_backend_exit's WARN-and-continue).
            self.unhook_and_free()
            self.quiesce_fail_open()
        elif order == "old_timeout":
            # fail-open gate: ds_ns_drain() times out and returns -EBUSY;
            # ds_port_exit() logs the error and keeps dismantling anyway.
            assert self.quiesce_fail_open() == -16
            self.unhook_and_free()
        else:
            self.quiesce()
            self.unhook_and_free()

    def quiesce_fail_open(self):
        """Old ds_ns_drain(): wait_event_timeout(10s) then return -EBUSY."""
        with self._cv:
            self.quiescing = True
            if self.inflight != 0:
                return -16  # -EBUSY after the timeout expired
            return 0

    def quiesce(self):
        """New ds_ns_quiesce()/ds_ns_drain(): block until inflight == 0.

        module_exit cannot veto unload, so a nonzero counter simply parks
        the exit path here instead of handing back a failure.
        """
        with self._cv:
            self.quiescing = True
            self.quiesce_started.set()
            while self.inflight != 0:
                self._cv.wait()

    def unhook_and_free(self):
        with self._cv:
            self.inflight_at_free = self.inflight
            if self.inflight != 0:
                # a task still executing / parked in module text: its epilogue
                # or its wake-up return lands in freed text -> IABT.
                self.panicked = True
            self.text_freed = True

    # --- a caller parked inside module text ----------------------------
    def in_module_call(self):
        assert self.enter()
        return True

    def finishes(self):
        """Caller wakes up and returns out of module text."""
        if self.text_freed:
            self.panicked = True
        self.leave()

    def holds_finishes(self):
        if self.text_freed:
            self.panicked = True
        self.unhold()


class UnloadProtocolModelTest(unittest.TestCase):
    def test_old_order_panics_when_a_caller_is_still_in_module(self):
        m = Module()
        m.in_module_call()                 # e.g. blocked in msgrcv / fork
        self.assertEqual(m.rmmod(), "EAGAIN")
        # Simulate the historical bypass: rmmod was still attempted and text
        # freed while the caller was parked.
        m.text_freed = True
        m.finishes()
        self.assertTrue(m.panicked, "old order must model the panic")

    def test_old_timeout_fail_open_panics_when_inflight_is_nonzero(self):
        """Old ds_port_exit(): ds_ns_drain() -EBUSY is logged and ignored,
        then hooks are uninstalled and module text freed with callers parked."""
        m = Module()
        for _ in range(12):
            m.hold()                       # hold-only do_exit/free_nsproxy
        self.assertEqual(m.rmmod(), "ok",
                         "hold-only callers do not pin the module")
        m.module_exit("old_timeout")
        self.assertTrue(m.text_freed)
        self.assertEqual(m.inflight_at_free, 12,
                         "old fail-open freed text with callers in flight")
        self.assertTrue(m.panicked, "timeout fail-open must model the panic")
        for _ in range(12):
            m.holds_finishes()
        self.assertTrue(m.panicked)

    def test_new_order_waits_for_inflight_before_freeing(self):
        m = Module()
        m.in_module_call()
        self.assertEqual(m.rmmod(), "EAGAIN",
                         "in-flight call must make rmmod refuse")
        m.finishes()                       # caller leaves; count hits zero
        self.assertEqual(m.rmmod(), "ok")
        m.module_exit("new")
        self.assertEqual(m.inflight, 0)
        self.assertEqual(m.inflight_at_free, 0)
        self.assertFalse(m.panicked)

    def test_new_drain_blocks_until_inflight_is_zero(self):
        """New ds_ns_drain() loops wait_event_timeout until the counter is
        zero; ds_port_exit() never frees text while inflight != 0."""
        m = Module()
        calls = [m.in_module_call() for _ in range(12)]  # the tasks=12 case
        t = threading.Thread(target=m.module_exit, args=("new",),
                             daemon=True)
        t.start()
        self.assertTrue(m.quiesce_started.wait(1.0),
                        "exit never reached the drain wait")
        t.join(0.05)
        self.assertTrue(t.is_alive(),
                        "unload must block while inflight != 0")
        self.assertFalse(m.text_freed)
        self.assertEqual(m.inflight_at_free, None)
        for _ in calls[:-1]:
            m.finishes()
            t.join(0.01)
            self.assertTrue(t.is_alive(),
                            "unload must keep blocking while inflight != 0")
            self.assertFalse(m.text_freed,
                             "text must not be freed with inflight != 0")
        m.finishes()                       # last caller leaves: count hits 0
        t.join(1.0)
        self.assertFalse(t.is_alive(), "exit did not resume after drain")
        self.assertTrue(m.text_freed)
        self.assertEqual(m.inflight_at_free, 0,
                         "text freed only after inflight reached zero")
        self.assertFalse(m.panicked)

    def test_new_drain_keeps_blocking_on_repeated_timeouts(self):
        """Hold-only callers entered after the hook restore cannot be
        refused; the drain still waits until the last one drops the count."""
        m = Module()
        m.hold()
        m.hold()
        t = threading.Thread(target=m.quiesce, daemon=True)
        t.start()
        self.assertTrue(m.quiesce_started.wait(1.0))
        m.holds_finishes()
        t.join(0.05)
        self.assertTrue(t.is_alive(),
                        "one remaining caller must keep the drain parked")
        m.holds_finishes()
        t.join(1.0)
        self.assertFalse(t.is_alive())
        self.assertEqual(m.inflight, 0)

    def test_new_entry_during_quiesce_is_refused_not_counted(self):
        m = Module()
        m.quiescing = True
        self.assertFalse(m.enter(),
                         "a new fork/clone/syscall must not enter module text")
        self.assertEqual(m.inflight, 0)

    def test_concurrent_fork_clone_window(self):
        """fork/clone racing rmmod: rmmod cannot proceed until every clone
        that already entered module text has left."""
        m = Module()
        for _ in range(5):
            m.in_module_call()
        self.assertEqual(m.rmmod(), "EAGAIN")
        # three finish, two still inside => still unsafe
        for _ in range(3):
            m.finishes()
        self.assertEqual(m.rmmod(), "EAGAIN")
        self.assertEqual(m.inflight, 2)
        for _ in range(2):
            m.finishes()
        self.assertEqual(m.rmmod(), "ok")
        self.assertEqual(m.inflight, 0)


# --------------------------------------------------------------------------
# 2. Source guards: the model above must describe the real C.
# --------------------------------------------------------------------------
class UnloadSourceGuardTest(unittest.TestCase):
    def setUp(self):
        self.ipc_task = IPC_TASK_C.read_text()
        self.backend_h = IPC_BACKEND_H.read_text()
        self.main = MAIN_C.read_text()

    def test_inflight_counter_is_real_and_module_pinned(self):
        self.assertIn("atomic_t ds_ns_inflight", self.ipc_task)
        # The observable is not a comment: the entry takes a module reference
        # so a bare rmmod answers EAGAIN while a call is parked in text.
        self.assertIn("try_module_get(THIS_MODULE)", self.ipc_task)
        self.assertIn("module_put(THIS_MODULE)", self.ipc_task)

    def test_entry_helpers_declared_and_defined(self):
        for sym in ("ds_ns_enter", "ds_ns_leave", "ds_ns_hold",
                    "ds_ns_unhold", "ds_ns_quiesce"):
            self.assertIn(sym, self.backend_h, f"{sym} not declared")
            self.assertIn(sym, self.ipc_task, f"{sym} not defined")

    def test_quiesce_waits_rcu_then_drain(self):
        self.assertIn("synchronize_rcu()", self.ipc_task)
        self.assertIn("wait_event_timeout", self.ipc_task)
        self.assertIn("atomic_read(&ds_ns_inflight) == 0", self.ipc_task)
        body = self.ipc_task[self.ipc_task.index("void ds_ns_quiesce(void)"):]
        self.assertLess(body.index("synchronize_rcu()"),
                        body.index("ds_ns_drain()"),
                        "quiesce must take the RCU grace before draining")

    def test_drain_fails_closed_with_no_timeout_escape(self):
        drain = self.ipc_task[self.ipc_task.index("void ds_ns_drain(void)"):
                              self.ipc_task.index("void ds_ns_quiesce(void)")]
        self.assertIn("while", drain, "drain must loop until inflight is zero")
        self.assertIn("wait_event_timeout", drain)
        self.assertIn("atomic_read(&ds_ns_inflight) == 0", drain)
        self.assertIn("pr_err", drain,
                      "a stuck drain must log each timeout period")
        self.assertNotIn("-EBUSY", drain,
                         "drain must not return a timeout failure")
        self.assertNotIn("return", drain,
                         "drain must not return while inflight != 0")
        self.assertNotIn("-EBUSY", self.ipc_task,
                         "no fail-open timeout branch may remain")
        self.assertNotIn("int ds_ns_quiesce", self.ipc_task)
        self.assertNotIn("int ds_ns_drain", self.ipc_task)
        self.assertIn("void ds_ns_quiesce(void);", self.backend_h)
        self.assertIn("void ds_ns_drain(void);", self.backend_h)
        self.assertNotIn("int ds_ns_quiesce", self.backend_h)
        self.assertNotIn("int ds_ns_drain", self.backend_h)

    def test_port_exit_quiesces_before_unhook(self):
        body = self.main[self.main.index("static void __exit ds_port_exit"):]
        i_q = body.index("ds_ns_quiesce(")
        i_userns = body.index("ds_userns_pre_restore_drain(")
        i_unhook = body.index("ds_hooks_uninstall(")
        i_backend = body.index("ds_ipc_backend_exit(")
        self.assertLess(i_q, i_userns,
                        "quiesce must run before the userns teardown drain")
        self.assertLess(i_userns, i_unhook,
                        "deferred userns teardown must run while hooks are active")
        self.assertLess(i_unhook, i_backend,
                        "IPCs teardown must follow the hook restore")
        # The old "warn and keep dismantling" gate must be gone.
        self.assertNotIn("unloading with live namespaces", self.main)

    def test_userns_pre_restore_drain_waits_for_callbacks(self):
        src = USER_NS_C.read_text()
        start = src.index("void ds_userns_pre_restore_drain(void)")
        drain = src[start:src.index("\n}\n", start) + 3]
        self.assertIn("while (atomic_read(&live_namespaces) != 0)", drain)
        self.assertIn("rcu_barrier()", drain)
        self.assertIn("flush_workqueue(userns_workqueue)", drain)
        self.assertNotIn("flush_workqueue(system_wq)", drain)
        self.assertNotIn("__flush_workqueue(system_wq)", drain)
        self.assertIn("msleep(10)", drain)
        self.assertIn("pr_err", drain)

    def test_port_exit_has_no_fail_open_branch(self):
        body = self.main[self.main.index("static void __exit ds_port_exit"):]
        self.assertNotIn("quiesce failed", body)
        self.assertNotIn("post-restore drain", body)
        self.assertNotIn("ret = ds_ns_quiesce()", body)
        self.assertNotIn("if (ds_ns_drain())", body)
        self.assertIn("ds_ns_quiesce();", body)
        self.assertIn("ds_ns_drain();", body)

    def test_port_exit_retries_hook_teardown_failure(self):
        body = self.main[self.main.index("static void __exit ds_port_exit"):]
        self.assertIn("while ((ret = ds_hooks_uninstall()) != 0)", body,
                      "hook restore failure must not continue to free text")
        self.assertNotIn("hook teardown failed: %d\\n\", ret);",
                         body,
                         "log-and-continue on hook teardown failure is fail-open")
        self.assertIn("msleep(", body,
                      "retry must not spin without scheduling")

    def test_lifecycle_and_blocking_entries_are_instrumented(self):
        # fork/clone path
        fork = FORK_C.read_text()
        self.assertIn("ds_ns_enter", fork)
        self.assertIn("__ds_kernel_clone", fork)
        self.assertIn("__ds_ksys_unshare", fork)
        nsproxy = NSPROXY_C.read_text()
        # copy_namespaces/free_nsproxy/... are names.h macros, so the body
        # symbol is the un-macroed __copy_namespaces etc.
        self.assertIn("__copy_namespaces", nsproxy)
        self.assertIn("__free_nsproxy", nsproxy)
        self.assertIn("__unshare_nsproxy_namespaces", nsproxy)
        self.assertIn("__exec_task_namespaces", nsproxy)
        self.assertIn("ds_ns_enter", nsproxy)
        # pid allocation (may sleep in kmem/idr)
        self.assertIn("__alloc_pid", PID_ALLOC_C.read_text())
        self.assertIn("ds_ns_enter", PID_ALLOC_C.read_text())
        # full do_exit replacement: never refused, only tracked
        self.assertIn("ds_ns_hold", EXIT_C.read_text())
        self.assertIn("ds_ns_unhold", EXIT_C.read_text())
        # blocking SYSVIPC / mqueue syscalls
        for f in (MSG_C, MQUEUE_C, SEM_C, SHM_C):
            self.assertIn("ds_ns_enter", f.read_text(),
                          f"{f.name} blocking entry not instrumented")

    def test_backend_exit_no_longer_warns_and_tears_down(self):
        body = self.ipc_task
        self.assertNotIn("WARN_ON(!hash_empty(task_states))", body,
                         "the unload gate must not WARN-and-continue")
        # It must depend on the quiesce flag rather than free blindly.
        self.assertIn("ds_ns_quiescing", body)

    def test_core_hook_exit_drains_inflight(self):
        core = CORE_HOOK_C.read_text()
        # dnsk_hooks_exit() must take a grace period like dnsk_hook_del_internal.
        exit_fn = core[core.index("void dnsk_hooks_exit(void)"):]
        self.assertIn("synchronize_rcu()", exit_fn.split("\n}\n", 1)[0])


if __name__ == "__main__":
    unittest.main()

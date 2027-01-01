// SPDX-License-Identifier: GPL-2.0-only
#define pr_fmt(fmt) "droidspaces_ns: " fmt
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/utsname.h>
#include <linux/of.h>
#include "core.h"
#include "hint.h"
#include "port.h"
#include "ipc-backend.h"
#include "core_bridge.h"
#include "dnsk_ns_layout.h"
#include "../gki-target.h"
#ifdef DS_USERNS_LIVE
#include "../userns/live.h"
#endif

static bool activate;
module_param(activate, bool, 0400);
MODULE_PARM_DESC(activate, "Install experimental hooks on the validated target kernel");

static int live_count_get(char *buffer, const struct kernel_param *param)
{
	return scnprintf(buffer, PAGE_SIZE, "%d\n",
			 atomic_read((const atomic_t *)param->arg));
}

static const struct kernel_param_ops live_count_ops = {
	.get = live_count_get,
};
module_param_cb(pid_live, &live_count_ops, &ds_pid_live, 0400);
module_param_cb(ipc_live, &live_count_ops, &ds_ipc_live, 0400);
module_param_cb(ipc_tasks, &live_count_ops, &ds_ipc_task_live, 0400);
#ifdef DS_USERNS_LIVE
static bool userns_device_test;
module_param(userns_device_test, bool, 0400);
MODULE_PARM_DESC(userns_device_test, "Opt into manual user namespace testing on the exact recorded PLZ110 kernel");
static int userns_live_get(char *buffer, const struct kernel_param *param)
{
	return scnprintf(buffer, PAGE_SIZE, "%d\n", ds_userns_core_live());
}
static const struct kernel_param_ops userns_live_ops = { .get = userns_live_get };
module_param_cb(userns_live, &userns_live_ops, NULL, 0400);
#endif

static int __init ds_port_init(void)
{
	struct kallrecon_hint hint = { .timeout_ms = 5000 };
#ifndef DS_GKI_ANDROID
	bool vm = of_machine_is_compatible("linux,dummy-virt");
	bool device_kernel = !strcmp(utsname()->release,
		"6.12.69-android16-6-g242e1a07f878-ab15865446-4k");
	bool device = device_kernel && of_machine_is_compatible("qcom,canoe");
#endif
	int ret;

#ifdef DS_USERNS_LIVE
	/* Symbol scanning in emulated device kernels needs headroom under load. */
	hint.timeout_ms = 15000;
	/* Hardware testing is explicit and remains restricted to the recorded device. */
#ifndef DS_GKI_ANDROID
	if (!of_machine_is_compatible("linux,dummy-virt")) {
		if (!device || !userns_device_test)
			return -EOPNOTSUPP;
	}
#endif
#endif

#ifdef DS_GKI_ANDROID
	if (!ds_gki_target_supported()) {
		pr_err("requires matching " DS_GKI_ANDROID "-" DS_GKI_VERSION " with gki=1 or the build VM\n");
		return -EOPNOTSUPP;
	}
#else
	if (strncmp(utsname()->release, "6.12.", 5))
		return -EOPNOTSUPP;
	if ((!device_kernel && (!vm || strcmp(utsname()->release,
		"6.12.76-4k-gae4e2f4f997e-dirty"))) || (!vm && !device)) {
		pr_err("this build supports only the recorded canoe device and QEMU kernels\n");
		return -EOPNOTSUPP;
	}
#endif
	ret = kallrecon_supply(&hint);
	if (ret) {
		pr_err("port_init kallrecon: %d\n", ret);
		return ret;
	}
	find_kallsyms_base();
	if (kallrecon_fail_reason() != KALLRECON_OK || !klnum_val) {
		pr_err("symbol reconstruction failed: reason=%d symbols=%u\n",
		       kallrecon_fail_reason(), klnum_val);
		return -ENODATA;
	}
	if (kallsyms_name_to_addr("pidns_operations") ||
	    kallsyms_name_to_addr("ipcns_operations")) {
		pr_err("this prototype requires native PID/IPC namespaces to be absent\n");
		return -EOPNOTSUPP;
	}
#ifdef DS_USERNS_LIVE
	if (kallsyms_name_to_addr("create_user_ns")) {
		pr_err("native user namespaces present; keeping native\n");
		return -EOPNOTSUPP;
	}
#endif
	ds_set_proc_exit_connector_fn((void *)kallsyms_name_to_addr("proc_exit_connector"));
	if (activate) {
		ret = ds_hooks_prepare();
		if (ret) {
			pr_err("port_init hooks_prepare: %d\n", ret);
			return ret;
		}
	}
#ifdef DS_USERNS_LIVE
	ret = ds_userns_core_init();
	if (ret)
		return ret;
	ret = ds_userns_uts_init();
	if (ret) {
		pr_err("userns UTS initialization: %d\n", ret);
		goto fail_userns_core;
	}
	ret = ds_userns_proc_prepare();
	if (ret) {
		pr_err("userns proc preparation: %d\n", ret);
		goto fail_userns_core;
	}
#endif
	ret = ds_pid_init();
	if (ret)
#ifdef DS_USERNS_LIVE
		goto fail_userns_proc;
#else
		return ret;
#endif
	ret = ds_ipc_backend_init();
	if (ret) {
		ds_pid_exit();
#ifdef DS_USERNS_LIVE
		goto fail_userns_proc;
#else
		return ret;
#endif
	}
	ret = ds_port_selftest();
	if (ret) {
		ds_ipc_backend_exit();
		ds_ipc_flush();
		ds_pid_exit();
#ifdef DS_USERNS_LIVE
		goto fail_userns_proc;
#else
		return ret;
#endif
	}
	if (activate) {
		ret = ds_hooks_install();
		if (ret) {
			ds_ipc_backend_exit();
			ds_ipc_flush();
			ds_pid_exit();
#ifdef DS_USERNS_LIVE
			goto fail_userns_proc;
#else
			return ret;
#endif
		}
		/*
		 * Tasks created before the hooks went live have a NULL ipc_ns
		 * (CONFIG_SYSVIPC=n leaves the field untouched).  Give them the
		 * backend's initial namespace so pidfd setns(CLONE_NEWIPC) can
		 * join them like it does on the native oracle.
		 */
		if (ds_ipc_backfill_install())
			pr_err("ipc namespace backfill failed\n");
		pr_info("experimental namespace hooks active; unload once %s are drained\n",
			"live namespaces");
	} else {
		pr_info("namespace core selftests passed; syscall hooks are not installed\n");
	}
	if (dnsk_ns_core_register())
		pr_warn("core status bridge unavailable\n");
	return 0;
#ifdef DS_USERNS_LIVE
fail_userns_proc:
	ds_userns_proc_cleanup();
fail_userns_core:
	ds_userns_core_drain();
	ds_userns_core_exit();
	return ret;
#endif
}

static void __exit ds_port_exit(void)
{
	int ret;

	/*
	 * Phase 1 -- quiesce BEFORE touching a hook or freeing any code.
	 * This blocks every new IPC/PID entry, takes an RCU grace period, and
	 * waits until the in-flight counter reads zero.  That counter, not a
	 * fixed sleep, is the proof that no task still holds a return address
	 * into this module's text.  stop_machine() only covers the restore
	 * instant and synchronize_rcu() only covers RCU readers, so a task
	 * parked inside a blocking IPC syscall or the do_exit body would
	 * otherwise be missed and would resume into unmapped text.  The drain
	 * blocks until the counter reaches zero; module_exit cannot veto
	 * unload, so it never proceeds with a caller still in module text.
	 */
	ds_ns_quiesce();

	dnsk_ns_core_unregister();
	/* Clear the backfilled pointers while the hooks can still fail closed. */
	ds_ipc_backfill_restore();
#ifdef DS_USERNS_LIVE
	/*
	 * Pending superblock/FUSE/credential teardown callbacks drop the
	 * user namespace references; run them while the module replacements
	 * are still installed so the native !USER_NS stubs cannot strand them.
	 */
	ds_userns_pre_restore_drain();
#endif
	while ((ret = ds_hooks_uninstall()) != 0) {
		pr_err("hook teardown failed: %d, retrying\n", ret);
		msleep(1000);
	}
	/* No new module entry is possible past the restore (stop_machine made
	 * the trampolines native), so this drains any hold-only caller -- a
	 * do_exit / free_nsproxy / exec -- that started in the tiny window
	 * between the quiesce wait and the restore.  Its counter now only
	 * decreases, and the drain blocks until it reaches zero. */
	ds_ns_drain();
	ds_ipc_backend_exit();
	ds_ipc_flush();
	ds_pid_exit();
#ifdef DS_USERNS_LIVE
	ds_userns_proc_cleanup();
	ds_userns_core_drain();
	ds_userns_core_exit();
#endif
	pr_info("unloaded\n");
}

module_init(ds_port_init);
module_exit(ds_port_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Experimental PID/IPC namespace port with target-specific hooks");

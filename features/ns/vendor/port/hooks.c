// SPDX-License-Identifier: GPL-2.0-only
/* Experimental entry replacements for the validated target kernel. */
#define pr_fmt(fmt) "droidspaces_ns: " fmt
#include <linux/module.h>
#include <linux/compiler.h>
#include <linux/cred.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/stop_machine.h>
#include <linux/kallsyms.h>
#include <linux/pid_namespace.h>
#include <linux/proc_ns.h>
#include <linux/fs_context.h>
#include <asm/patching.h>
#include <asm/ptrace.h>
#include <asm/unistd.h>
#include <linux/sched/task.h>
#include <linux/bpf.h>
#include <linux/perf_event.h>
#include <linux/mnt_idmapping.h>
#include <linux/uidgid.h>
#include "fs/fuse/fuse_i.h"
#include "core.h"
#include "port.h"
#include "ipc-backend.h"
#ifdef DS_USERNS_LIVE
#include "../userns/live.h"
#include "../userns/live-fuse.h"
extern u32 ds_userns_fuse_simple_request_original[];
extern u32 ds_userns_fuse_do_set_acl_original[], ds_userns_fuse_do_get_acl_original[];
extern u32 ds_userns_mm_alloc_original[], ds_userns_wake_up_new_task_original[];
extern u32 ds_userns_ns_ioctl_original[], ds_userns_sk_getsockopt_original[], ds_userns_fuse_get_tree_original[];
struct mm_struct;
struct task_struct;
extern struct mm_struct *ds_userns_mm_alloc(void);
extern void ds_userns_wake_up_new_task(struct task_struct *p);
extern u32 ds_userns_mount_setattr_original[], ds_userns_alloc_mnt_idmap_original[];
extern u32 ds_userns_ovl_fill_super_original[];
extern u32 ds_userns_do_mount_setattr_original[];
extern long ds_userns_mount_setattr(const struct pt_regs *);
struct user_namespace;
struct mnt_idmap;
extern struct mnt_idmap *ds_userns_alloc_mnt_idmap(struct user_namespace *);
extern vfsuid_t ds_userns_make_vfsuid(struct mnt_idmap *,
				      struct user_namespace *, kuid_t);
extern vfsgid_t ds_userns_make_vfsgid(struct mnt_idmap *,
				      struct user_namespace *, kgid_t);
extern kuid_t ds_userns_from_vfsuid(struct mnt_idmap *,
				    struct user_namespace *, vfsuid_t);
extern kgid_t ds_userns_from_vfsgid(struct mnt_idmap *,
				    struct user_namespace *, vfsgid_t);
#include <linux/user_namespace.h>
#include <linux/utsname.h>
#endif

extern const struct file_operations ds_proc_ns_dir_operations;
extern const struct inode_operations ds_proc_ns_dir_inode_operations;
extern long __arm64_sys_ds_setns(const struct pt_regs *regs);
extern void ds_delayed_put_pid(struct rcu_head *rcu);
extern int ds_proc_init_fs_context(struct fs_context *fc);
extern void ds_proc_kill_sb(struct super_block *sb);
extern pid_t ds_kernel_clone(struct kernel_clone_args *args);
extern int ds_ksys_unshare(unsigned long flags);
extern long ds_pidfd_ioctl(struct file *, unsigned int, unsigned long);
extern long (*ds_native_memfd_create)(const struct pt_regs *);
extern long (*ds_native_reboot)(const struct pt_regs *);
extern void ds_fuse_conn_init(struct fuse_conn *, struct fuse_mount *,
	struct user_namespace *, const struct fuse_iqueue_ops *, void *);
extern void ds_fuse_conn_put(struct fuse_conn *);
extern void *ds_cgroup_pidlist_start(struct seq_file *, loff_t *);
extern int ds_bpf_init_seq_pidns(void *, struct bpf_iter_aux_info *);
extern void ds_bpf_fini_seq_pidns(void *);
extern struct perf_event *ds_perf_event_alloc(struct perf_event_attr *, int,
	struct task_struct *, struct perf_event *, struct perf_event *,
	perf_overflow_handler_t, void *, int);
extern void ds_perf_free_event_rcu(struct rcu_head *);
extern u32 ds_perf_alloc_original[], ds_perf_free_original[];

struct ds_pointer_hook {
	unsigned long *slot;
	unsigned long saved, replacement;
};
#ifdef DS_USERNS_LIVE
static struct ds_pointer_hook callback_hooks[7];
#else
static struct ds_pointer_hook callback_hooks[6];
#endif

static bool matching_cfi(unsigned long native, unsigned long replacement)
{
	u32 host_type, module_type;

	if (!IS_ENABLED(CONFIG_CFI_CLANG))
		return true;
	return !safe_read(&host_type, (void *)(native - sizeof(u32)), sizeof(u32)) &&
		!safe_read(&module_type, (void *)(replacement - sizeof(u32)), sizeof(u32)) &&
		host_type == module_type;
}

static int write_pointer(unsigned long *slot, unsigned long value)
{
	u32 *words = (u32 *)slot;
	int ret = aarch64_insn_patch_text_nosync(words, lower_32_bits(value));
	return ret ? ret : aarch64_insn_patch_text_nosync(words + 1, upper_32_bits(value));
}

static int prepare_callback_hooks(void)
{
	static const char *const names[] = { "task_seq_info", "task_file_seq_info", "task_vma_seq_info" };
	unsigned int i;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		struct bpf_iter_seq_info *info = (void *)kallsyms_name_to_addr(names[i]);
		struct ds_pointer_hook *init = &callback_hooks[i * 2], *fini = init + 1;
		if (!info)
			return -ENOENT;
		init->slot = (void *)&info->init_seq_private;
		fini->slot = (void *)&info->fini_seq_private;
		if (safe_read(&init->saved, init->slot, sizeof(init->saved)) ||
		    safe_read(&fini->saved, fini->slot, sizeof(fini->saved)) ||
		    init->saved != kallsyms_name_to_addr("init_seq_pidns") ||
		    fini->saved != kallsyms_name_to_addr("fini_seq_pidns"))
			return -EINVAL;
		init->replacement = (unsigned long)ds_bpf_init_seq_pidns;
		fini->replacement = (unsigned long)ds_bpf_fini_seq_pidns;
		if (!matching_cfi(init->saved, init->replacement) ||
		    !matching_cfi(fini->saved, fini->replacement))
			return -EPROTOTYPE;
	}
#ifdef DS_USERNS_LIVE
	{
		struct ctl_table_header *header = init_user_ns.sysctls;
		struct ctl_table_root *root;
		struct ds_pointer_hook *hook = &callback_hooks[6];
		if (!header || safe_read(&root, &header->root, sizeof(root)) || !root)
			return -EINVAL;
		hook->slot = (void *)&root->lookup;
		if (safe_read(&hook->saved, hook->slot, sizeof(hook->saved)) ||
		    hook->saved != kallsyms_name_to_addr("set_lookup"))
			return -EINVAL;
		hook->replacement = (unsigned long)ds_userns_set_lookup;
		if (!matching_cfi(hook->saved, hook->replacement))
			return -EPROTOTYPE;
	}
#endif
	return 0;
}

#define DECLARE_IPC_SYSCALL(name) extern long __arm64_sys_ds_##name(const struct pt_regs *)
DECLARE_IPC_SYSCALL(msgget);
DECLARE_IPC_SYSCALL(msgctl);
DECLARE_IPC_SYSCALL(msgsnd);
DECLARE_IPC_SYSCALL(msgrcv);
DECLARE_IPC_SYSCALL(semget);
DECLARE_IPC_SYSCALL(semctl);
DECLARE_IPC_SYSCALL(semop);
DECLARE_IPC_SYSCALL(semtimedop);
DECLARE_IPC_SYSCALL(shmget);
DECLARE_IPC_SYSCALL(shmctl);
DECLARE_IPC_SYSCALL(shmat);
DECLARE_IPC_SYSCALL(shmdt);
DECLARE_IPC_SYSCALL(mq_open);
DECLARE_IPC_SYSCALL(mq_unlink);
DECLARE_IPC_SYSCALL(mq_timedsend);
DECLARE_IPC_SYSCALL(mq_timedreceive);
DECLARE_IPC_SYSCALL(mq_notify);
DECLARE_IPC_SYSCALL(mq_getsetattr);
DECLARE_IPC_SYSCALL(reboot);
DECLARE_IPC_SYSCALL(memfd_create);
#ifdef DS_USERNS_LIVE
DECLARE_IPC_SYSCALL(chroot);
DECLARE_IPC_SYSCALL(newfstat);
DECLARE_IPC_SYSCALL(newfstatat);
DECLARE_IPC_SYSCALL(setregid);
DECLARE_IPC_SYSCALL(setgid);
DECLARE_IPC_SYSCALL(setreuid);
DECLARE_IPC_SYSCALL(setuid);
DECLARE_IPC_SYSCALL(setresuid);
DECLARE_IPC_SYSCALL(getresuid);
DECLARE_IPC_SYSCALL(setresgid);
DECLARE_IPC_SYSCALL(getresgid);
DECLARE_IPC_SYSCALL(setfsuid);
DECLARE_IPC_SYSCALL(setfsgid);
DECLARE_IPC_SYSCALL(getgroups);
DECLARE_IPC_SYSCALL(setgroups);
/* ThinLTO may inline ksys_unshare() into the syscall entry. */
DECLARE_IPC_SYSCALL(unshare);
DECLARE_IPC_SYSCALL(statmount);
DECLARE_IPC_SYSCALL(listmount);
DECLARE_IPC_SYSCALL(getuid);
DECLARE_IPC_SYSCALL(geteuid);
DECLARE_IPC_SYSCALL(getgid);
DECLARE_IPC_SYSCALL(getegid);
#endif

struct ds_syscall_hook {
	const char *name;
	unsigned int nr;
	unsigned long replacement, saved;
};
#define IPC_SYSCALL(name) { "__arm64_sys_" #name, __NR_##name, (unsigned long)__arm64_sys_ds_##name, 0 }
static struct ds_syscall_hook ipc_syscalls[] = {
	IPC_SYSCALL(msgget), IPC_SYSCALL(msgctl), IPC_SYSCALL(msgsnd), IPC_SYSCALL(msgrcv),
	IPC_SYSCALL(semget), IPC_SYSCALL(semctl), IPC_SYSCALL(semop), IPC_SYSCALL(semtimedop),
	IPC_SYSCALL(shmget), IPC_SYSCALL(shmctl), IPC_SYSCALL(shmat), IPC_SYSCALL(shmdt),
	IPC_SYSCALL(mq_open), IPC_SYSCALL(mq_unlink), IPC_SYSCALL(mq_timedsend),
	IPC_SYSCALL(mq_timedreceive), IPC_SYSCALL(mq_notify), IPC_SYSCALL(mq_getsetattr),
	IPC_SYSCALL(reboot), IPC_SYSCALL(memfd_create),
#ifdef DS_USERNS_LIVE
	IPC_SYSCALL(chroot),
	IPC_SYSCALL(setregid),
	IPC_SYSCALL(setgid),
	IPC_SYSCALL(setreuid),
	IPC_SYSCALL(setuid),
	IPC_SYSCALL(setresuid),
	IPC_SYSCALL(getresuid),
	IPC_SYSCALL(setresgid),
	IPC_SYSCALL(getresgid),
	IPC_SYSCALL(setfsuid),
	IPC_SYSCALL(setfsgid),
	IPC_SYSCALL(getgroups),
	IPC_SYSCALL(setgroups),
	IPC_SYSCALL(statmount), IPC_SYSCALL(listmount),
	IPC_SYSCALL(getuid), IPC_SYSCALL(geteuid), IPC_SYSCALL(getgid), IPC_SYSCALL(getegid),
#endif
};
static unsigned long *syscall_table;

static int write_syscall(struct ds_syscall_hook *hook, bool restore)
{
	unsigned long value = restore ? hook->saved : hook->replacement;
	u32 *slot = (u32 *)&syscall_table[hook->nr];
	int ret = aarch64_insn_patch_text_nosync(slot, lower_32_bits(value));
	return ret ? ret : aarch64_insn_patch_text_nosync(slot + 1, upper_32_bits(value));
}

struct ds_hook {
	const char *name;
	unsigned long replacement;
	unsigned long address;
	u32 saved[4];
	u32 patch[4];
	u32 *original;
	unsigned int patch_words;
	bool passthrough;
	unsigned long stub;
};

#define HOOK(name, target) { name, (unsigned long)(target), 0, { 0 }, { 0 }, NULL, 4, false, 0 }
#define HOOK_ORIGINAL(name, target, original) { name, (unsigned long)(target), 0, { 0 }, { 0 }, original, 4, false, 0 }
#define HOOK_PASSTHROUGH(name, target) { name, (unsigned long)(target), 0, { 0 }, { 0 }, NULL, 4, true, 0 }
static struct ds_hook hooks[] = {
#ifdef DS_USERNS_LIVE
	HOOK_ORIGINAL("fuse_get_tree", ds_userns_fuse_get_tree, ds_userns_fuse_get_tree_original),
	HOOK_ORIGINAL("__fuse_simple_request", ds_userns_fuse_simple_request, ds_userns_fuse_simple_request_original),
	HOOK("fuse_get_req", ds_userns_fuse_get_req),
	HOOK("fuse_parse_param", ds_userns_fuse_parse_param),
	HOOK("fuse_show_options", ds_userns_fuse_show_options),
	HOOK("fuse_change_attributes_common", ds_userns_fuse_change_attributes_common),
	HOOK("fuse_fillattr", ds_userns_fuse_fillattr),
	HOOK("fuse_allow_current_process", ds_userns_fuse_allow_current_process),
	HOOK("fuse_do_setattr", ds_userns_fuse_do_setattr),
	HOOK("fuse_get_acl", ds_userns_fuse_get_acl),
	HOOK("fuse_get_inode_acl", ds_userns_fuse_get_inode_acl),
	HOOK("fuse_set_acl", ds_userns_fuse_set_acl),
	HOOK("get_create_ext", ds_userns_fuse_get_create_ext),
	HOOK("fuse_permission", ds_userns_fuse_permission),
	HOOK("fuse_setattr", ds_userns_fuse_setattr),
	HOOK("fuse_getattr", ds_userns_fuse_getattr),
	HOOK("fuse_update_get_attr", ds_userns_fuse_update_get_attr),
	HOOK_ORIGINAL("do_set_acl", ds_userns_fuse_do_set_acl, ds_userns_fuse_do_set_acl_original),
	HOOK_ORIGINAL("do_get_acl", ds_userns_fuse_do_get_acl, ds_userns_fuse_do_get_acl_original),
	HOOK_ORIGINAL("sk_getsockopt", ds_userns_sk_getsockopt, ds_userns_sk_getsockopt_original),
	HOOK_PASSTHROUGH("netlink_recvmsg", ds_userns_netlink_recvmsg),
	HOOK_PASSTHROUGH("__scm_send", ds_userns_scm_send),
	HOOK_PASSTHROUGH("unix_dgram_recvmsg", ds_userns_unix_dgram_recvmsg_entry),
	HOOK_PASSTHROUGH("unix_seqpacket_recvmsg", ds_userns_unix_seqpacket_recvmsg),
	HOOK_PASSTHROUGH("__unix_dgram_recvmsg", ds_userns_unix_dgram_recvmsg),
	HOOK_PASSTHROUGH("unix_stream_read_generic", ds_userns_unix_stream_read_generic),
	HOOK("cgroup_init_fs_context", ds_userns_cgroup_init_fs_context),
	HOOK("copy_cgroup_ns", ds_userns_copy_cgroup_ns),
	HOOK("free_cgroup_ns", ds_userns_free_cgroup_ns),
	HOOK("copy_time_ns", ds_userns_copy_time_ns),
	HOOK("timens_put", ds_userns_timens_put),
	HOOK("timens_install", ds_userns_timens_install),
	HOOK("timens_on_fork", ds_userns_timens_on_fork),
	HOOK("free_time_ns", ds_userns_free_time_ns),
	HOOK("sysfs_init_fs_context", ds_userns_sysfs_init_fs_context),
	HOOK_ORIGINAL("ns_ioctl", ds_userns_ns_ioctl, ds_userns_ns_ioctl_original),
	HOOK("net_ns_get_ownership", ds_userns_net_ns_get_ownership),
	HOOK_ORIGINAL("mm_alloc", ds_userns_mm_alloc,
		      ds_userns_mm_alloc_original),
	HOOK_ORIGINAL("wake_up_new_task", ds_userns_wake_up_new_task,
		      ds_userns_wake_up_new_task_original),
	HOOK("__mmdrop", ds_userns_mmdrop),
	HOOK("begin_new_exec", ds_userns_begin_new_exec),
	HOOK("would_dump", ds_userns_would_dump),
	HOOK("cap_task_fix_setuid", ds_userns_cap_task_fix_setuid),
	HOOK("cap_bprm_creds_from_file", ds_userns_cap_bprm_creds_from_file),
	HOOK("cap_inode_getsecurity", ds_userns_cap_inode_getsecurity),
	HOOK("cap_convert_nscap", ds_userns_cap_convert_nscap),
	HOOK("get_vfs_caps_from_disk", ds_userns_get_vfs_caps_from_disk),
	HOOK("mnt_may_suid", ds_userns_mnt_may_suid),
	HOOK("__arm64_sys_newfstat", __arm64_sys_ds_newfstat),
	HOOK("__arm64_sys_newfstatat", __arm64_sys_ds_newfstatat),
	HOOK("__arm64_sys_unshare", __arm64_sys_ds_unshare),
	HOOK("do_faccessat", ds_userns_do_faccessat),
	HOOK("chown_common", ds_userns_chown_common),
	HOOK("privileged_wrt_inode_uidgid", ds_userns_privileged_wrt_inode_uidgid),
	HOOK("capable_wrt_inode_uidgid", ds_userns_capable_wrt_inode_uidgid),
	HOOK("inode_owner_or_capable", ds_userns_inode_owner_or_capable),
	HOOK("set_is_seen", ds_userns_set_is_seen),
	HOOK("proc_pid_status", ds_userns_proc_pid_status),
	HOOK("cp_statx", ds_userns_cp_statx),
	HOOK("alloc_fs_context", ds_userns_alloc_fs_context),
	HOOK("vfs_dup_fs_context", ds_userns_vfs_dup_fs_context),
	HOOK("put_fs_context", ds_userns_put_fs_context),
	HOOK("alloc_super", ds_userns_alloc_super),
	HOOK("destroy_super_work", ds_userns_destroy_super_work),
	HOOK("sget_fc", ds_userns_sget_fc),
	HOOK("sget", ds_userns_sget),
	HOOK("alloc_mnt_ns", ds_userns_alloc_mnt_ns),
	HOOK("mnt_ns_release", ds_userns_mnt_ns_release),
	HOOK("free_mnt_ns", ds_userns_free_mnt_ns),
	HOOK("prepare_creds", ds_userns_prepare_creds),
	HOOK("prepare_kernel_cred", ds_userns_prepare_kernel_cred),
	HOOK("__put_cred", ds_userns_put_cred),
	HOOK("put_cred_rcu", ds_userns_put_cred_rcu),
	HOOK("copy_creds", ds_userns_copy_creds),
	HOOK("key_change_session_keyring", ds_userns_key_change_session_keyring),
	HOOK("alloc_ucounts", ds_un_alloc_ucounts),
	HOOK("put_ucounts", ds_un_put_ucounts),
	HOOK("get_ucounts", ds_un_get_ucounts),
	HOOK("inc_ucount", ds_un_inc_ucount),
	HOOK("dec_ucount", ds_un_dec_ucount),
	HOOK("inc_rlimit_ucounts", ds_un_inc_rlimit_ucounts),
	HOOK("dec_rlimit_ucounts", ds_un_dec_rlimit_ucounts),
	HOOK("inc_rlimit_get_ucounts", ds_un_inc_rlimit_get_ucounts),
	HOOK("dec_rlimit_put_ucounts", ds_un_dec_rlimit_put_ucounts),
	HOOK("is_rlimit_overlimit", ds_un_is_rlimit_overlimit),
	HOOK("copy_utsname", ds_un_copy_utsname),
	HOOK("free_uts_ns", ds_un_free_uts_ns),
	HOOK("proc_tgid_base_lookup", ds_userns_tgid_lookup),
	HOOK("proc_tid_base_lookup", ds_userns_tid_lookup),
	HOOK("proc_tgid_base_readdir", ds_userns_tgid_readdir),
	HOOK("proc_tid_base_readdir", ds_userns_tid_readdir),
	HOOK_ORIGINAL("__arm64_sys_mount_setattr", ds_userns_mount_setattr,
		      ds_userns_mount_setattr_original),
	HOOK_ORIGINAL("alloc_mnt_idmap", ds_userns_alloc_mnt_idmap,
		      ds_userns_alloc_mnt_idmap_original),
	HOOK_ORIGINAL("ovl_fill_super", ds_userns_ovl_fill_super,
		      ds_userns_ovl_fill_super_original),
	HOOK_ORIGINAL("do_mount_setattr", ds_userns_do_mount_setattr,
		      ds_userns_do_mount_setattr_original),
	HOOK("make_vfsuid", ds_userns_make_vfsuid),
	HOOK("make_vfsgid", ds_userns_make_vfsgid),
	HOOK("from_vfsuid", ds_userns_from_vfsuid),
	HOOK("from_vfsgid", ds_userns_from_vfsgid),
#endif
	HOOK_ORIGINAL("perf_event_alloc", ds_perf_event_alloc, ds_perf_alloc_original),
	HOOK_ORIGINAL("free_event_rcu", ds_perf_free_event_rcu, ds_perf_free_original),
	HOOK("fuse_conn_init", ds_fuse_conn_init),
	HOOK("fuse_conn_put", ds_fuse_conn_put),
	HOOK("cgroup_pidlist_start", ds_cgroup_pidlist_start),
	HOOK("pidfd_ioctl", ds_pidfd_ioctl),
	HOOK("kernel_clone", ds_kernel_clone),
	HOOK("ksys_unshare", ds_ksys_unshare),
	HOOK("do_exit", ds_do_exit),
	HOOK("put_pid", ds_put_pid),
	HOOK("delayed_put_pid", ds_delayed_put_pid),
	HOOK("alloc_pid", ds_alloc_pid),
	HOOK("free_nsproxy", ds_free_nsproxy),
	HOOK("copy_namespaces", ds_copy_namespaces),
	HOOK("unshare_nsproxy_namespaces", ds_unshare_nsproxy_namespaces),
	HOOK("exec_task_namespaces", ds_exec_task_namespaces),
	HOOK("__arm64_sys_setns", __arm64_sys_ds_setns),
	HOOK("proc_init_fs_context", ds_proc_init_fs_context),
	HOOK("proc_kill_sb", ds_proc_kill_sb),
};

static struct ds_hook proc_hooks[2];

/* Set once the install has succeeded; teardown keys off it so a failed or
 * never-run install cannot unpatch unrelated kernel text. */
bool ds_hooks_active;

#ifdef DS_USERNS_LIVE
/*
 * Persistent init-user-namespace dispatch for sleep-capable socket hooks.
 *
 * A task in init_user_ns needs none of the user-namespace translation: the
 * module replacements perform identity mappings there.  Entering the module
 * body anyway would park long-lived system service threads in module text
 * (for example a blocking unix or netlink receive), holding a module
 * reference and making rmmod answer EAGAIN forever.  Each pass-through hook
 * instead patched to a small dispatcher allocated in executable memory that
 * is intentionally never freed.  It compares current->cred->user_ns with
 * init_user_ns and tail-jumps either to a relocated copy of the native
 * prologue (also in that persistent block) or to the module body.  The
 * init-ns path therefore has no return address in module text and holds no
 * module reference while it blocks; the module can be restored and freed
 * underneath it.  The non-init-user-ns path still enters the guarded body,
 * so new calls fail closed once quiesce starts.
 */
#define DS_PASS_HOOK_SLOT 128
#define DS_PASS_CODE_OFF 16
#define DS_PASS_ORIGIN_OFF (DS_PASS_CODE_OFF + 64)
#define DS_PASS_STUB_WORDS 16
#define DS_PASS_ORIGIN_WORDS 8

static void *(*ds_pass_execmem_alloc_fn)(int type, size_t size);
static void *(*ds_pass_module_alloc_fn)(unsigned long size);
static int (*ds_pass_set_memory_x_fn)(unsigned long addr, int numpages);
static void (*ds_pass_flush_icache_fn)(unsigned long start, unsigned long end);
static void *ds_pass_page;
static unsigned int ds_pass_used;

static __nocfi noinline void *ds_pass_execmem_alloc(size_t size)
{
	return ds_pass_execmem_alloc_fn(0, size);
}

static __nocfi noinline void *ds_pass_module_alloc(size_t size)
{
	return ds_pass_module_alloc_fn(size);
}

static __nocfi noinline int ds_pass_set_memory_x(unsigned long addr, int numpages)
{
	return ds_pass_set_memory_x_fn(addr, numpages);
}

static __nocfi noinline void ds_pass_flush_icache(unsigned long start, unsigned long end)
{
	ds_pass_flush_icache_fn(start, end);
}

static int ds_pass_init(void)
{
	ds_pass_execmem_alloc_fn = (void *)kallsyms_name_to_addr("execmem_alloc");
	ds_pass_module_alloc_fn = (void *)kallsyms_name_to_addr("module_alloc");
	ds_pass_set_memory_x_fn = (void *)kallsyms_name_to_addr("set_memory_x");
	ds_pass_flush_icache_fn = (void *)kallsyms_name_to_addr("caches_clean_inval_pou");
	if (!ds_pass_flush_icache_fn)
		ds_pass_flush_icache_fn = (void *)kallsyms_name_to_addr("__flush_icache_range");
	if (!ds_pass_flush_icache_fn)
		ds_pass_flush_icache_fn = (void *)kallsyms_name_to_addr("flush_icache_range");
	if (!ds_pass_set_memory_x_fn ||
	    (!ds_pass_execmem_alloc_fn && !ds_pass_module_alloc_fn) ||
	    !ds_pass_flush_icache_fn)
		return -ENOENT;
	return 0;
}

static u32 ds_pass_ldr_off(u32 rt, u32 rn, unsigned long off)
{
	return 0xf9400000u | (((u32)(off >> 3) & 0xfffu) << 10) |
	       (rn << 5) | rt;
}

static int ds_pass_build_stub(struct ds_hook *hook)
{
	unsigned long task_cred = offsetof(struct task_struct, cred);
	unsigned long cred_user_ns = offsetof(struct cred, user_ns);
	unsigned long base, stub, origin, resume, page_end;
	u32 words[DS_PASS_STUB_WORDS];
	u32 origin_words[DS_PASS_ORIGIN_WORDS];
	u32 cfi_hash = 0;
	int j;

	if (hook->stub)
		return 0;
	if ((task_cred & 7) || task_cred > 32760 ||
	    (cred_user_ns & 7) || cred_user_ns > 32760)
		return -EOPNOTSUPP;
	if (!ds_pass_page) {
		if (ds_pass_execmem_alloc_fn)
			ds_pass_page = ds_pass_execmem_alloc(PAGE_SIZE);
		else
			ds_pass_page = ds_pass_module_alloc(PAGE_SIZE);
		if (!ds_pass_page)
			return -ENOMEM;
		if (ds_pass_set_memory_x((unsigned long)ds_pass_page, 1)) {
			ds_pass_page = NULL;
			return -EIO;
		}
	}
	if ((ds_pass_used + 1) * DS_PASS_HOOK_SLOT > PAGE_SIZE)
		return -ENOSPC;
	base = (unsigned long)ds_pass_page + ds_pass_used * DS_PASS_HOOK_SLOT;
	stub = base + DS_PASS_CODE_OFF;
	origin = base + DS_PASS_ORIGIN_OFF;
	if (IS_ENABLED(CONFIG_CFI_CLANG) &&
	    safe_read(&cfi_hash, (const void *)(hook->replacement - sizeof(u32)),
		      sizeof(cfi_hash)))
		return -EFAULT;
	memset((void *)base, 0, DS_PASS_HOOK_SLOT);
	memcpy((void *)(stub - sizeof(u32)), &cfi_hash, sizeof(cfi_hash));

	words[0] = 0xd5384109; /* mrs x9, sp_el0 */
	words[1] = ds_pass_ldr_off(9, 9, task_cred);
	words[2] = ds_pass_ldr_off(9, 9, cred_user_ns);
	words[3] = 0x580000ea; /* ldr x10, init_user_ns literal */
	words[4] = 0xeb0a013f; /* cmp x9, x10 */
	words[5] = 0x54000061; /* b.ne body literal */
	words[6] = 0x580000d0; /* ldr x16, origin literal */
	words[7] = 0xd61f0200; /* br x16 */
	words[8] = 0x580000d0; /* ldr x16, body literal */
	words[9] = 0xd61f0200; /* br x16 */
	words[10] = lower_32_bits((unsigned long)&init_user_ns);
	words[11] = upper_32_bits((unsigned long)&init_user_ns);
	words[12] = lower_32_bits(origin);
	words[13] = upper_32_bits(origin);
	words[14] = lower_32_bits(hook->replacement);
	words[15] = upper_32_bits(hook->replacement);
	memcpy((void *)stub, words, sizeof(words));

	for (j = 0; j < 4; j++)
		origin_words[j] = hook->saved[j];
	origin_words[4] = 0x58000050; /* ldr x16, .+8 */
	origin_words[5] = 0xd61f0200; /* br x16 */
	resume = hook->address + sizeof(hook->saved);
	origin_words[6] = lower_32_bits(resume);
	origin_words[7] = upper_32_bits(resume);
	memcpy((void *)origin, origin_words, sizeof(origin_words));

	page_end = (unsigned long)ds_pass_page + PAGE_SIZE;
	if (origin + sizeof(origin_words) > page_end)
		return -ENOSPC;
	ds_pass_flush_icache(stub, origin + sizeof(origin_words));
	ds_pass_used++;
	hook->stub = stub;
	pr_info("init-userns pass-through stub for %s at %px\n",
		hook->name, (void *)stub);
	return 0;
}
#endif

static bool movable_prologue(u32 op)
{
	/* Anything copied verbatim into the persistent origin block must not
	 * depend on its original PC or branch elsewhere: reject control flow,
	 * exceptions/system instructions (except the observed NOP/PACIASP
	 * prologue words), ADR/ADRP and every LDR-literal variant. */
	if (op == 0xd503201f || op == 0xd503233f)
		return true;
	if ((op & 0x1c000000) == 0x14000000) /* B/BL/B.cond/CBZ/TBZ/BR/RET/system */
		return false;
	if ((op & 0x1f000000) == 0x10000000) /* ADR/ADRP */
		return false;
	if ((op & 0x3b000000) == 0x18000000) /* LDR literal, integer/SIMD/PRFM */
		return false;
	return true;
}

#ifdef DS_USERNS_LIVE
/* HMA UID Fake 0.4.0 detours one non-argument instruction, then resumes at +4.
 * Keep its entry and wrapper intact. The replacement starts at that resume
 * point, so HMA still surrounds the namespace-aware capability transition.
 * Accept only the observed SUB w8,w2,#1 / B-resume trampoline, never a general
 * relocation of another module's prologue.
 */
static int setuid_chain_offset(struct ds_hook *hook)
{
	unsigned long stub, original, inline_hook, target;
	u32 code[4], stub_code[2];
	s64 delta;

	if (strcmp(hook->name, "cap_task_fix_setuid") ||
	    (hook->saved[0] & 0xfc000000) != 0x14000000)
		return 0;
	stub = module_kallsyms_lookup_name("hma_uidfake:uf_setuid_stub");
	original = module_kallsyms_lookup_name("hma_uidfake:uf_setuid_orig");
	inline_hook = module_kallsyms_lookup_name("hma_uidfake:uf_setuid_inline_hook");
	delta = sign_extend64(hook->saved[0] & 0x03ffffff, 25) * 4;
	target = hook->address + delta;
	if (!stub || !original || !inline_hook || target != stub ||
	    safe_read(code, (void *)original, sizeof(code)) ||
	    safe_read(stub_code, (void *)stub, sizeof(stub_code)) ||
	    code[0] != 0x51000448 || (code[1] & 0xfc000000) != 0x14000000 ||
	    code[2] || code[3] || stub_code[0] != 0xd50324df ||
	    (stub_code[1] & 0xfc000000) != 0x14000000 ||
	    !matching_cfi(hook->address, hook->replacement) ||
	    !matching_cfi(inline_hook, hook->replacement))
		return -EOPNOTSUPP;
	delta = sign_extend64(code[1] & 0x03ffffff, 25) * 4;
	if (original + 4 + delta != hook->address + 4)
		return -EOPNOTSUPP;
	delta = sign_extend64(stub_code[1] & 0x03ffffff, 25) * 4;
	if (stub + 4 + delta != inline_hook)
		return -EOPNOTSUPP;
	pr_info("preserving HMA setuid entry; replacing native resume body\n");
	return 4;
}
#endif

static int prepare_hook(struct ds_hook *hook)
{
	char symbol[KSYM_SYMBOL_LEN];
	char *start, *end;
	unsigned long offset, size;
	int entry_offset = 0;
	bool short_entry = false;

	hook->patch_words = ARRAY_SIZE(hook->saved);
	hook->address = kallsyms_name_to_addr(hook->name);
	if (!hook->address || (hook->address & 3) ||
	    safe_read(hook->saved, (void *)hook->address, sizeof(hook->saved)))
		return -ENOENT;

#ifdef DS_USERNS_LIVE
	entry_offset = setuid_chain_offset(hook);
	if (entry_offset < 0)
		return entry_offset;
	if (entry_offset) {
		hook->address += entry_offset;
		if (safe_read(hook->saved, (void *)hook->address, sizeof(hook->saved)))
			return -EFAULT;
	}
#endif
	/* Direct entry branches preserve the host prefix. Local direct-call-only
	 * functions can lack a KCFI word; compare hashes only for pointer slots.
	 */
	sprint_symbol(symbol, hook->address);
	start = strchr(symbol, '+');
	if (!start)
		return -EINVAL;
	offset = simple_strtoul(start + 1, &end, 0);
	if (end == start + 1 || *end != '/')
		return -EINVAL;
	start = end + 1;
	size = simple_strtoul(start, &end, 0);
	if (end == start || offset != entry_offset || size < entry_offset + sizeof(hook->saved))
		return -EINVAL;
	/* kallsyms size includes the next function's KCFI prefix. A short
	 * return/tail-call may therefore leave fewer than 16 patchable bytes. */
	{
		unsigned int i;
		for (i = 0; i + 1 < ARRAY_SIZE(hook->saved); i++) {
			u32 op = hook->saved[i];
			if ((op & 0xfffffc1f) == 0xd65f0000 ||
			    op == 0xd65f0bff || op == 0xd65f0fff ||
			    (op & 0xfc000000) == 0x14000000) {
				/* A 12-byte leaf can use ADRP/ADD/BR within 4 GiB.
				 * Keep the fourth word (often the next KCFI hash). */
				if (i == 2 && !hook->original && !hook->passthrough) {
					short_entry = true;
					break;
				}
				pr_err("short entry %s cannot hold a branch: %08x %08x %08x %08x\n",
				       hook->name, hook->saved[0], hook->saved[1], hook->saved[2], hook->saved[3]);
				if ((op & 0xfc000000) == 0x14000000) {
					long delta = sign_extend64(op & 0x03ffffff, 25) * 4;
					pr_err("entry branch destination: %pS\n",
					       (void *)(hook->address + i * 4 + delta));
				}
				return -EOPNOTSUPP;
			}
		}
	}
	if (hook->original || hook->passthrough) {
		unsigned int i;
		for (i = 0; i < ARRAY_SIZE(hook->saved); i++) {
			if (!movable_prologue(hook->saved[i])) {
				pr_err("unsupported original prologue %s word %u: %08x\n",
				       hook->name, i, hook->saved[i]);
				return -EOPNOTSUPP;
			}
		}
	}
	if (short_entry) {
		s64 pages = ((s64)(hook->replacement & PAGE_MASK) -
			     (s64)(hook->address & PAGE_MASK)) >> PAGE_SHIFT;
		u32 imm;
		if (PAGE_SHIFT != 12 || pages < -(1L << 20) || pages >= (1L << 20))
			return -ERANGE;
		imm = (u32)pages & 0x1fffff;
		hook->patch[0] = 0x90000010 | ((imm & 3) << 29) | ((imm >> 2) << 5);
		hook->patch[1] = 0x91000210 | ((hook->replacement & 0xfff) << 10);
		hook->patch[2] = 0xd61f0200;
		hook->patch_words = 3;
		return 0;
	}
	/* ldr x16, .+8; br x16; .quad destination. CFI type prefixes stay intact. */
	hook->patch[0] = 0x58000050;
	hook->patch[1] = 0xd61f0200;
	hook->patch[2] = lower_32_bits(hook->replacement);
	hook->patch[3] = upper_32_bits(hook->replacement);
#ifdef DS_USERNS_LIVE
	if (hook->passthrough) {
		int ret = ds_pass_build_stub(hook);

		if (ret)
			return ret;
		hook->patch[2] = lower_32_bits(hook->stub);
		hook->patch[3] = upper_32_bits(hook->stub);
	}
#endif
	return 0;
}

static int write_hook(struct ds_hook *hook, bool restore)
{
	unsigned int i;
	int ret;

	for (i = 0; i < hook->patch_words; i++) {
		ret = aarch64_insn_patch_text_nosync((void *)(hook->address + i * 4),
					 restore ? hook->saved[i] : hook->patch[i]);
		if (ret)
			return ret;
	}
	return 0;
}

static int install_stopped(void *unused)
{
	unsigned int i;
	int ret;
	for (i = 0; i < ARRAY_SIZE(hooks); i++) {
		struct ds_hook *h = &hooks[i];
		u32 code[8];
		unsigned int j;
		if (!h->original)
			continue;
		memcpy(code, h->saved, sizeof(h->saved));
		code[4] = 0x58000050;
		code[5] = 0xd61f0200;
		code[6] = lower_32_bits(h->address + sizeof(h->saved));
		code[7] = upper_32_bits(h->address + sizeof(h->saved));
		for (j = 0; j < ARRAY_SIZE(code); j++) {
			ret = aarch64_insn_patch_text_nosync(&h->original[j], code[j]);
			if (ret)
				goto rollback;
		}
	}

	for (i = 0; i < ARRAY_SIZE(hooks); i++) {
		ret = write_hook(&hooks[i], false);
		if (ret)
			goto rollback;
	}
	for (i = 0; i < ARRAY_SIZE(proc_hooks); i++) {
		ret = write_hook(&proc_hooks[i], false);
		if (ret)
			goto rollback;
	}
	WRITE_ONCE(init_pid_ns.ns.ops, &pidns_operations);
	for (i = 0; i < ARRAY_SIZE(ipc_syscalls); i++) {
		ret = write_syscall(&ipc_syscalls[i], false);
		if (ret) {
			WRITE_ONCE(init_pid_ns.ns.ops, NULL);
			goto rollback;
		}
	}
	WRITE_ONCE(ds_ipc_active, true);
	for (i = 0; i < ARRAY_SIZE(callback_hooks); i++) {
		ret = write_pointer(callback_hooks[i].slot, callback_hooks[i].replacement);
		if (ret) {
			WRITE_ONCE(ds_ipc_active, false);
			WRITE_ONCE(init_pid_ns.ns.ops, NULL);
			goto rollback;
		}
	}
#ifdef DS_USERNS_LIVE
	WRITE_ONCE(init_user_ns.ns.ops, &userns_operations);
#endif
	return 0;

rollback:
	for (i = 0; i < ARRAY_SIZE(callback_hooks); i++)
		if (write_pointer(callback_hooks[i].slot, callback_hooks[i].saved))
			panic("droidspaces_ns: callback rollback failed");
	for (i = 0; i < ARRAY_SIZE(ipc_syscalls); i++)
		if (write_syscall(&ipc_syscalls[i], true))
			panic("droidspaces_ns: syscall rollback failed");
	/* Do not resume CPUs with an incomplete set of lifecycle replacements. */
	for (i = 0; i < ARRAY_SIZE(hooks); i++)
		if (write_hook(&hooks[i], true))
			panic("droidspaces_ns: hook rollback failed");
	for (i = 0; i < ARRAY_SIZE(proc_hooks); i++)
		if (write_hook(&proc_hooks[i], true))
			panic("droidspaces_ns: proc hook rollback failed");
	return ret;
}

int ds_hooks_prepare(void)
{
	unsigned int i;
	int ret;

	if (IS_ENABLED(CONFIG_ARM64_BTI_KERNEL) || init_pid_ns.ns.ops)
		return -EOPNOTSUPP;
#ifdef DS_USERNS_LIVE
	ret = ds_pass_init();
	if (ret) {
		pr_err("init-userns pass-through support unavailable: %d\n", ret);
		return ret;
	}
#endif
	ret = prepare_callback_hooks();
	if (ret)
		return ret;
	syscall_table = (void *)kallsyms_name_to_addr("sys_call_table");
	if (!syscall_table)
		return -ENOENT;
	for (i = 0; i < ARRAY_SIZE(ipc_syscalls); i++) {
		struct ds_syscall_hook *hook = &ipc_syscalls[i];
		if (safe_read(&hook->saved, &syscall_table[hook->nr], sizeof(hook->saved)) ||
		    hook->saved != kallsyms_name_to_addr(hook->name)) {
			pr_err("syscall %u no longer points to %s\n", hook->nr, hook->name);
			return -EOPNOTSUPP;
		}
		if (hook->nr == __NR_reboot)
			ds_native_reboot = (void *)hook->saved;
		if (hook->nr == __NR_memfd_create)
			ds_native_memfd_create = (void *)hook->saved;
		if (!matching_cfi(hook->saved, hook->replacement)) {
			pr_err("CFI mismatch for %s\n", hook->name);
			return -EPROTOTYPE;
		}
	}
	proc_hooks[0] = (struct ds_hook)HOOK("proc_ns_dir_readdir",
					ds_proc_ns_dir_operations.iterate_shared);
	proc_hooks[1] = (struct ds_hook)HOOK("proc_ns_dir_lookup",
					ds_proc_ns_dir_inode_operations.lookup);
	for (i = 0; i < ARRAY_SIZE(hooks); i++) {
		ret = prepare_hook(&hooks[i]);
		if (ret) {
			pr_err("cannot prepare hook %s: %d\n", hooks[i].name, ret);
			return ret;
		}
	}
	for (i = 0; i < ARRAY_SIZE(proc_hooks); i++) {
		ret = prepare_hook(&proc_hooks[i]);
		if (ret)
			return ret;
	}
	pr_info("entry preflight passed: %zu functions, %zu syscalls, %zu callbacks; no patches written\n",
		ARRAY_SIZE(hooks) + ARRAY_SIZE(proc_hooks), ARRAY_SIZE(ipc_syscalls), ARRAY_SIZE(callback_hooks));
	return 0;
}

int ds_hooks_install(void)
{
	int ret = ds_hooks_prepare();

	if (ret)
		return ret;
	ret = stop_machine(install_stopped, NULL, NULL);
	if (!ret)
		WRITE_ONCE(ds_hooks_active, true);
	return ret;
}

/*
 * Teardown runs in the reverse order of the install so no window exists where a
 * callback or namespace operation still points into this module after its code
 * is gone.  Everything that install_stopped() wrote is restored from `saved`.
 */
static int uninstall_stopped(void *unused)
{
	unsigned int i;
	int ret;

	WRITE_ONCE(ds_ipc_active, false);
#ifdef DS_USERNS_LIVE
	WRITE_ONCE(init_user_ns.ns.ops, NULL);
#endif
	WRITE_ONCE(init_pid_ns.ns.ops, NULL);

	for (i = 0; i < ARRAY_SIZE(callback_hooks); i++) {
		ret = write_pointer(callback_hooks[i].slot, callback_hooks[i].saved);
		if (ret)
			goto fail;
	}
	for (i = 0; i < ARRAY_SIZE(ipc_syscalls); i++) {
		ret = write_syscall(&ipc_syscalls[i], true);
		if (ret)
			goto fail;
	}
	for (i = 0; i < ARRAY_SIZE(hooks); i++) {
		ret = write_hook(&hooks[i], true);
		if (ret)
			goto fail;
	}
	for (i = 0; i < ARRAY_SIZE(proc_hooks); i++) {
		ret = write_hook(&proc_hooks[i], true);
		if (ret)
			goto fail;
	}
	return 0;

fail:
	/* A partial restore would leave live callers branching into freed code. */
	panic("droidspaces_ns: uninstall restore failed at index %u: %d\n", i, ret);
}

int ds_hooks_uninstall(void)
{
	int ret;

	if (!READ_ONCE(ds_hooks_active))
		return 0;
	ret = stop_machine(uninstall_stopped, NULL, NULL);
	if (ret)
		return ret;
	/*
	 * stop_machine() only guarantees nobody is in the hook *during* the
	 * restore.  A CPU that entered the trampoline just before it can still be
	 * inside, and the trampoline is module memory that the caller is about to
	 * free.  Drain those contexts before returning, or the unload races with
	 * live callers that branch into freed text.
	 */
	synchronize_rcu();
	WRITE_ONCE(ds_hooks_active, false);
	return 0;
}

# 状态矩阵

当前阶段: **android16-6.12 开发收尾 (仅 dev 工件)**. 其他 7 个 KMI, Droidspaces, NixOS 已由项目所有者搁置; 不建 tag. 下表中的 O/native 分类尚无独立内核态等价审计证据. 真实热卸载/热重载尚未在真机验证, E5 真机未验证. core ABI 2 (单入口 `rw`: read/write/xchg/cas/probe, 锁内执行, 文本刷 icache; inline hook 经内嵌 droid-hook; 只换指针的槽用 `patch_pointer`) 已实现; ABI 2 路径的 QEMU 语义差分 (device image + AOSP oracle) 已零差异通过, 真机门控待运行. feature 状态与证据以本表为准; 未在表中写为 native 的能力不得对外宣称.

状态等级见 [README](../README.md).

| 功能 | 目标等级 | 当前状态 | 说明 |
|---|---|---|---|
| core ABI / symbol / patch / hook / panic | N/A | development | ABI 2 (单入口 `rw`, `patch_pointer`, inline hook 经内嵌 droid-hook); 本地静态检查与 host 测试通过; ABI 2 语义差分在 QEMU (core/ns/tmpfsx/cgpids/devtmpfs 与 netfilter/ipset, device image + AOSP oracle) 零差异通过, 真机门控未运行 |
| PID_NS / IPC_NS / SYSVIPC / POSIX_MQUEUE | R | development | PID/IPC/SysV/mqueue, nested PID, 重复创建销毁循环与嵌套 Debian 容器 smoke 通过; pidfd setns 与加载前已存在 task 的 `ipc_ns` 回填可用, `setns(CLONE_NEWIPC)` 成功; 卸载先 `ds_ns_quiesce()` (挡新入口 + RCU + 等 `ds_ns_inflight` 归零, drain 不设超时出口) 再卸 hook 与释放, `hooks.c` 四个安装表 (inline hook/syscall/callback/proc ns) 的替换体与模块安装的 `/proc/*/ns` link、`proc_ns_operations` 回调经 `ns-guard.h` 宏或旧式成对计数纳入 `ds_ns_inflight`, 可拒绝入口持 `try_module_get`, 必须路径只计数, 裸 `rmmod` 在有在途调用时返回 EAGAIN; 卸载在还原 hook 前于 `DS_USERNS_LIVE` 下运行 `ds_userns_pre_restore_drain()` 等待待执行的 superblock/FUSE/credential 销毁回调完成直到 `live_namespaces` 归零; host 审计测试遍历上述表与回调并拒绝新增无守卫条目; QEMU 并发门控在测试负载停止后可完成卸载且无 WARN/Oops/panic; 真机旧构件上阻塞在受守卫的 userns socket 接收 hook 内的常驻系统线程持续持有模块引用, `dnskctl unload ns` 返回 `EAGAIN` 而无法进入卸载流程; 新构件的阻塞型 socket 接收 hook 对 init user namespace 调用经持久分发器直通原生序言, QEMU 并发门控在卸载/重载期间保留常驻 init-ns 阻塞读进程并已通过 (卸载、重载、再次卸载均收敛); 真实热卸载/热重载尚未在真机验证; 完整 R 验收待容器负载测试 |
| DEVTMPFS | R | development | 内核无 `CONFIG_DEVTMPFS`, E 路线已落地: 模块自带 fs 类型接进内核, VFS 在真实 sb/dentry/inode 上执行, `/proc/filesystems` 可列出且 `mount(2)` 共享同一 sb; #1 触发点时序已验证 (READY/ADD/DEL/ROLLBACK 四 marker, entry 重载后探针可区分); 剩余差距 #2 worker 凭据/SELinux 域, #3 `/dev` 自动挂载与 `devtmpfs.mount=`, #4 kthread namespace/root, #5 线程名/日志/参数, #6 unload/reload 旧 sb; 等价性待一次 Action 差分; 内核自带 devtmpfs 时 `-EEXIST` 拒绝; active 真机通过; Docker/droidspaces 工作负载待完成 |
| xt_addrtype / nft target subset / REJECT / RECENT / IP6 NAT | R | development | active load/unload 与 netns 内 addrtype/recent/REJECT/ipset/xt_set 规则通过; 原生 REJECT 正确跳过; 内核缺 `IP6_NF_NAT` 时由模块补齐 legacy `nat` 表 (DNAT/MASQUERADE, 未导出符号由加载器解析); UFW/Fail2ban 与 Docker legacy+nft bridge/NAT 通过 |
| IP_SET / HASH_IP / HASH_NET / XT_SET | R | development | 6.12 构建/导出/QEMU hash 语义与 QEMU 卸载通过; 设备 no-compat ABI 修复后 insmod 与 `xt_set` 注册通过; 设备 rmmod 与 EL0 建集合未验证 (设备无 ipset 工具); iptables 规则与容器验收待完成 |
| USER_NS + idmapped/child overlay/FUSE/selftests | D → N | native | AOSP oracle 与设备 LKM 门通过: idmap, child-userns overlay, FUSE, 嵌套 userns, 非特权 UID, mount_setattr selftest, `DNSK_USERNS_OK`; SELinux Enforcing 下从 KSU su 域整套通过 |
| TMPFS_XATTR / POSIX_ACL (全局 Native 语义) | D → N | development | ACL 按 `simple_set_acl` 语义写入 inode 缓存, 不落 simple_xattr 树; `-o acl`/`-o noacl` 透传原解析并返回 EINVAL (与 native 一致); sizing/fill 共用同一账目; ABI 2 inline 迁移后 QEMU 语义差分零差异通过, 真机门控未运行; E2/E3 证据未补 |
| CGROUP_PIDS (native slot 注入) | N | native | 真实 pids cgroup_subsys 注入 net_prio slot 7; 默认 native (`native=0` 保留 virtual fallback); native 注册, controllers/subtree, max/current/peak/events, fork EAGAIN, 迁移, 并发 fork/rmdir stress 与 Docker `--pids-limit` 同一 QEMU run 通过; AOSP Native oracle 差分 marker 逐项一致; v1 标 unsupported; `rw_reloc` 仍是未编译原型, 未 patch `CGROUP_SUBSYS_COUNT` 立即数与影子数组, 非可用的第 9 槽 |
| CFS_BANDWIDTH | N/N/A | native/待按 KMI 核对 | 不写 LKM |
| FUSE / OverlayFS / NET_NS / UTS / TIME / CGROUP ns | N | native | USER_NS 场景单独验收 |

## 状态判据

- 只有 CI/QEMU/真机证据支持的结论才计入; 没有证据时保持 not-shipped
- 本阶段只产 dev 工件, 不建 tag

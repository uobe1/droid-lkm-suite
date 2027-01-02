# dnskctl 命令手册

设备侧唯一受支持的用户态入口
所有命令读取真实系统状态, 不缓冲, 不美化

约定:

- `--json` 输出单行 JSON 对象; 退出码仍然反映错误
- 正常结果到 stdout, 错误到 stderr
- 退出码: `0` 成功, `1` 错误, `2` 用法错误, `3` 功能不可用, `4` 繁忙 (`EAGAIN`, 仍有调用在途)
- 除 `probe`/`cap`/`status`/`config`/`catalog`/`monitor`/`logs`/`doctor` 这类只读命令外, 其余都会在动手前跑 `dnsk-preflight`; preflight 失败则拒绝继续

## 服务模型

服务: `core ns devtmpfs netfilter ipset cgpids tmpfsx`
依赖: 每个 feature 依赖 `core`; `ipset` 还依赖 `ns`

服务按依赖顺序启动, 按逆序停止. `start` 会补齐缺失依赖; `stop` 在仍有已加载的被依赖
服务时拒绝执行, 需要把这些服务一并列出. 不存在一键全开或全关命令, 全量操作由用户
显式列出服务或由依赖图驱动.

| 命令 | 作用 |
|---|---|
| `status [service...] [--json]` | 状态, 健康, 引用, holders, 依赖, 被依赖, 当前 loader |
| `start <service...>` | 加载服务及缺失依赖; 幂等; 失败回滚本次已加载服务 |
| `stop <service...>` | 卸载服务; 有已加载被依赖服务时拒绝; 在途 `EAGAIN` 返回退出码 4 |
| `restart <service...>` | 先 stop 再 start |
| `reload <service...>` | 热重载尚未实现; 如实返回不可用 (退出码 3) |
| `enable [core]` | 允许下次开机自动加载 core |
| `disable [core]` | 跳过下次开机自动加载 core |
| `logs [service] [lines]` | 查看日志尾部; 指定 service 时只显示该服务事件 |
| `doctor [--last-panic] [--json]` | 收集 dmesg / pstore / panic 证据 |
| `catalog [--json]` | 列出服务及依赖关系 |
| `config [--json]` | 显示生效的 loader, 配置来源与路径 |
| `monitor [--json]` | 每次调用输出一份状态快照 (供轮询) |

`status --json` / `monitor --json` 包含 `loader` (`name`/`source`/`binary`)、`services`
(`state`/`health`/`refcnt`/`holders`/`deps`/`dependants`) 与 `modules` 兼容字段.
`health` 取值: `ready` (已加载且无引用和 holders), `referenced` (已加载但有引用),
`stopped` (未加载).

## 探测与状态

| 命令 | 作用 |
|---|---|
| `probe [--json]` | 报告设备 / KMI / ksud / cgroup 事实 |
| `cap [--json]` | 报告 core 的能力与状态 |

## 模块级命令

| 命令 | 作用 |
|---|---|
| `preflight [feature]` | 跑设备侧预检, 默认 `core` |
| `load <feature>` | 加载一个 feature(幂等, 重复调用不报错) |
| `unload <feature>` | 尝试卸载: 查引用, 查依赖, 卸载后复验; 在途或常驻引用时返回 `EAGAIN` (退出码 4) |
| `profile <name>` | 加载一个命名 profile |

`load` 与 `unload` 的后端由 `DNSK_LOADER` 选择, 两者始终一致:

- `lkmins`(默认)-- 加载调 `lkmctl insmod`, 卸载调 `lkmctl rmmod`
- `ksud` -- 加载走 KernelSU, 卸载走 busybox `rmmod`

`config --json` 明确报告当前 loader, 来源 (`env:DNSK_LOADER` 或 `default`), 解析到的
二进制路径以及模块/状态/policy 路径; 不靠散落的环境变量猜测.

`unload` 的引用检查, 依赖检查, cgpids quiesce 与 dmesg 告警扫描在两条路径上都
执行, `lkmctl` 只替换最后的 `delete_module(2)` 调用

热重载 (`reload`) 尚未实现, 命令返回退出码 3 并说明改用 `restart`. `restart` 的真实
热卸载收敛语义见 [卸载安全](../architecture/unload-safety.md).

## 开机行为

| 命令 | 作用 |
|---|---|
| `enable` / `disable` | 允许 / 跳过下次开机的 core 自动加载; 仅 `core` 支持开机自动加载 |
| `boot-begin` / `boot-ok` / `boot-check` | 开机守卫的三步, 供 init 脚本调用 |

## cgroup 准备

| 命令 | 作用 |
|---|---|
| `cgroup-prep [--plan]` | 探测 cgroup v1/v2 路径, **不做修改** |
| `cgroup-prep --bind <root>` | 把已有 `/dev/{memcg, cpuctl, cpuset, blkio}` 按同名绑进 `<root>` |
| `cgroup-prep --delegate <dir>` | 在 `<dir>` 的 `cgroup.subtree_control` 开启 cpuset/cpu/io/memory/pids(仅 v2) |

`--plan` 只打印将要做什么, 用于确认; 不加 `--plan` 才真正执行

## 存储

| 命令 | 作用 |
|---|---|
| `storage-loop create <img> <size> [ext4\|f2fs]` | 创建稀疏 loop 镜像, 不挂载 |
| `storage-loop remove <img>` | 卸载 (尽力) 并删除镜像 |

## 帮助

`dnskctl help` 打印上述命令清单
命令的**实现**是权威, 本文件只描述契约;
两者不一致时以脚本为准并修正本文件

# SPDX-License-Identifier: GPL-3.0-only
"""Every dnsk_ns hook replacement must enter the shared unload accounting.

The unload protocol in ``test_ns_unload_quiesce`` relies on ``ds_ns_inflight``
and the module reference taken by ``ds_ns_enter()``.  A hook replacement that
bypasses that accounting can execute or sleep in module text while
``rmmod dnsk_ns`` tears the module down; a missing guard was reproduced on
``unix_stream_read_generic``, and the whole installed replacement surface
must be covered.

This test parses the actual hook tables in ``features/ns/vendor/port/hooks.c``
(``hooks[]``, ``ipc_syscalls[]``, callback replacements and ``proc_hooks``) and
checks every replacement body in the vendored C sources.  A replacement must
either use ``ns-guard.h``'s cleanup macros (``DS_GUARD_RETURN``/
``DS_GUARD_HOLD``) or the legacy paired ``ds_ns_enter``/
``ds_ns_leave`` or ``ds_ns_hold``/``ds_ns_unhold`` accounting.  Entries on an
explicit exemption list are allowed only with a non-empty rationale.  Adding a
new unguarded entry fails the audit; the synthetic tests below prove it.
"""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
NS_DIR = ROOT / "features" / "ns"
VENDOR = NS_DIR / "vendor"
HOOKS_C = VENDOR / "port" / "hooks.c"
GUARD_H = VENDOR / "ns-guard.h"

# Explicit exemptions from the in-flight guard.  Every entry must map a hook
# replacement target to a non-empty rationale; the current tree needs none
# because every replacement runs through the shared accounting guard.
EXEMPT = {}

DS_GUARD_MACRO_RE = re.compile(
    r"^\s*(DS_GUARD_RETURN|DS_GUARD_HOLD)\s*\("
)
DS_ANY_MACRO_RE = re.compile(r"\bDS_GUARD_(?:RETURN|HOLD)\s*\(")
LEGACY_ENTER_RE = re.compile(r"\bds_ns_enter\s*\(")
LEGACY_LEAVE_RE = re.compile(r"\bds_ns_leave\s*\(")
LEGACY_HOLD_RE = re.compile(r"\bds_ns_hold\s*\(")
LEGACY_UNHOLD_RE = re.compile(r"\bds_ns_unhold\s*\(")


def _skip_ws_comments(text, pos):
    while pos < len(text):
        if text[pos].isspace():
            pos += 1
        elif text.startswith("//", pos):
            end = text.find("\n", pos)
            return len(text) if end < 0 else _skip_ws_comments(text, end + 1)
        elif text.startswith("/*", pos):
            end = text.find("*/", pos + 2)
            return len(text) if end < 0 else _skip_ws_comments(text, end + 2)
        else:
            break
    return pos


def _find_matching(text, open_idx, open_ch, close_ch):
    depth = 0
    i = open_idx
    state = "code"
    while i < len(text):
        c = text[i]
        n = text[i + 1] if i + 1 < len(text) else ""
        if state == "code":
            if c == "/" and n == "/":
                state = "line"
                i += 2
                continue
            if c == "/" and n == "*":
                state = "block"
                i += 2
                continue
            if c == '"':
                state = "string"
                i += 1
                continue
            if c == "'":
                state = "char"
                i += 1
                continue
            if c == open_ch:
                depth += 1
            elif c == close_ch:
                depth -= 1
                if depth == 0:
                    return i
        elif state == "line":
            if c == "\n":
                state = "code"
        elif state == "block":
            if c == "*" and n == "/":
                state = "code"
                i += 2
                continue
        elif state in ("string", "char"):
            quote = '"' if state == "string" else "'"
            if c == "\\":
                i += 2
                continue
            if c == quote:
                state = "code"
        i += 1
    return -1


def _body_at(text, brace_idx):
    close = _find_matching(text, brace_idx, "{", "}")
    if close < 0:
        return None
    return text[brace_idx:close + 1]


def _strip_code_noise(text):
    """Blank out comments and string/char literals for guard-token matching."""
    out = []
    i = 0
    state = "code"
    while i < len(text):
        c = text[i]
        n = text[i + 1] if i + 1 < len(text) else ""
        if state == "code":
            if c == "/" and n == "/":
                state = "line"
                out.append(" ")
                i += 2
                continue
            if c == "/" and n == "*":
                state = "block"
                out.append(" ")
                i += 2
                continue
            if c in ('"', "'"):
                state = "string" if c == '"' else "char"
                out.append(" ")
                i += 1
                continue
            out.append(c)
        elif state == "line":
            if c == "\n":
                state = "code"
                out.append(c)
        elif state == "block":
            if c == "*" and n == "/":
                state = "code"
                i += 2
                continue
        else:
            quote = '"' if state == "string" else "'"
            if c == "\\":
                i += 2
                continue
            if c == quote:
                state = "code"
        i += 1
    return "".join(out)


def _build_alias_map(files):
    """Map a hook target symbol to source aliases renamed by names.h macros."""
    rev = {}
    for text in files.values():
        for m in re.finditer(
            r"(?m)^\s*#define\s+([A-Za-z_]\w*)\s+((?:__arm64_sys_)?ds_\w+)\s*(?:$|[/])",
            text,
        ):
            alias, target = m.group(1), m.group(2)
            if alias != target:
                rev.setdefault(target, set()).add(alias)
    return rev


def _find_definition(files, aliases, target):
    """Return ``(path, body)`` for a hook target definition, or ``None``."""
    c_files = sorted(
        (p, t) for p, t in files.items() if str(p).endswith(".c")
    )

    if target.startswith("__arm64_sys_ds_"):
        short = target[len("__arm64_sys_ds_"):]
        for macro in (short, "ds_" + short):
            pat = re.compile(
                r"SYSCALL_DEFINE\d+\s*\(\s*" + re.escape(macro) + r"\s*[,)]"
            )
            for path, text in c_files:
                m = pat.search(text)
                if not m:
                    continue
                open_paren = text.find("(", m.start())
                close = _find_matching(text, open_paren, "(", ")")
                brace = _skip_ws_comments(text, close + 1)
                if brace < len(text) and text[brace] == "{":
                    return path, _body_at(text, brace)

    candidates = {target} | aliases.get(target, set())
    for path, text in c_files:
        for cand in candidates:
            pat = re.compile(
                r"(?m)^([A-Za-z_][\w \t\*]*?)\b" + re.escape(cand) + r"\s*\("
            )
            for m in pat.finditer(text):
                line_start = text.rfind("\n", 0, m.start()) + 1
                if text[line_start:m.start()].strip().startswith("#"):
                    continue
                open_paren = text.find("(", m.start() + len(m.group(1)))
                close = _find_matching(text, open_paren, "(", ")")
                if close < 0:
                    continue
                brace = _skip_ws_comments(text, close + 1)
                if brace < len(text) and text[brace] == "{":
                    return path, _body_at(text, brace)
    return None


def _initializer_region(text, header_re):
    m = re.search(header_re, text)
    if not m:
        return ""
    brace = text.find("{", m.start())
    close = _find_matching(text, brace, "{", "}")
    if brace < 0 or close < 0:
        return ""
    return text[brace:close + 1]


def _resolve_proc_field(files, aliases, struct_target, field):
    candidates = {struct_target} | aliases.get(struct_target, set())
    for path, text in files.items():
        if not str(path).endswith(".c"):
            continue
        for cand in candidates:
            pat = re.compile(
                r"\bstruct\s+[A-Za-z_]\w*\s+" + re.escape(cand) + r"\s*=\s*\{"
            )
            m = pat.search(text)
            if not m:
                continue
            brace = text.find("{", m.start())
            block = _body_at(text, brace)
            if not block:
                continue
            fm = re.search(
                r"\." + re.escape(field) + r"\s*=\s*([A-Za-z_]\w*)", block
            )
            if fm:
                return fm.group(1)
    return None


def parse_hook_entries(hooks_src, files, aliases=None):
    if aliases is None:
        aliases = _build_alias_map(files)
    entries = []

    hooks_region = _initializer_region(
        hooks_src, r"static\s+struct\s+ds_hook\s+hooks\[\]\s*=\s*\{"
    )
    for m in re.finditer(
        r"HOOK(?:_ORIGINAL|_PASSTHROUGH)?\(\s*\"([^\"]+)\"\s*,\s*([A-Za-z0-9_]+)",
        hooks_region,
    ):
        entries.append({
            "kind": "hook",
            "name": m.group(1),
            "target": m.group(2),
            "locator": m.group(2),
        })

    syscall_region = _initializer_region(
        hooks_src,
        r"static\s+struct\s+ds_syscall_hook\s+ipc_syscalls\[\]\s*=\s*\{",
    )
    for m in re.finditer(r"IPC_SYSCALL\(\s*([A-Za-z0-9_]+)\s*\)",
                         syscall_region):
        name = m.group(1)
        entries.append({
            "kind": "syscall",
            "name": name,
            "target": "__arm64_sys_ds_" + name,
            "locator": "__arm64_sys_" + name,
        })

    cb_start = hooks_src.find("static int prepare_callback_hooks(void)")
    cb_end = hooks_src.find("#define DECLARE_IPC_SYSCALL", cb_start)
    cb_region = hooks_src[cb_start:cb_end] if cb_start >= 0 and cb_end > 0 else ""
    for m in re.finditer(
        r"(?:->|\.)replacement\s*=\s*(?:\(unsigned long\)\s*)?([A-Za-z0-9_]+)",
        cb_region,
    ):
        entries.append({
            "kind": "callback",
            "name": "callback",
            "target": m.group(1),
            "locator": m.group(1),
        })

    proc_start_match = re.search(r"proc_hooks\[[^\]]*\]\s*=", hooks_src)
    proc_start = proc_start_match.start() if proc_start_match else -1
    proc_end = hooks_src.find(
        "for (i = 0; i < ARRAY_SIZE(hooks); i++) {", max(proc_start, 0)
    )
    proc_region = hooks_src[proc_start:proc_end] if (
        proc_start >= 0 and proc_end > 0
    ) else ""
    for m in re.finditer(
        r"HOOK(?:_ORIGINAL)?\(\s*\"([^\"]+)\"\s*,\s*"
        r"([A-Za-z0-9_]+)(?:\.([A-Za-z0-9_]+))?\s*\)",
        proc_region,
    ):
        hook_name, first, field = m.groups()
        if field:
            locator = first + "." + field
            resolved = _resolve_proc_field(files, aliases, first, field)
            entries.append({
                "kind": "proc_hook",
                "name": hook_name,
                "target": resolved,
                "locator": locator,
            })
        else:
            entries.append({
                "kind": "proc_hook",
                "name": hook_name,
                "target": first,
                "locator": first,
            })
    return entries


def parse_auxiliary_entries(files):
    """Module callbacks installed through namespace-operation structs."""
    entries = []
    fields = ("get", "put", "install", "owner", "get_parent")
    for path, text in files.items():
        if not path.endswith(".c"):
            continue
        for m in re.finditer(
            r"\bconst\s+struct\s+proc_ns_operations\s+([A-Za-z_]\w*)\s*=\s*\{",
            text,
        ):
            brace = text.find("{", m.start())
            block = _body_at(text, brace)
            if not block:
                continue
            for field in fields:
                fm = re.search(r"\." + field + r"\s*=\s*([A-Za-z_]\w*)", block)
                if fm:
                    entries.append({
                        "kind": "ns_op",
                        "name": m.group(1) + "." + field,
                        "target": fm.group(1),
                        "locator": m.group(1) + "." + field,
                    })
        m = re.search(
            r"static\s+const\s+struct\s+inode_operations\s+"
            r"proc_ns_link_inode_operations\s*=\s*\{",
            text,
        )
        if m:
            brace = text.find("{", m.start())
            block = _body_at(text, brace)
            if block:
                for field in ("get_link", "readlink"):
                    fm = re.search(
                        r"\." + field + r"\s*=\s*([A-Za-z_]\w*)", block
                    )
                    if fm:
                        entries.append({
                            "kind": "proc_callback",
                            "name": "proc_ns_link." + field,
                            "target": fm.group(1),
                            "locator": "proc_ns_link." + field,
                        })
        if "proc_ns_instantiate" in text:
            entries.append({
                "kind": "proc_callback",
                "name": "proc_ns_instantiate",
                "target": "proc_ns_instantiate",
                "locator": "proc_ns_instantiate",
            })
    return entries


def guard_kind(body):
    """Classify the entry guard used by a function body, or ``None``."""
    if body is None:
        return None
    code = _strip_code_noise(body)
    inner = code[1:]  # drop the opening brace
    m = DS_GUARD_MACRO_RE.match(inner)
    if m:
        return "macro:" + m.group(1)
    if DS_ANY_MACRO_RE.search(code):
        return "macro-not-at-entry"
    if (LEGACY_ENTER_RE.search(code) and LEGACY_LEAVE_RE.search(code)):
        return "legacy:enter/leave"
    if (LEGACY_HOLD_RE.search(code) and LEGACY_UNHOLD_RE.search(code)):
        return "legacy:hold/unhold"
    return None


def validate_exemptions(exempt, all_targets):
    errors = []
    for target, reason in exempt.items():
        if not isinstance(reason, str) or not reason.strip():
            errors.append(f"exemption for {target} has no rationale")
        if target not in all_targets:
            errors.append(f"exemption for {target} is not an installed hook")
    return errors


def audit_hooks(hooks_src, files, exempt=None):
    """Audit all installed replacements against the guard rules.

    Returns a dict with ``entries``, ``guarded`` (target -> guard kind),
    ``exempt`` and ``findings`` (list of unguarded/unresolved/include issues).
    """
    exempt = exempt or {}
    aliases = _build_alias_map(files)
    entries = parse_hook_entries(hooks_src, files, aliases)
    entries.extend(parse_auxiliary_entries(files))
    findings = []
    guarded = {}
    exempted = {}
    all_targets = {
        e["target"] for e in entries if e.get("target")
    }
    findings.extend(
        {"kind": "exemption", "name": "_", "target": "_", "reason": msg}
        for msg in validate_exemptions(exempt, all_targets)
    )
    for entry in entries:
        target = entry.get("target")
        if not target:
            findings.append({
                **entry,
                "reason": "unresolved proc field " + entry["locator"],
            })
            continue
        defn = _find_definition(files, aliases, target)
        if defn is None:
            findings.append({
                **entry,
                "reason": "unresolved target definition",
            })
            continue
        path, body = defn
        kind = guard_kind(body)
        if kind is None:
            reason = exempt.get(target)
            if isinstance(reason, str) and reason.strip():
                exempted[target] = reason
            else:
                findings.append({
                    **entry,
                    "reason": "unguarded replacement body",
                })
            continue
        if kind.startswith("macro") and "ns-guard.h" not in files.get(path, ""):
            findings.append({
                **entry,
                "reason": "macro guard without ns-guard.h include",
            })
            continue
        if kind == "macro-not-at-entry":
            findings.append({
                **entry,
                "reason": "guard macro is not the first statement",
            })
            continue
        guarded[target] = kind
    return {
        "entries": entries,
        "guarded": guarded,
        "exempt": exempted,
        "findings": findings,
    }


def _load_vendor_files():
    files = {}
    for path in sorted(VENDOR.rglob("*")):
        if path.is_file() and path.suffix in (".c", ".h"):
            files[str(path.relative_to(ROOT))] = path.read_text()
    return files


class HookGuardAuditTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.files = _load_vendor_files()
        cls.hooks_src = HOOKS_C.read_text()
        cls.audit = audit_hooks(cls.hooks_src, cls.files, EXEMPT)
        cls.targets = {
            e["target"] for e in cls.audit["entries"] if e.get("target")
        }

    def test_current_tree_has_no_unguarded_or_unresolved_hooks(self):
        self.assertEqual(self.audit["findings"], [])
        self.assertGreaterEqual(len(self.audit["guarded"]), 140)
        self.assertEqual(self.audit["exempt"], {})

    def test_inventory_covers_every_installed_table(self):
        kinds = {}
        for entry in self.audit["entries"]:
            kinds[entry["kind"]] = kinds.get(entry["kind"], 0) + 1
        self.assertGreater(kinds.get("hook", 0), 100)
        self.assertGreater(kinds.get("syscall", 0), 30)
        self.assertGreaterEqual(kinds.get("callback", 0), 3)
        self.assertGreaterEqual(kinds.get("proc_hook", 0), 2)
        self.assertGreaterEqual(kinds.get("ns_op", 0), 15)
        self.assertGreaterEqual(kinds.get("proc_callback", 0), 3)

    def test_representative_families_are_guarded(self):
        expected = {
            # socket receive/send paths that previously had a guard gap
            "ds_userns_unix_dgram_recvmsg_entry",
            "ds_userns_unix_dgram_recvmsg",
            "ds_userns_unix_stream_read_generic",
            "ds_userns_unix_seqpacket_recvmsg",
            "ds_userns_netlink_recvmsg",
            "ds_userns_scm_send",
            "ds_userns_sk_getsockopt",
            # FUSE user-namespace family
            "ds_userns_fuse_get_tree",
            "ds_userns_fuse_simple_request",
            "ds_userns_fuse_get_req",
            "ds_userns_fuse_parse_param",
            "ds_userns_fuse_show_options",
            "ds_userns_fuse_permission",
            "ds_userns_fuse_getattr",
            "ds_userns_fuse_setattr",
            "ds_userns_fuse_fillattr",
            "ds_userns_fuse_change_attributes_common",
            "ds_userns_fuse_allow_current_process",
            "ds_userns_fuse_get_acl",
            "ds_userns_fuse_get_inode_acl",
            "ds_userns_fuse_set_acl",
            "ds_userns_fuse_do_set_acl",
            "ds_userns_fuse_do_get_acl",
            "ds_userns_fuse_do_setattr",
            "ds_userns_fuse_update_get_attr",
            "ds_userns_fuse_get_create_ext",
            # mount / fs context / superblock
            "__arm64_sys_ds_statmount",
            "__arm64_sys_ds_listmount",
            "ds_userns_alloc_mnt_ns",
            "ds_userns_mnt_ns_release",
            "ds_userns_free_mnt_ns",
            "ds_userns_alloc_fs_context",
            "ds_userns_vfs_dup_fs_context",
            "ds_userns_put_fs_context",
            "ds_userns_alloc_super",
            "ds_userns_sget_fc",
            "ds_userns_sget",
            "ds_userns_ovl_fill_super",
            "ds_userns_do_mount_setattr",
            "ds_userns_mount_setattr",
            # proc / stat / nsfs
            "ds_userns_proc_pid_status",
            "ds_userns_cp_statx",
            "__arm64_sys_ds_newfstat",
            "__arm64_sys_ds_newfstatat",
            "ds_userns_tgid_lookup",
            "ds_userns_tid_lookup",
            "ds_userns_tgid_readdir",
            "ds_userns_tid_readdir",
            "proc_ns_dir_readdir",
            "proc_ns_dir_lookup",
            "proc_ns_get_link",
            "proc_ns_readlink",
            "proc_ns_instantiate",
            "pidns_get",
            "pidns_put",
            "pidns_install",
            "pidns_get_parent",
            "pidns_for_children_get",
            "pidns_owner",
            "ipcns_get",
            "ipcns_put",
            "ipcns_install",
            "ipcns_owner",
            "utsns_get",
            "utsns_put",
            "utsns_install",
            "utsns_owner",
            "userns_get",
            "userns_put",
            "userns_install",
            "userns_owner",
            "ns_get_owner",
            # credentials, ucounts, namespaces
            "ds_userns_copy_creds",
            "ds_userns_prepare_creds",
            "ds_userns_prepare_kernel_cred",
            "ds_userns_put_cred",
            "ds_userns_put_cred_rcu",
            "ds_un_alloc_ucounts",
            "ds_un_put_ucounts",
            "ds_un_get_ucounts",
            "ds_un_inc_ucount",
            "ds_un_dec_ucount",
            "ds_un_inc_rlimit_ucounts",
            "ds_un_dec_rlimit_ucounts",
            "ds_userns_set_lookup",
            # vfs / exec / capability
            "ds_userns_do_faccessat",
            "ds_userns_chown_common",
            "ds_userns_begin_new_exec",
            "ds_userns_would_dump",
            "ds_userns_cap_bprm_creds_from_file",
            "ds_userns_privileged_wrt_inode_uidgid",
            "ds_userns_capable_wrt_inode_uidgid",
            "ds_userns_inode_owner_or_capable",
            # syscalls
            "__arm64_sys_ds_setns",
            "__arm64_sys_ds_unshare",
            "__arm64_sys_ds_setuid",
            "__arm64_sys_ds_reboot",
            "__arm64_sys_ds_memfd_create",
            "__arm64_sys_ds_chroot",
            "__arm64_sys_ds_getuid",
            "__arm64_sys_ds_getgroups",
            # callbacks
            "ds_bpf_init_seq_pidns",
            "ds_bpf_fini_seq_pidns",
        }
        missing = expected - set(self.audit["guarded"])
        self.assertFalse(missing, f"unguarded representative hooks: {missing}")

    def test_guard_header_uses_cleanup_and_shared_accounting(self):
        header = GUARD_H.read_text()
        for token in (
            "DS_GUARD_RETURN",
            "DS_GUARD_HOLD",
            "__cleanup__",
            "ds_ns_enter()",
            "ds_ns_leave()",
            "ds_ns_hold()",
            "ds_ns_unhold()",
        ):
            self.assertIn(token, header)
        self.assertIn("try_module_get(THIS_MODULE)",
                      (VENDOR / "port" / "ipc-task.c").read_text())

    def _assert_unguarded_fails(self, modified_hooks, extra_files,
                                 target):
        files = dict(self.files)
        files.update(extra_files)
        result = audit_hooks(modified_hooks, files, EXEMPT)
        self.assertTrue(
            any(
                f["target"] == target and f["reason"] == "unguarded replacement body"
                for f in result["findings"]
            ),
            f"adding unguarded {target} must fail audit: {result['findings']}",
        )

    def test_adding_unguarded_hook_entry_fails(self):
        modified = self.hooks_src.replace(
            "static struct ds_hook hooks[] = {",
            "static struct ds_hook hooks[] = {\n"
            "\tHOOK(\"test_unguarded_hook\", test_unguarded_hook),",
            1,
        )
        self.assertNotEqual(modified, self.hooks_src)
        self._assert_unguarded_fails(
            modified,
            {
                "features/ns/vendor/port/synthetic.c": (
                    "int test_unguarded_hook(void)\n{\n\treturn 0;\n}\n"
                )
            },
            "test_unguarded_hook",
        )

    def test_adding_unguarded_syscall_entry_fails(self):
        modified = self.hooks_src.replace(
            "IPC_SYSCALL(getuid),",
            "IPC_SYSCALL(getuid), IPC_SYSCALL(test_unguarded_syscall),",
            1,
        )
        self.assertNotEqual(modified, self.hooks_src)
        self._assert_unguarded_fails(
            modified,
            {
                "features/ns/vendor/port/synthetic.c": (
                    "SYSCALL_DEFINE0(ds_test_unguarded_syscall)\n"
                    "{\n\treturn 0;\n}\n"
                )
            },
            "__arm64_sys_ds_test_unguarded_syscall",
        )

    def test_adding_unguarded_callback_entry_fails(self):
        modified = self.hooks_src.replace(
            "#define DECLARE_IPC_SYSCALL",
            "\tcallback_hooks[0].replacement = (unsigned long)"
            "test_unguarded_callback;\n#define DECLARE_IPC_SYSCALL",
            1,
        )
        self.assertNotEqual(modified, self.hooks_src)
        self._assert_unguarded_fails(
            modified,
            {
                "features/ns/vendor/port/synthetic.c": (
                    "int test_unguarded_callback(void)\n{\n\treturn 0;\n}\n"
                )
            },
            "test_unguarded_callback",
        )

    def test_adding_unguarded_proc_hook_fails(self):
        modified = self.hooks_src.replace(
            "for (i = 0; i < ARRAY_SIZE(hooks); i++) {",
            "proc_hooks[2] = (struct ds_hook)HOOK(\"proc_test\", "
            "test_proc_ops.iterate_shared);\n"
            "\tfor (i = 0; i < ARRAY_SIZE(hooks); i++) {",
            1,
        )
        self.assertNotEqual(modified, self.hooks_src)
        self._assert_unguarded_fails(
            modified,
            {
                "features/ns/vendor/port/synthetic.c": (
                    "const struct file_operations test_proc_ops = {\n"
                    "\t.iterate_shared\t= test_unguarded_proc,\n"
                    "};\n"
                    "int test_unguarded_proc(struct file *file, "
                    "struct dir_context *ctx)\n{\n\treturn 0;\n}\n"
                )
            },
            "test_unguarded_proc",
        )

    def test_adding_unguarded_proc_ns_operation_fails(self):
        extra = {
            "features/ns/vendor/port/synthetic.c": (
                "const struct proc_ns_operations test_ops = {\n"
                "\t.get = test_unguarded_ns_get,\n"
                "};\n"
                "struct ns_common *test_unguarded_ns_get("
                "struct task_struct *task)\n{\n\treturn NULL;\n}\n"
            )
        }
        files = dict(self.files)
        files.update(extra)
        result = audit_hooks(self.hooks_src, files, EXEMPT)
        self.assertTrue(
            any(
                f["target"] == "test_unguarded_ns_get"
                and f["reason"] == "unguarded replacement body"
                for f in result["findings"]
            ),
            f"adding unguarded ns op must fail: {result['findings']}",
        )

    def test_comment_only_legacy_guard_does_not_pass(self):
        modified = self.hooks_src.replace(
            "static struct ds_hook hooks[] = {",
            "static struct ds_hook hooks[] = {\n"
            "\tHOOK(\"test_comment_guard\", test_comment_guard),",
            1,
        )
        self.assertNotEqual(modified, self.hooks_src)
        self._assert_unguarded_fails(
            modified,
            {
                "features/ns/vendor/port/synthetic.c": (
                    "int test_comment_guard(void)\n{\n"
                    "\t/* ds_ns_enter(); ds_ns_leave(); */\n"
                    "\t// ds_ns_hold(); ds_ns_unhold();\n"
                    "\treturn 0;\n}\n"
                )
            },
            "test_comment_guard",
        )

    def test_null_contract_allocators_return_null_when_refused(self):
        aliases = _build_alias_map(self.files)
        for target in (
            "ds_userns_alloc_super",
            "ds_userns_alloc_mnt_idmap",
        ):
            defn = _find_definition(self.files, aliases, target)
            self.assertIsNotNone(defn, f"missing definition for {target}")
            self.assertIn("DS_GUARD_RETURN(NULL);", defn[1], target)

    def test_exemption_requires_rationale(self):
        modified = self.hooks_src.replace(
            "static struct ds_hook hooks[] = {",
            "static struct ds_hook hooks[] = {\n"
            "\tHOOK(\"test_exempt_hook\", test_exempt_hook),",
            1,
        )
        extra = {
            "features/ns/vendor/port/synthetic.c": (
                "int test_exempt_hook(void)\n{\n\treturn 0;\n}\n"
            )
        }
        files = dict(self.files)
        files.update(extra)
        bad = audit_hooks(modified, files, {"test_exempt_hook": "  "})
        self.assertTrue(
            any(
                f["target"] == "test_exempt_hook"
                and f["reason"] == "unguarded replacement body"
                for f in bad["findings"]
            )
        )
        ok = audit_hooks(
            modified, files, {"test_exempt_hook": "documented test rationale"}
        )
        self.assertFalse(
            any(f["target"] == "test_exempt_hook" for f in ok["findings"])
        )
        self.assertEqual(
            ok["exempt"], {"test_exempt_hook": "documented test rationale"}
        )

    def test_tracked_exemptions_have_rationales_and_installed_targets(self):
        self.assertEqual(validate_exemptions(EXEMPT, self.targets), [])

    def test_passthrough_hooks_cover_init_ns_socket_family(self):
        entries = parse_hook_entries(self.hooks_src, self.files)
        hooks_region = _initializer_region(
            self.hooks_src, r"static\s+struct\s+ds_hook\s+hooks\[\]\s*=\s*\{"
        )
        found = dict(re.findall(
            r"HOOK_PASSTHROUGH\(\s*\"([^\"]+)\"\s*,\s*([A-Za-z0-9_]+)\s*\)",
            hooks_region,
        ))
        self.assertEqual(found, {
            "netlink_recvmsg": "ds_userns_netlink_recvmsg",
            "__scm_send": "ds_userns_scm_send",
            "unix_dgram_recvmsg": "ds_userns_unix_dgram_recvmsg_entry",
            "unix_seqpacket_recvmsg": "ds_userns_unix_seqpacket_recvmsg",
            "__unix_dgram_recvmsg": "ds_userns_unix_dgram_recvmsg",
            "unix_stream_read_generic": "ds_userns_unix_stream_read_generic",
        })
        for name, target in found.items():
            self.assertTrue(
                any(e["name"] == name and e["target"] == target
                    for e in entries),
                f"pass-through entry {name} missing from audit inventory",
            )

    def test_passthrough_dispatch_is_persistent_and_checks_init_ns(self):
        for token in (
            "HOOK_PASSTHROUGH",
            "DS_PASS_HOOK_SLOT",
            "execmem_alloc",
            "set_memory_x",
            "offsetof(struct task_struct, cred)",
            "offsetof(struct cred, user_ns)",
            "&init_user_ns",
            "0xd5384109",  # mrs x9, sp_el0 (current)
            "0x580000ea",  # ldr x10, init_user_ns literal
            "0xeb0a013f",  # cmp x9, x10
            "0x54000061",  # b.ne to the module body
            "0x580000d0",  # ldr x16, origin/body literal
            "0xd61f0200",  # br x16
            "caches_clean_inval_pou",
            "static __nocfi noinline void ds_pass_flush_icache(unsigned long start, unsigned long end)",
            "ds_pass_flush_icache(stub",
            "static __nocfi noinline int ds_pass_set_memory_x(unsigned long addr, int numpages)",
            "hook->stub = stub",
        ):
            self.assertIn(token, self.hooks_src)
        # The dispatcher and relocated native prologue must outlive the module:
        # freeing them would reopen the unload race the stub removes.
        self.assertNotIn("execmem_free", self.hooks_src)
        self.assertNotIn("module_free", self.hooks_src)
        # The init-ns path tail-jumps to the persistent origin block; the
        # non-init path jumps to the guarded module replacement body.
        stub = self.hooks_src[self.hooks_src.index("words[10] = lower_32_bits"):
                              self.hooks_src.index("memcpy((void *)stub")]
        self.assertIn("&init_user_ns", stub)
        self.assertIn("lower_32_bits(origin)", stub)
        self.assertIn("lower_32_bits(hook->replacement)", stub)

    def test_passthrough_hook_body_guard_remains_fail_closed(self):
        for target in (
            "ds_userns_netlink_recvmsg",
            "ds_userns_scm_send",
            "ds_userns_unix_dgram_recvmsg_entry",
            "ds_userns_unix_seqpacket_recvmsg",
            "ds_userns_unix_dgram_recvmsg",
            "ds_userns_unix_stream_read_generic",
        ):
            kind = self.audit["guarded"].get(target)
            self.assertIsNotNone(kind, f"{target} lost its shared guard")
            self.assertIn("DS_GUARD_RETURN", kind,
                          f"{target} must fail closed for non-init user ns")


if __name__ == "__main__":
    unittest.main()

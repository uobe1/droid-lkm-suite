#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check a built dnsk_ns.ko never reference-counts init_user_ns directly.

The device kernel runs with CONFIG_USER_NS=n, so its boot namespace
``init_user_ns`` is never reference-counted: ``kernel/user.c`` initialises
``.ns.count`` to ``REFCOUNT_INIT(3)`` and the namespace's ``.work`` is never
INIT_WORK'd.  Code compiled against the stock header therefore does
``ns->ns.count`` refcounting even when ``ns == &init_user_ns``, which after a
few drops enqueues the same ``work`` twice (``__queue_work`` WARN) and drives
the count to underflow and saturation.

The compat header fixes this by making ``get_user_ns``/``put_user_ns`` skip the
initial namespace.  That only takes effect if the header is actually included
(see tests/host/test_ns_compat_wiring.py); this script verifies the built
object matches the source, so a missing shim cannot pass as fixed.

The module is expected to contain, inside the cred paths, a relocation to
``init_user_ns`` itself (the pointer comparison); and no code relocation to
``init_user_ns+0xec`` (``ns.count`` sits at that offset, i.e. direct counting
of the immortal boot namespace).

Exit status: 0 = all checks pass, 1 = violation, 2 = cannot inspect the module
(no objdump, bad path, objdump failure).
"""

from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

OBJDUMP_CANDIDATES = (
    "llvm-objdump-21",
    "llvm-objdump",
    "aarch64-linux-gnu-objdump",
)

LABEL_RE = re.compile(r"^([0-9a-fA-F]+) <([^>]+)>:$")
RELOC_RE = re.compile(r"^\s*[0-9a-fA-F]+:\s+(R_[A-Z0-9_]+)\s+(\S+)\s*$")
SYMBOL_RE = re.compile(r"^(.*?)\+0x([0-9a-fA-F]+)$")

PUT_CRED_RCU = "ds_userns_put_cred_rcu"
PREPARE_CREDS = "ds_userns_prepare_creds_from"
INIT_USER_NS = "init_user_ns"
INIT_COUNT_OFFSET = 0xEC


def find_objdump():
    for name in OBJDUMP_CANDIDATES:
        path = shutil.which(name)
        if path:
            return path
    return None


def split_symbol(symbol):
    """Split ``name+0xNN`` into (name, offset)."""
    match = SYMBOL_RE.match(symbol)
    if match:
        return match.group(1), int(match.group(2), 16)
    return symbol, 0


def parse_functions(disassembly):
    """Map each function label to the relocations emitted under it."""
    functions = {}
    current = None
    for line in disassembly.splitlines():
        label = LABEL_RE.match(line)
        if label:
            current = label.group(2)
            functions.setdefault(current, [])
            continue
        reloc = RELOC_RE.match(line)
        if reloc and current is not None:
            functions[current].append((reloc.group(1), reloc.group(2)))
    return functions


def family(functions, base):
    """Names of ``base`` and its compiler-generated ``.cold``/``.part.*`` kin."""
    return sorted(
        name for name in functions
        if name == base or name.startswith(base + ".")
    )


def init_user_ns_refs(functions, base):
    """Relocations in the function family that take the address of init_user_ns."""
    names = family(functions, base)
    hits = []
    for name in names:
        for reloc_type, symbol in functions[name]:
            target, _offset = split_symbol(symbol)
            if target == INIT_USER_NS:
                hits.append((name, reloc_type, symbol))
    return names, hits


def init_user_ns_count_refs(functions):
    """Every code relocation to ``init_user_ns+0xec`` (its ns.count)."""
    hits = []
    for name, relocs in functions.items():
        for reloc_type, symbol in relocs:
            target, offset = split_symbol(symbol)
            if target == INIT_USER_NS and offset == INIT_COUNT_OFFSET:
                hits.append((name, reloc_type, symbol))
    return hits


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Reject a dnsk_ns.ko that reference-counts init_user_ns.")
    parser.add_argument("module", type=Path, help="built dnsk_ns.ko to inspect")
    args = parser.parse_args(argv)

    objdump = find_objdump()
    if objdump is None:
        tried = ", ".join(OBJDUMP_CANDIDATES)
        print(f"error: no objdump found (tried: {tried})", file=sys.stderr)
        return 2
    if not args.module.is_file():
        print(f"error: not a file: {args.module}", file=sys.stderr)
        return 2

    result = subprocess.run(
        [objdump, "-dr", str(args.module)],
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        print(
            f"error: {objdump} -dr failed: {result.stderr.strip()}",
            file=sys.stderr,
        )
        return 2

    functions = parse_functions(result.stdout)
    if not functions:
        print(
            "FAIL: no function labels parsed from the disassembly",
            file=sys.stderr,
        )
        return 1

    failures = 0
    print(f"objdump: {objdump}")
    print(f"module:  {args.module}")

    for base in (PUT_CRED_RCU, PREPARE_CREDS):
        names, hits = init_user_ns_refs(functions, base)
        if not names:
            print(f"FAIL {base}: function not found in disassembly")
            failures += 1
        elif not hits:
            print(
                f"FAIL {base}: no init_user_ns relocation in "
                f"{', '.join(names)}"
            )
            failures += 1
        else:
            print(f"OK   {base}: init_user_ns comparison present")
            for name, reloc_type, symbol in hits:
                print(f"       {name}: {reloc_type} {symbol}")

    direct = init_user_ns_count_refs(functions)
    if direct:
        print(
            "FAIL init_user_ns+0xec: direct reference to the initial "
            f"refcount ({len(direct)} site(s))"
        )
        for name, reloc_type, symbol in direct:
            print(f"       {name}: {reloc_type} {symbol}")
        failures += 1
    else:
        print("OK   init_user_ns+0xec: no direct reference to the initial refcount")

    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

# SPDX-License-Identifier: GPL-3.0-only
"""Pin the include wiring that makes the compat ``user_namespace.h`` take effect.

kbuild compiles each object with ``$(LINUXINCLUDE) ... $(_c_flags)`` (kernel
``scripts/Makefile.lib``).  ``ccflags-y`` lands inside ``$(_c_flags)``, i.e.
*after* ``$(LINUXINCLUDE)``, so ``ccflags-y += -I.../compat`` cannot shadow the
kernel header: ``<linux/user_namespace.h>`` is already resolved from the kernel
tree.  The shim must be prepended to ``LINUXINCLUDE`` itself, using the same
``LINUXINCLUDE := ... $(LINUXINCLUDE)`` pattern the netfilter and ipset
features use.

The second half guards the shim's semantic contract: under
``-DCONFIG_USER_NS=1`` it must let ``get_user_ns``/``put_user_ns`` skip the
initial namespace, because the stock boot namespace is never reference-counted.
Wiring the shim correctly while silently dropping that guard re-introduces the
``refcount_t``/``__queue_work`` failure this file exists to prevent.
"""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
NS_KBUILD = ROOT / "features" / "ns" / "Kbuild"
COMPAT_INC = "$(src)/vendor/userns/compat"
COMPAT_HEADER = (
    ROOT / "features" / "ns" / "vendor" / "userns" / "compat"
    / "linux" / "user_namespace.h"
)

LINUXINCLUDE_COMPAT = re.compile(
    r"^\s*LINUXINCLUDE\s*:=\s*-I" + re.escape(COMPAT_INC)
    + r"\s+\$\(LINUXINCLUDE\)\s*$"
)
LINUXINCLUDE_ASSIGN = re.compile(r"^\s*LINUXINCLUDE\s*(?::=|\+=)(.*)$")
CCFLAGS_COMPAT_I = re.compile(r"^\s*ccflags-y\b.*-I" + re.escape(COMPAT_INC))
COMPAT_DIR = re.compile(r"(?:^|/|\s)compat(?:$|/|\s)")

GET_USER_NS = (
    "static inline struct user_namespace *get_user_ns(struct user_namespace *ns)"
)
PUT_USER_NS = "static inline void put_user_ns(struct user_namespace *ns)"


def function_bodies(text, signature):
    """Return every brace-balanced body that follows ``signature``."""
    bodies = []
    start = 0
    while True:
        found = text.find(signature, start)
        if found == -1:
            return bodies
        brace = text.find("{", found + len(signature))
        if brace == -1:
            return bodies
        depth = 0
        for index in range(brace, len(text)):
            char = text[index]
            if char == "{":
                depth += 1
            elif char == "}":
                depth -= 1
                if depth == 0:
                    bodies.append(text[brace + 1:index])
                    start = index + 1
                    break
        else:
            return bodies


class KbuildCompatibilityWiringTest(unittest.TestCase):
    def setUp(self):
        self.lines = NS_KBUILD.read_text(encoding="utf-8").splitlines()

    def test_compat_include_is_prepended_to_linuxinclude(self):
        matches = [line for line in self.lines if LINUXINCLUDE_COMPAT.match(line)]
        self.assertEqual(len(matches), 1, matches)
        mentions = [line for line in self.lines if COMPAT_INC in line]
        self.assertEqual(len(mentions), 1, mentions)
        self.assertEqual(mentions, matches)

    def test_there_is_exactly_one_linuxinclude_assignment(self):
        # A later ``LINUXINCLUDE := ...`` without ``$(LINUXINCLUDE)`` would
        # silently drop the compat directory while the check above still sees
        # the correctly-formed line.
        assignments = [line for line in self.lines
                       if LINUXINCLUDE_ASSIGN.match(line)]
        self.assertEqual(len(assignments), 1, assignments)

    def test_no_ccflags_line_injects_the_compat_include(self):
        offenders = [line for line in self.lines if CCFLAGS_COMPAT_I.match(line)]
        self.assertEqual(offenders, [])

    def test_compat_line_is_inside_the_userns_conditional(self):
        begin = end = None
        for index, line in enumerate(self.lines):
            stripped = line.strip()
            if stripped == "ifeq ($(DNSK_USERNS),1)":
                begin = index
            elif begin is not None and stripped == "endif":
                end = index
                break
        self.assertIsNotNone(begin, "DNSK_USERNS conditional not found")
        self.assertIsNotNone(end, "DNSK_USERNS conditional is not closed")
        hits = [
            index for index, line in enumerate(self.lines)
            if LINUXINCLUDE_COMPAT.match(line)
        ]
        self.assertEqual(len(hits), 1, hits)
        self.assertTrue(begin < hits[0] < end, (begin, hits, end))


INCLUDE_FLAGS = ("-I", "-isystem")


def include_args(line):
    """Yield every directory the line adds to the include search path."""
    tokens = line.split()
    for index, token in enumerate(tokens):
        for flag in INCLUDE_FLAGS:
            if token == flag and index + 1 < len(tokens):
                yield tokens[index + 1]
            elif token.startswith(flag) and token != flag:
                yield token[len(flag):]


def kbuild_files():
    """Every Kbuild in the tree except generated build and git directories."""
    for kbuild in sorted(ROOT.rglob("Kbuild")):
        relative_parts = kbuild.relative_to(ROOT).parts
        if any(part in (".git", "build") for part in relative_parts):
            continue
        yield kbuild


class LinuxIncludeAssignmentsKeepSearchPathTest(unittest.TestCase):
    def test_every_linuxinclude_assignment_keeps_existing_search_path(self):
        # ``LINUXINCLUDE := -Ifoo`` (or ``+=``) without ``$(LINUXINCLUDE)``
        # throws away the kernel tree's include path.  In this module that
        # would also discard the compat directory prepended by the ns Kbuild.
        offenders = []
        for kbuild in kbuild_files():
            for number, line in enumerate(
                    kbuild.read_text(encoding="utf-8").splitlines(), 1):
                match = LINUXINCLUDE_ASSIGN.match(line)
                if match and "$(LINUXINCLUDE)" not in match.group(1):
                    path = kbuild.relative_to(ROOT)
                    offenders.append(f"{path}:{number}: {line.strip()}")
        self.assertEqual(offenders, [])


class NoFeatureInjectsACompatIncludeViaCcflagsTest(unittest.TestCase):
    def test_no_feature_passes_a_compat_include_dir_through_ccflags(self):
        offenders = []
        for kbuild in sorted((ROOT / "features").rglob("Kbuild")):
            for number, line in enumerate(
                    kbuild.read_text(encoding="utf-8").splitlines(), 1):
                if not line.lstrip().startswith("ccflags-y"):
                    continue
                for directory in include_args(line):
                    # Match a path segment named exactly ``compat``, so
                    # ``compath`` and ``compat_include`` do not false-positive.
                    if COMPAT_DIR.search(directory):
                        path = kbuild.relative_to(ROOT)
                        offenders.append(f"{path}:{number}: {line.strip()}")
        self.assertEqual(offenders, [])


class CompatHeaderSemanticsTest(unittest.TestCase):
    def setUp(self):
        self.text = COMPAT_HEADER.read_text(encoding="utf-8")

    def assert_guarded(self, signature, refcount_marker):
        bodies = [
            body for body in function_bodies(self.text, signature)
            if refcount_marker in body
        ]
        self.assertTrue(
            bodies, f"no reference-counting {signature} definition found")
        for body in bodies:
            self.assertIn("ns != &init_user_ns", body, body)

    def test_get_user_ns_skips_the_initial_namespace(self):
        self.assert_guarded(GET_USER_NS, "refcount_inc(")

    def test_put_user_ns_skips_the_initial_namespace(self):
        self.assert_guarded(PUT_USER_NS, "refcount_dec_and_test(")


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""Validate the syscall ABI and emit NASM definitions from the C headers."""

import argparse
import re
from pathlib import Path


def require(condition, message):
    if not condition:
        raise SystemExit(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    root = args.root

    header = (root / "usr/include/usyscall_nr.h").read_text()
    number_pairs = re.findall(r"^#define\s+(OS_SYS_[A-Z0-9_]+)\s+(\d+)(?:\s|$)",
                              header, re.M)
    numbers = {name: int(value) for name, value in number_pairs}
    require(len(numbers) == len(number_pairs), "duplicate syscall name")
    require(numbers.get("OS_SYS_LIMIT") == 136, "syscall table limit changed")
    calls = {name: value for name, value in numbers.items()
             if name != "OS_SYS_LIMIT"}
    require(sorted(calls.values()) == list(range(len(calls))),
            "syscall IDs must remain unique and contiguous from zero")
    require(calls["OS_SYS_FORK"] == 24 and
            calls["OS_SYS_SIGRETURN"] == 63 and
            calls["OS_SYS_EXECV"] == 25,
            "special syscall IDs changed")

    source = (root / "src/syscall.c").read_text()
    table = source.split("void *syscall_table[", 1)[1].split("};", 1)[0]
    table_pairs = re.findall(r"^\s*\[(OS_SYS_[A-Z0-9_]+)\]\s*=\s*(\w+),",
                             table, re.M)
    require(len(table_pairs) == len(calls) and
            {name for name, _ in table_pairs} == set(calls),
            "syscall table does not cover each public number exactly once")
    require(all((handler == "NULL") ==
                (name in {"OS_SYS_FORK", "OS_SYS_SIGRETURN"})
                for name, handler in table_pairs),
            "only fork and sigreturn may have empty table entries")

    user_asm = (root / "usr/pub/sysapi.asm").read_text()
    stubs = re.findall(r"\bmov (?:e|r)ax,\s*(OS_SYS_[A-Z0-9_]+)\s*\n"
                       r"\s*int 0x80", user_asm)
    # The signal action syscall has both a setting stub (with trampoline)
    # and a read-only query stub (zero restorer).
    require(len(stubs) == len(calls) and
            stubs.count("OS_SYS_SIGNAL_ACTION") == 2 and
            set(stubs) == set(calls) - {"OS_SYS_EXECV"},
            "user syscall stubs do not match the kernel table")

    kernel_asm = (root / "src/boot.asm").read_text()
    for token in ("OS_SYS_LIMIT", "OS_SYS_FORK", "OS_SYS_SIGRETURN",
                  "OS_ERR_UNCLASSIFIED"):
        require(token in kernel_asm, f"kernel dispatcher lacks {token}")

    error_header = (root / "usr/include/uerror.h").read_text()
    error_pairs = re.findall(r"^\s*(OS_ERR_[A-Z0-9_]+)\s*=\s*(-\d+),",
                             error_header, re.M)
    require(error_pairs and len(error_pairs) == len(set(name for name, _ in
                                                        error_pairs)) and
            len(error_pairs) == len(set(value for _, value in error_pairs)),
            "OS error names and values must be unique")

    lines = ["; Generated from usyscall_nr.h and uerror.h. Do not edit."]
    lines += [f"%define {name} {value}" for name, value in number_pairs]
    lines += [f"%define {name} {value}" for name, value in error_pairs]
    content = "\n".join(lines) + "\n"
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.output.exists() and args.output.read_text() == content:
        return
    temporary = args.output.with_suffix(args.output.suffix + ".tmp")
    temporary.write_text(content)
    temporary.replace(args.output)


if __name__ == "__main__":
    main()

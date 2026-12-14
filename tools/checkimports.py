#!/usr/bin/env python3
"""Check that every import a built module asks for can be resolved.

rvlink records an import by name and leaves the address to the kernel loader,
so a program that calls a kernel function the kernel does not export still
links.  It only fails when it is started, as "Unresolved import: ...".  This
walks build/apps, collects the names the kernel exports (the table in
kernel/rvapi.c) plus every export of the modules that ship with it, and fails
when a module imports anything else.

Run after "xmake" (or "xmake build apps"); ignored before the first build.
"""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RVAPI = ROOT / "kernel/rvapi.c"
APPS = ROOT / "build/apps"
RVLINK = ROOT / "tools/rvlink.py"


def kernel_exports() -> set[str]:
    names: set[str] = set()
    inside = False
    for line in RVAPI.read_text().splitlines():
        if re.search(r"RvApiSymbol\s+\w+\[\]\s*=", line):
            inside = True
            continue
        if not inside:
            continue
        match = re.match(r'\s*\{\s*"([^"]+)"', line)
        if match:
            names.add(match.group(1))
        elif line.strip() == "};":
            break
    return names


def inspect(path: Path) -> tuple[set[str], set[str]]:
    out = subprocess.run([sys.executable, str(RVLINK), "inspect", str(path)],
                         capture_output=True, text=True, check=True).stdout
    exports = set(re.findall(r"^\s*export '([^']+)'", out, re.MULTILINE))
    imports = set(re.findall(r"^\s*import '([^']+)'", out, re.MULTILINE))
    return exports, imports


def main() -> int:
    if not APPS.is_dir():
        print("check-imports: no build/apps yet, nothing to check")
        return 0

    modules = sorted(APPS.glob("*.rvx")) + sorted(APPS.glob("*.lib"))
    for extra in APPS.glob("Testsuite/*"):
        modules.append(extra)
    modules = [m for m in modules if m.is_file()]
    if not modules:
        print("check-imports: no modules built, nothing to check")
        return 0

    known = kernel_exports()
    checked = []
    for path in modules:
        exports, imports = inspect(path)
        known |= exports
        checked.append((path, imports))

    failures = 0
    for path, imports in checked:
        missing = sorted(imports - known)
        if not missing:
            continue
        failures += 1
        for name in missing:
            print(f"  FAIL {path.name} imports '{name}', which nothing exports")
            print(f"       add it to kernel/rvapi.c or to a shipped library")

    if failures:
        print(f"check-imports: {failures} module(s) with unresolved imports")
        return 1
    print(f"  ok   {len(checked)} modules resolve every import "
          f"({len(known)} exported symbols)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

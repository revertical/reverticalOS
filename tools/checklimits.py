#!/usr/bin/env python3
"""Check that both loaders and the kernel agree on the framebuffer limit.

The kernel sizes its composition buffers from BOOT_MAX_W x BOOT_MAX_H.  A
loader that accepts a larger mode hands the kernel a screen it has no memory
for, which is exactly how a VBox UEFI or OVMF machine (both default to
1920x1080) used to stop at boot: the UEFI loader accepted 1920x1200 and the
kernel only had buffers for 1600x1200.

Run by `xmake build check-iso`, so a change to one of the three limits cannot
land without the other two.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def read(rel: str) -> str:
    return (ROOT / rel).read_text()


def define(text: str, name: str) -> int:
    m = re.search(r"#define\s+" + name + r"\s+(\d+)", text)
    if not m:
        raise SystemExit("check-limits: %s is not defined" % name)
    return int(m.group(1))


def main() -> int:
    bootinfo = read("kernel/bootinfo.h")
    kernel_w = define(bootinfo, "BOOT_MAX_W")
    kernel_h = define(bootinfo, "BOOT_MAX_H")

    loader = read("boot/uefi/loader.c")
    loader_w = define(loader, "BOOT_MAX_W")
    loader_h = define(loader, "BOOT_MAX_H")

    # The BIOS probe has no header to share, so read the numbers out of the
    # two compares that reject a mode which is too wide or too tall.
    stage2 = read("boot/stage2.asm")
    m = re.search(
        r"cmp\s+eax,\s*(\d+)\s*\n\s*ja\s+\.next_mode\s*\n"
        r"\s*cmp\s+ebx,\s*(\d+)\s*\n\s*ja\s+\.next_mode",
        stage2)
    if not m:
        print("  FAIL stage2.asm: cannot find the VBE mode size limit")
        return 1
    bios_w, bios_h = int(m.group(1)), int(m.group(2))

    gfx = read("kernel/gfx.c")
    uses = "#define MAX_W BOOT_MAX_W" in gfx and \
        "#define MAX_H BOOT_MAX_H" in gfx

    failures = 0

    def check(cond: bool, text: str) -> None:
        nonlocal failures
        if cond:
            print("  ok   " + text)
        else:
            failures += 1
            print("  FAIL " + text)

    check(kernel_w >= 640 and kernel_h >= 480,
          "kernel limit %dx%d is a usable screen" % (kernel_w, kernel_h))
    check(uses, "gfx.c sizes its buffers from BOOT_MAX_W/H")
    check((loader_w, loader_h) == (kernel_w, kernel_h),
          "UEFI loader limit %dx%d matches the kernel (%dx%d)"
          % (loader_w, loader_h, kernel_w, kernel_h))
    check((bios_w, bios_h) == (kernel_w, kernel_h),
          "BIOS VBE limit %dx%d matches the kernel (%dx%d)"
          % (bios_w, bios_h, kernel_w, kernel_h))

    if failures:
        print("check-limits: %d problem(s)" % failures)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

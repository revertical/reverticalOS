#!/usr/bin/env python3
"""Build the small RVFS volume the live environment carries in the kernel.

Booting the ISO or the USB stick gives no disk to mount: the El Torito path
has no partition table to scan, and the kernel cannot read a USB stick (there
is no mass-storage driver, only HID).  Without a volume the Files app is empty,
so /Testsuite/panic.rvx and the sideload demo package cannot be reached
from a live session.

The answer is the one a live CD normally uses: an initramfs.  This script
builds a real RVFS image here on the build machine, the build embeds it in the
kernel, and kmain.c registers it as a RAM block device when no on-disk
RVFS partition was found.  Nothing is simulated: the same filesystem code
reads it, and writes go to RAM until the next reboot.
"""
import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mkimage  # noqa: E402
import rvfs  # noqa: E402

# 640 sectors = 320 KiB.  The payload is a few tens of KiB (gfx.lib is the
# biggest at ~55 KiB); the rest is block and inode bookkeeping plus room to
# write files in a live session.
DEFAULT_SECTORS = 640


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--apps-dir", default="build/apps")
    ap.add_argument("--sectors", type=int, default=DEFAULT_SECTORS)
    ap.add_argument("--label", default="ReverticalOS Live")
    ap.add_argument("--output", default="build/live.rvfs")
    args = ap.parse_args()

    files = mkimage.sample_files(args.apps_dir)
    files["/System/Live.txt"] = (
        "This volume lives in the kernel image, not on a disk.\n"
        "\n"
        "The machine booted from the live medium, so there is no RVFS\n"
        "partition to mount. The kernel registers this image as a RAM\n"
        "block device and mounts it with the same driver the installer\n"
        "writes with. Changes last until the next restart.\n"
        "\n"
        "Open /Testsuite and double-click panic.rvx to exercise the\n"
        "panic screen, or run Installer to put the system on a disk.\n"
    ).encode()

    try:
        blob = rvfs.create_volume(args.sectors, args.label, files)
    except (ValueError, RuntimeError) as exc:
        print(f"live volume: {exc}", file=sys.stderr)
        return 1

    out = Path(args.output)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(blob)

    payload = sum(len(v) for v in files.values())
    print(f"live: {len(blob)} bytes, {len(files)} files, "
          f"{payload} bytes of content at {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

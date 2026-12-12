#!/usr/bin/env python3
"""VirtualBox harness for running ReverticalOS during development.

Usage:
    tools/vm.py run                # live system on the single 64 MiB disk
    tools/vm.py run --keep         # keep whatever is on that disk
    tools/vm.py run-iso            # live CD, same disk as the install target
    tools/vm.py boot-installed     # boot the disk the installer wrote
    tools/vm.py reset-disk         # blank the disk
    tools/vm.py repair             # rebuild the VM and its disk from the image
    tools/vm.py stop

There is exactly one hard drive: ~/.local/share/revertical/revertical.vdi on
IDE port 0.  `run` fills it from build/revertical.img, `run-iso` attaches it
behind the live CD so the installer can write it, and `boot-installed` boots
it alone.  No second disk and no second storage controller are ever created;
`repair` removes both if an older harness left them behind.

The disk and the serial log live under ~/.local/share/revertical, so a reboot
that clears /tmp does not leave the VM pointing at a missing file.
"""
import argparse
import shutil
import subprocess
import time
from pathlib import Path

VM_NAME = "ReverticalOS Dev"
STATE_DIR = Path.home() / ".local/share/revertical"
DISK = STATE_DIR / "revertical.vdi"
SERIAL_LOG = STATE_DIR / "revertical-serial.log"
DISK_UUID = "5a3c9d61-7f42-4c8e-9b57-000000000001"
DISK_MB = 64

# Older harnesses attached two disks, and even older ones kept the live disk
# in /tmp.  Their media are closed and deleted by repair().
OLD_DISKS = (STATE_DIR / "revertical-test.vdi",
             STATE_DIR / "revertical-target.vdi",
             Path("/tmp/opencode/revertical-test.vdi"))


def run(cmd, check=True, quiet=True):
    p = subprocess.run(cmd, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if check and p.returncode != 0:
        print("command failed:", " ".join(cmd))
        print(p.stdout)
        raise SystemExit(1)
    if not quiet:
        print(p.stdout.strip())
    return p


def vbm(*args, check=True, quiet=True):
    return run(["VBoxManage", *args], check=check, quiet=quiet)


def vm_exists():
    p = vbm("list", "vms", check=False)
    return f'"{VM_NAME}"' in p.stdout


def is_running():
    p = vbm("list", "runningvms", check=False)
    return f'"{VM_NAME}"' in p.stdout


def vm_readable():
    return vbm("showvminfo", VM_NAME, check=False).returncode == 0


def vm_info():
    """Per-VM settings from `showvminfo --machinereadable`, as a dict."""
    p = vbm("showvminfo", VM_NAME, "--machinereadable", check=False)
    info = {}
    for line in p.stdout.splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            info[key] = value.strip('"')
    return info


def storage_controllers():
    info = vm_info()
    names = []
    for key, value in info.items():
        if key.startswith("storagecontrollername"):
            names.append(value)
    return names


def firmware():
    """Return the VM's firmware mode in lower case ('bios', 'efi', 'efi32', ...)."""
    return (vm_info().get("firmware") or "").lower() or None


def ensure_64bit_cpu():
    """The kernel is x86-64, so the VM's modeled CPU needs PAE and long mode.

    A VM created with a 32-bit guest type (for example `--ostype Other`)
    models a 32-bit CPU with PAE and long mode masked. The x86-64 EFI
    firmware then triple-faults on its very first `mov cr4` (enabling PAE),
    before it can print anything: VirtualBox shows a Guru Meditation and no
    `RVEFI:` lines appear, which looks like a broken ISO but is the CPU model.
    """
    info = vm_info()
    if info.get("pae") == "on" and info.get("longmode") == "on":
        return
    print("guest CPU is 32-bit (PAE/long mode off); enabling a 64-bit CPU model")
    if "64-bit" not in info.get("ostype", ""):
        vbm("modifyvm", VM_NAME, "--ostype", "Other_64", check=False)
    vbm("modifyvm", VM_NAME, "--x86-pae", "on", "--x86-long-mode", "on",
        check=False)


def ensure_x64_efi():
    """The UEFI loader is x86-64; IA32 firmware only looks for BOOTIA32.EFI."""
    mode = firmware()
    if mode in ("efi", "efi32"):
        print("firmware is 32-bit IA32 EFI; switching to 64-bit EFI (efi64)")
        vbm("modifyvm", VM_NAME, "--firmware", "efi64", check=False)


def stop_vm():
    if is_running():
        vbm("controlvm", VM_NAME, "poweroff", check=False)
        time.sleep(1.0)


def create_vm():
    print(f"creating VM '{VM_NAME}'")
    # A 64-bit guest type matters: `Other` is the 32-bit profile and masks
    # PAE/long mode, which the x86-64 EFI firmware and kernel require.
    vbm("createvm", "--name", VM_NAME, "--ostype", "Other_64", "--register")
    vbm("modifyvm", VM_NAME,
        "--memory", "256", "--vram", "64",
        "--nic1", "none", "--audio-driver", "none",
        "--boot1", "disk", "--boot2", "none", "--boot3", "none", "--boot4", "none",
        "--graphicscontroller", "vboxvga",
        "--x86-pae", "on", "--x86-long-mode", "on",
        "--rtcuseutc", "on")


def ensure_ide_controller():
    if "IDE" not in storage_controllers():
        vbm("storagectl", VM_NAME, "--name", "IDE", "--add", "ide",
            "--controller", "PIIX4")


def remove_extra_controllers():
    """Drop SATA/AHCI/NVMe controllers: one disk needs one IDE controller."""
    for name in storage_controllers():
        if name == "IDE":
            continue
        p = vbm("storagectl", VM_NAME, "--name", name, "--remove", check=False)
        if p.returncode == 0:
            continue
        # A controller with media attached refuses to go; empty it first.
        for port in (0, 1):
            for device in (0, 1):
                for kind in ("hdd", "dvddrive"):
                    vbm("storageattach", VM_NAME, "--storagectl", name,
                        "--port", str(port), "--device", str(device),
                        "--type", kind, "--medium", "none", check=False)
        vbm("storagectl", VM_NAME, "--name", name, "--remove", check=False)


def ensure_vm():
    stop_vm()
    STATE_DIR.mkdir(parents=True, exist_ok=True)
    if vm_exists() and not vm_readable():
        # A truncated config or a lost media registry can leave the VM
        # unstartable. It is only a test VM, so recreate it.
        print(f"VM '{VM_NAME}' is unreadable; recreating it")
        vbm("unregistervm", VM_NAME, "--delete", check=False)
    if not vm_exists():
        create_vm()
    ensure_64bit_cpu()
    # Settings that must stay current (the serial log moved out of /tmp).
    vbm("modifyvm", VM_NAME, "--uart1", "0x3F8", "4",
        "--uartmode1", "file", str(SERIAL_LOG), check=False)
    remove_extra_controllers()
    ensure_ide_controller()
    vbm("storagectl", VM_NAME, "--name", "Floppy", "--add", "floppy",
        "--remove", check=False)


def set_boot_order(dvd_first):
    """Boot DVD before disk (live CD) or disk before DVD (installed system)."""
    order = ("dvd", "disk") if dvd_first else ("disk", "dvd")
    vbm("modifyvm", VM_NAME,
        "--boot1", order[0], "--boot2", order[1],
        "--boot3", "none", "--boot4", "none", check=False)


def detach_media():
    """Empty every IDE slot and forget stale disk media registry entries."""
    for port in (0, 1):
        for device in (0, 1):
            for kind in ("hdd", "dvddrive"):
                vbm("storageattach", VM_NAME, "--storagectl", "IDE",
                    "--port", str(port), "--device", str(device),
                    "--type", kind, "--medium", "none", check=False)
    stale = (str(DISK), str(DISK_UUID)) + tuple(str(d) for d in OLD_DISKS)
    for target in stale:
        vbm("closemedium", "disk", target, check=False)


def forget_disk(path):
    """Close and delete a VDI, file included, ignoring a missing one."""
    vbm("closemedium", "disk", str(path), "--delete", check=False)
    if Path(path).exists():
        Path(path).unlink()


def disk_usable(path=DISK):
    return path.exists() and path.stat().st_size >= 1024 * 1024


def create_disk(image):
    """Fill the single disk with build/revertical.img, padded to DISK_MB."""
    image = Path(image)
    if not image.exists():
        raise SystemExit(f"image not found: {image} (run xmake first)")
    STATE_DIR.mkdir(parents=True, exist_ok=True)
    forget_disk(DISK)
    raw = STATE_DIR / "revertical-disk.raw"
    print(f"creating {DISK_MB} MiB disk {DISK} from {image}")
    try:
        with open(image, "rb") as src, open(raw, "wb") as out:
            shutil.copyfileobj(src, out)
            out.truncate(DISK_MB * 1024 * 1024)
        run(["VBoxManage", "convertfromraw", str(raw), str(DISK),
             "--format", "VDI"])
    finally:
        if raw.exists():
            raw.unlink()
    # Stable identity so the VM media registry keeps working across rebuilds.
    vbm("internalcommands", "sethduuid", str(DISK), DISK_UUID)


def create_blank_disk():
    STATE_DIR.mkdir(parents=True, exist_ok=True)
    forget_disk(DISK)
    print(f"creating blank {DISK_MB} MiB disk {DISK}")
    # createmedium registers the medium already, so leave its UUID alone:
    # changing it afterwards would leave an inaccessible registry entry.
    vbm("createmedium", "disk", "--filename", str(DISK),
        "--size", str(DISK_MB), "--format", "VDI")


def attach_disk(port=0, device=0):
    vbm("storageattach", VM_NAME, "--storagectl", "IDE",
        "--port", str(port), "--device", str(device), "--type", "hdd",
        "--medium", str(DISK))


def attach_dvd(iso):
    vbm("storageattach", VM_NAME, "--storagectl", "IDE",
        "--port", "1", "--device", "0", "--type", "dvddrive",
        "--medium", str(iso))


def reset_disk():
    ensure_vm()
    detach_media()
    create_blank_disk()
    attach_disk()
    set_boot_order(False)
    print(f"disk reset: {DISK} is blank")


def live(image, keep=False, vm_type="gui"):
    ensure_vm()
    detach_media()
    if keep and disk_usable():
        print(f"reusing disk {DISK}")
    else:
        create_disk(image)
    attach_disk()
    set_boot_order(False)
    print(f"boot: live disk {DISK} (IDE 0, the only drive)")
    start(vm_type)


def run_iso(iso, vm_type="gui", fresh_disk=False):
    iso = Path(iso)
    if not iso.exists():
        raise SystemExit(f"ISO not found: {iso} (run xmake build iso first)")
    ensure_vm()
    ensure_x64_efi()
    detach_media()
    if fresh_disk or not disk_usable():
        create_blank_disk()
    else:
        print(f"reusing disk {DISK} as the install target")

    attach_disk()
    attach_dvd(iso)
    set_boot_order(True)
    print(f"boot: live CD {iso}")
    print(f"disk: {DISK} on IDE 0 (installer target, the only drive)")
    start(vm_type)


def boot_installed(vm_type="gui"):
    ensure_vm()
    detach_media()
    if not disk_usable():
        raise SystemExit("no disk to boot; run the installer first "
                         "(run-iso, then use the Installer)")
    attach_disk()
    set_boot_order(False)
    print(f"boot: installed disk {DISK} (IDE 0, no CD)")
    start(vm_type)


def start(vm_type="headless"):
    STATE_DIR.mkdir(parents=True, exist_ok=True)
    if SERIAL_LOG.exists():
        SERIAL_LOG.unlink()
    p = vbm("startvm", VM_NAME, "--type", vm_type, quiet=False)
    if p.returncode != 0:
        print("VirtualBox could not start the VM.")
        print("Try: tools/vm.py repair")


def stop():
    stop_vm()


def screenshot(image, out, delay):
    ensure_vm()
    detach_media()
    create_disk(image)
    attach_disk()
    set_boot_order(False)
    start()
    print(f"waiting {delay:.1f}s ...")
    time.sleep(delay)
    out = Path(out)
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = STATE_DIR / "vbox-shot.png"
    vbm("controlvm", VM_NAME, "screenshotpng", str(tmp), quiet=False)
    shutil.copyfile(tmp, out)
    stop()
    print(f"screenshot: {out}")
    if SERIAL_LOG.exists():
        print("--- serial ---")
        print(SERIAL_LOG.read_text(errors="replace"))


def repair(image):
    """Rebuild the VM itself, then put the image on its single disk."""
    stop_vm()
    if vm_exists():
        print(f"removing VM '{VM_NAME}'")
        vbm("unregistervm", VM_NAME, "--delete", check=False)
    for old in OLD_DISKS:
        forget_disk(old)
    forget_disk(DISK)
    ensure_vm()
    create_disk(image)
    attach_disk()
    set_boot_order(False)
    print(f"VM '{VM_NAME}' repaired: one {DISK_MB} MiB disk on IDE 0, "
          f"built from {image}")


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)

    sp = sub.add_parser("screenshot")
    sp.add_argument("--image", default="build/revertical.img")
    sp.add_argument("--out", default="build/screenshot.png")
    sp.add_argument("--delay", type=float, default=6.0)

    rp = sub.add_parser("run")
    rp.add_argument("--image", default="build/revertical.img")
    rp.add_argument("--type", default="gui")
    rp.add_argument("--keep", action="store_true",
                    help="reuse the disk so installs and file writes persist")

    ip = sub.add_parser("run-iso",
                        help="boot the live CD with the single disk attached")
    ip.add_argument("--image", default="build/revertical.iso")
    ip.add_argument("--type", default="gui")
    ip.add_argument("--fresh-disk", "--fresh-target", dest="fresh_disk",
                    action="store_true",
                    help="blank the disk before starting")

    bp = sub.add_parser("boot-installed",
                        help="boot the disk written by the installer")
    bp.add_argument("--type", default="gui")

    pp = sub.add_parser("repair")
    pp.add_argument("--image", default="build/revertical.img")

    dp = sub.add_parser("reset-disk", aliases=["reset-target"])
    sub.add_parser("stop")

    args = ap.parse_args()

    if args.cmd == "screenshot":
        screenshot(args.image, args.out, args.delay)
    elif args.cmd == "run":
        live(args.image, keep=args.keep, vm_type=args.type)
    elif args.cmd == "run-iso":
        run_iso(args.image, args.type, fresh_disk=args.fresh_disk)
    elif args.cmd == "boot-installed":
        boot_installed(args.type)
    elif args.cmd == "repair":
        repair(args.image)
    elif args.cmd in ("reset-disk", "reset-target"):
        reset_disk()
    elif args.cmd == "stop":
        stop()


if __name__ == "__main__":
    main()

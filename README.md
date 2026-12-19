# ReverticalOS

A small, from-scratch operating system for x86-64: a custom BIOS two-stage
bootloader and a custom UEFI loader, an x86-64 long-mode kernel, software
compositor, window manager and a GUI modelled on `reverticalos_ui.jpeg`. No Linux,
no GRUB, no Limine, no libc.

It also has its own storage stack - ATA PIO, AHCI and NVMe drivers behind one
block layer, an MBR partition layer, the RVFS filesystem, and a GUI installer
that writes a BIOS boot chain plus a UEFI system partition back onto a disk -
plus a 64-bit module format (`.lib` / `.rvx`), a polled xHCI USB stack for
keyboards, mice and touchscreens, an e1000 network stack and a browser.

## Run it

`xmake` produces three bootable artifacts:

- `build/revertical.img` - a raw 32 MiB BIOS hard-disk image
- `build/revertical.iso` - a live CD with **both** a BIOS El Torito entry and a
  UEFI El Torito entry (own loaders, no GRUB)
- `build/bootx64.efi` - the UEFI loader, also embedded in the installer

There is one hard drive. `run` boots the live system from it; `run-iso` boots
the CD and treats the same disk as the installer target; `boot-installed` boots
the disk the installer wrote. The installed disk can be booted by BIOS or UEFI
because the installer writes both paths.

**Hard disk (VirtualBox, one 64 MiB disk)**

```sh
xmake
tools/vm.py run
```

`run` fills `~/.local/share/revertical/revertical.vdi` from
`build/revertical.img` and boots it on IDE 0.

**Live CD (VirtualBox, the same disk as the install target)**

```sh
xmake
tools/vm.py run-iso --fresh-disk
```

`run-iso` attaches the single disk on IDE 0 plus the ISO, and sets the boot
order to DVD first. See [Live CD test](#live-cd-test) below.

**Hard disk (VirtualBox, the configuration used for testing)**

```sh
mkdir -p ~/.local/share/revertical
VBoxManage convertfromraw build/revertical.img \
    ~/.local/share/revertical/manual.vdi --format VDI
VBoxManage createvm --name ReverticalOS --ostype Other_64 --register
VBoxManage modifyvm ReverticalOS --memory 256 --vram 64 \
    --graphicscontroller vboxvga --nic1 none --audio-driver none \
    --x86-pae on --x86-long-mode on \
    --boot1 disk --boot2 none --boot3 none --boot4 none --rtcuseutc on
VBoxManage storagectl ReverticalOS --name IDE --add ide --controller PIIX4
VBoxManage storageattach ReverticalOS --storagectl IDE --port 0 \
    --device 0 --type hdd --medium ~/.local/share/revertical/manual.vdi
VBoxManage startvm ReverticalOS
```

The storage path is independent of the controller type now: the block layer
picks ATA PIO, AHCI or NVMe automatically. VirtualBox's default AHCI/SATA
controller works, and so does NVMe. Attach an IDE/PIIX4 disk only if you want
to exercise the legacy PIO driver specifically.

`vboxvga` is the graphics controller that exposes the VBE modes the BIOS path
uses. The UEFI path uses GOP instead and works with `vboxsvga` or the standard
UEFI firmware.
There is also a dev harness that builds the VM for you:

```sh
tools/vm.py screenshot --image build/revertical.img --out build/shot.png --delay 9
tools/vm.py run --image build/revertical.img
tools/vm.py run --keep   # reuse the previous disk, so installs survive a reboot
tools/vm.py repair       # rebuild the VM disk from build/revertical.img
tools/vm.py stop
```

The harness keeps its disk and serial log in `~/.local/share/revertical/`, not
`/tmp`, so reboots and `/tmp` cleanups do not leave the VM pointing at a
missing file. `run` and `screenshot` re-attach a fresh disk automatically when
the old one is gone; `repair` forces that from the command line. Revert to the
pristine image at any time with `tools/vm.py repair`.

**ISO on real hardware:** write `build/revertical.iso` to a CD/DVD (or attach
it as a virtual optical drive). It boots on legacy/BIOS and on UEFI machines:
the disc carries both an El Torito BIOS boot image and a UEFI El Torito entry
for `/EFI/BOOT/BOOTX64.EFI`. Keep the installer target attached as a second
disk. GRUB is not involved anywhere.

**QEMU** (optional)

```sh
qemu-system-x86_64 -m 256 -drive format=raw,file=build/revertical.img
```

**UEFI (x86-64):** 64-bit UEFI firmware is required; 32-bit IA32 UEFI cannot
execute the x86-64 loader. The custom loader opens the ESP through Simple File
System, gets a GOP framebuffer, reads the ACPI RSDP, sets up identity page
tables and enters the kernel in long mode. Secure Boot must be off because the
loader is not signed.

**USB stick:** the ISO is hybrid - its system area carries an MBR with a
type-`0xEF` partition covering the FAT16 ESP - so a raw write is enough. Real
firmware does not use the El Torito entry on USB mass storage; it finds
`\EFI\BOOT\BOOTX64.EFI` on the ESP and adds a UEFI boot entry.

```sh
sudo dd if=build/revertical.iso of=/dev/sdX bs=4M conv=fsync status=progress
sync
```

Replace `/dev/sdX` with the **whole** stick, not a partition; this destroys its
contents. Press F12 (or the vendor's one-time boot menu) and choose the **UEFI**
entry for the stick. The same stick also boots on legacy BIOS: its MBR stub
chainloads the El Torito stage 1.

In VirtualBox, switch the firmware with:

```sh
VBoxManage modifyvm ReverticalOS --firmware efi64
VBoxManage startvm ReverticalOS
VBoxManage modifyvm ReverticalOS --firmware bios   # back to BIOS
```

Use **`efi64`, not `efi`**. VirtualBox treats `efi` as the 32-bit IA32 firmware
(`VBoxEFI-x86.fd`), which only looks for `\EFI\BOOT\BOOTIA32.EFI`; it cannot
load the x86-64 `BOOTX64.EFI` and BDS reports `Not Found` for the CD. The
x86-64 firmware is `VBoxEFI-amd64.fd`, selected with `--firmware efi64`. You
can confirm the active firmware in `VBox.log`: 32-bit boots log
`EFI: VBoxDbg> loadimage32 ...`, 64-bit boots log `loadimage64`.

**Guest CPU type:** the x86-64 firmware and kernel need PAE and long mode, so a
VM created with a 32-bit type (`--ostype Other`) must be upgraded once:

```sh
VBoxManage modifyvm ReverticalOS --ostype Other_64 --x86-pae on --x86-long-mode on
```

Without this, `efi64` dies at about one second with **Guru Meditation 1155
(`VINF_EM_TRIPLE_FAULT`)** before any `RVEFI:` output: the x86-64 firmware's
first `mov cr4` (enable PAE) raises `#GP`, and with no IDT loaded yet that
becomes `#DF` and a triple fault. `VBox.log` shows `EnablePAE = 0`, `PAE = 0`
and `LM - AMD64 Long Mode = 0`. The 32-bit IA32 firmware did not need PAE, so
the same VM booted to BDS before. This is a CPU-model setting, not an ISO or
loader problem.

The `tools/vm.py` harness drives the BIOS path; use the commands above to test
UEFI by hand. `tools/vm.py run-iso` upgrades an `efi`/`efi32` VM to `efi64` and
a 32-bit guest CPU model to `Other_64` + PAE + long mode automatically. The
loader logs `RVEFI:` milestones to COM1, so a headless UEFI boot can be followed
from the VM serial port (`--uart1 0x3F8 4 --uartmode1 file <log>` in
VBoxManage) without a graphical console.

**Real hardware:** for BIOS boot, `dd` the raw disk image
(`dd if=build/revertical.img of=/dev/sdX bs=4M conv=fsync`) and boot it in
legacy mode. For UEFI, write the hybrid ISO as described above. Either way the
kernel needs an x86-64 CPU; 32-bit-only machines are no longer supported.

The bootloader picks the best available VBE 32bpp linear framebuffer mode; 1280x1024
is preferred, and the UI scales with the display height.

## What works

- x86-64 long-mode kernel: identity page tables, own GDT/IDT, 64-bit syscall-free ABI
- Custom stage 1 + stage 2 BIOS bootloaders, kernel loaded from disk over INT 13h LBA
- Custom UEFI PE32+ loader: GOP framebuffer, Simple File System kernel load, ACPI RSDP
- El Torito live CD with BIOS **and** UEFI entries, no GRUB/Limine
- VBE (BIOS) and GOP (UEFI) framebuffers, direct linear framebuffer, no paging
- Procedural wallpaper, QOI asset loader (assets compiled into the kernel)
- Boot animation: aurora background, orbiting rings and particles, logo/wordmark
  fade-in, staged progress bar, then a cross-fade into the desktop
- Desktop shell: frosted pill with wordmark and quick actions, centred dock,
  live clock/date, battery + Wi-Fi + signal card with iridescent border
- Start menu on the pill wordmark: every app plus Lock, Shut down and Restart,
  with mouse and keyboard navigation
- Notification toasts in the top-right and a dynamic bell panel with read
  state, unread badge and Clear all
- User accounts in `/System/users` (`RVUS1`, PBKDF2-HMAC-SHA1 password hashes);
  the installer asks for them and the booted system shows a login screen
- Lock screen from the Start menu, unlocked with the current account password
- Shutdown and restart screens backed by ACPI (`RSDP` → `RSDT` → `FADT`/DSDT
  `_S5_`), with a safe-to-switch-off screen when the firmware refuses
- Window manager: drag, focus, minimise, close, open animation, hover states, tooltips
- PS/2 and USB mice with the same hardware cursor
- Four dock apps - Browser, Files, Settings and Revertical AI - plus the live
  Installer, Downloads and a Program Output console in the start menu; the AI
  window itself is `ai.rvx`, which the dock launches as a module. It is a
  working chatbot: it asks for a Groq API key and then sends the conversation
  to `openai/gpt-oss-20b` over HTTPS
- Input: polled PS/2 keyboard/mouse, Synaptics (including ALPS GlidePoint)
  and Elan touchpad detection, polled xHCI USB with HID boot and
  report-descriptor keyboards/mice, absolute USB touchscreens and precision
  touchpads; the controller is only rescanned while the desktop is idle, so
  pointer motion never waits on USB
- Panic subsystem: exception handlers 0-31, register dump, serial and VGA
  fallback, plus a `panic()` API and a full-screen panic page
- Storage: one block layer over ATA PIO (LBA28), AHCI (SATA) and NVMe; MBR
  partition table in stage 1
- RVFS: 4 KiB blocks, 64-byte inodes, 12 direct + 1 indirect block, bitmaps
- Files app browses the mounted RVFS volume and previews text files
- Sideloading `.rvpkg` packages: double-click one in Files or Downloads to
  verify it and extract its files into the volume, creating folders as needed
- Custom 64-bit module format: `.rvx` executables and `.lib` libraries with
  named imports/exports, RELA-based relocations, private stacks and a kernel API
- Every `.rvx` runs as a cooperative process of its own: it gets a process id
  and a name before its entry point runs, so it appears in the process table
  while it is alive and its image is released when it ends. Several programs
  run at once, each with its own window
- Kernel heap with boundary tags and per-process accounting; cooperative
  processes with stacks, sleep, kill and a `ps` table
- Module GUI: a retained display list, click/key events and up to four
  windows at once, one per program, used by **taskmanager.rvx**, which lists
  every process, selects a row with a click and stops the process selected
- Every window - first-party or module - moves by its title bar and resizes
  from the grip in its bottom-right corner; module windows tell their program
  the new size through `rv_gui_width()` / `rv_gui_height()`
- `c.lib` (strings, numbers, `qsort`, `printf`, `malloc`) and `cpp.lib`
  (`new`/`delete`, `std::string`, `std::cout`) so modules can be ordinary C
  or C++
- `gfx.lib`, the software compositor, built as a normal module library like
  the C and C++ ones and loaded from `/System/Libs` at boot; without it the
  kernel has nothing to draw with and stops at a panic
- `gui.lib`, the window and widget toolkit on top of it: window frames with
  close and minimise buttons, buttons, text fields, switches, checkboxes,
  progress bars and a colour picker, all drawn by the library; the kernel
  panics without it too
- Browser JavaScript: inline and dynamically added `<script>` with modern
  ES syntax, `fetch`, promises/async-await, cookies, live DOM/events, timers,
  a `WebSocket` client over `ws://`/`wss://`, and a native `grecaptcha`
  implementation that runs the real anchor/challenge/verify flow for
  CAPTCHA-gated sites
- Intel PRO/1000 (e1000) polling driver for real laptop parts (I218-LM,
  I219-V and ~170 other IDs), ARP, IPv4, ICMP, UDP, DHCP, DNS, TCP and an
  HTTP/1.1 client with GET/POST/PUT/HEAD and chunked decoding, plus a TLS 1.2
  client (X25519, AES-128-GCM, SHA-256) for `https://` - all written from
  scratch, no sockets and no libc
- Wi-Fi: PCI radio discovery reports the actual card found (or that there is
  none), plus a simulated station for scan, WPA2-PSK association, PBKDF2/HMAC
  key derivation and a four-way handshake
- Browser app with an address bar, history, an HTML + CSS layout engine,
  clickable links, inline PNG/JPEG/GIF/BMP/WebP/SVG images (WebP lossless and
  lossy key frames, SVG paths, shapes, transforms, strokes and arcs),
  downloaded web fonts and a Downloads app for everything the browser saves
- GUI installer in the live environment: create an account, pick a disk, erase,
  write MBR, stage 2, kernel, modules, a FAT16 ESP and a fresh RVFS volume,
  verify, then restart through the power screen
- Installed systems boot on BIOS **and** UEFI; the ESP carries
  `/EFI/BOOT/BOOTX64.EFI` and `/KERNEL.BIN`

- Displays: framebuffer modes up to 1920x1200 (1080p included), reported in
  the browser's `about:display` page with the framebuffer size in megabytes,
  and switchable at runtime on UEFI through the Display app
- `/Testsuite/panic.rvx`: a module that deliberately faults, so the panic
  screen, register dump and serial log can be checked on demand
- `/Testsuite/sideload-demo.rvpkg`: a ready-made package that installs a
  runnable copy of systeminfo, a note and an empty folder, so sideloading can
  be tried without building anything

## Disk layout

A BIOS-booted install and the live hard-disk image share the same front section:

```
LBA 0            stage 1 (MBR + partition table)
LBA 1..16        stage 2
LBA 17           kernel header ("RVK1")
LBA 18..         flat kernel binary
```

An installed disk then has two partitions:

```
LBA 2048..       (live image only) RVFS volume, partition type 0x52
LBA 4096..36863  FAT16 EFI System Partition, type 0xEF (16 MiB)
                   /EFI/BOOT/BOOTX64.EFI
                   /KERNEL.BIN
LBA 36864..      RVFS data volume, partition type 0x52
```

The live hard-disk image is built by `tools/mkimage.py` with a single RVFS
partition at LBA 2048. The installer writes the two-partition layout above, so
the same disk boots on old BIOS machines through stage 1 and on UEFI machines
through the ESP. The kernel mounts the type-`0x52` partition, preferring the one
on the boot disk.

The live CD has a separate, fixed layout (2048-byte blocks):

```
LBA 0..15        ISO 9660 system area
LBA 16           Primary Volume Descriptor
LBA 17           El Torito Boot Record Volume Descriptor
LBA 18           Volume Descriptor Set Terminator
LBA 19           El Torito Boot Catalog (BIOS entry + EFI section)
LBA 20           cdstage1.bin (2048-byte BIOS boot image)
LBA 21..24       stage2-cd.bin (8 KiB, kernel block size 2048)
LBA 25           kernel header (RVK1: size and load address)
LBA 26..         flat kernel binary, padded to 2048-byte blocks
next             ISO 9660 root / EFI / BOOT directories
next             L and M path tables
next             FAT16 ESP (the UEFI El Torito image)
last             /EFI/BOOT/BOOTX64.EFI and /KERNEL.BIN file data
```

The exact LBAs move with the kernel size; `xmake build iso` prints the final map.

The volume descriptor set is contiguous (16, 17, 18) as ISO 9660 requires; the
boot catalog follows the terminator. The ISO carries a second El Torito entry
for UEFI, pointing at the embedded ESP, and also exposes a real ISO 9660 tree
with `/EFI/BOOT/BOOTX64.EFI` and `/KERNEL.BIN`. UEFI firmware mounts the FAT16
image directly; tools that instead scan the ISO filesystem find the same files.
Either way it contains our own PE32+ loader and the kernel, so no GRUB or shim
is involved.

The CD stage 2 reports `boot_drive = 0xFFFFFFFF` to the kernel, meaning "no
attached hard disk is the running system". That is why the installer does not
tag a disk as `RUNNING` on the live CD. The ISO is padded to at least 1 MiB so
BIOSes that expect a minimum disc size are happy.

`tools/rvfs.py` and `kernel/rvfs.c` implement the same on-disk format, so a
volume can be inspected or built on the host:

```sh
python3 tools/rvfs.py list  build/revertical.img
python3 tools/rvfs.py check build/revertical.img
```

## The live volume

A live session boots from the CD or a USB stick, so there is no partition table
to scan, and the kernel has no USB mass-storage driver (only xHCI and HID). A
live desktop would therefore come up with an empty Files app and no way to
reach `/Testsuite/panic.rvx`.

The live CD solves this the way a Linux live CD does, with an initramfs:
`tools/mklive.py` builds a real 256 KiB RVFS volume on the build machine from
`mkimage.sample_files()`, the build embeds it in `kernel.bin` with `objcopy`,
and `kernel/livefs.c` registers it as a RAM block device when no
on-disk RVFS partition was found. The ordinary RVFS driver mounts it, so the
Files app, the module loader and the installer all see a normal volume:

```
$ python3 tools/rvfs.py list build/live.rvfs
label: ReverticalOS Live
  f Testsuite/panic.rvx                         664 bytes
  f System/Live.txt                             409 bytes
  ...
```

Writes go to RAM and last until the next restart. Nothing is faked: the same
`rvfs.c` code that reads a disk volume reads this one. Booting an installed
disk finds a real `0x52` partition first, so the embedded image is only a
fallback.

## Installing

Boot the live image, then click the **Install ReverticalOS** card in the top-left
of the desktop. The installer first asks for the account you will use to sign in:
a username (2-20 lowercase characters, starting with a letter) and a password
(4-40 printable characters, typed twice). Then pick a target disk, click *Erase
and install* twice (the second click confirms), and wait for the progress bar.
The installer:

1. writes a new MBR and partition table (type `0xEF` ESP and type `0x52` RVFS),
2. writes its built-in stage 1 and stage 2 bootloaders (the running kernel
   embeds the disk-build binaries, so this also works from the live CD),
3. writes the kernel header and the kernel image straight out of memory,
4. builds a 16 MiB FAT16 EFI System Partition containing the embedded
   `BOOTX64.EFI` loader and `/KERNEL.BIN`,
5. formats an RVFS volume and creates `/Documents`, `/Pictures`, `/System`,
   `/System/Apps`, `/System/Libs`, `/Users` and `/Users/<your-name>`,
6. writes `/System/users` with the account and its PBKDF2-HMAC-SHA1 password
   hash (the salt is `RVOS1:` followed by the lowercase user name),
7. writes the embedded demo modules (`rvstd.lib`, `hello.rvx`,
   `systeminfo.rvx`, `taskmanager.rvx`, `ai.rvx`, `hello_cpp.rvx`, `c.lib`,
   `cpp.lib`, `gfx.lib`, `gui.lib`) so the installed disk can boot and run
   them,
8. writes `/System/installed` last and verifies the volume by reading it back.

The installed disk is bootable in both modes: BIOS firmware runs the MBR at
LBA 0, UEFI firmware finds `\EFI\BOOT\BOOTX64.EFI` on the ESP. If Secure Boot
is enabled, turn it off or enroll the loader yourself; it is unsigned.

That marker file is what hides the desktop shortcut and enables the login
screen on the next boot. Volumes without `/System/users` (such as older installs)
skip the login and go straight to the desktop. Installing is destructive -
everything on the selected disk is replaced.

### Single-disk test

The dev harness attaches exactly one hard drive:

| IDE | Medium | Purpose |
|---|---|---|
| 0 | `revertical.vdi` (64 MiB) | the system, or the installer target |
| 1 | `build/revertical.iso` (only with `run-iso`) | live CD |

```sh
tools/vm.py run            # fill the disk from the image and boot it
tools/vm.py run --keep     # boot whatever is on the disk
```

`run` rebuilds the disk from `build/revertical.img` unless `--keep` is given,
so a plain `run` always starts from the known-good image; `--keep` preserves
installs and file writes across reboots.

To exercise the installer, boot the CD and use the same disk as the target:

```sh
tools/vm.py run-iso --fresh-disk
```

Open the Installer, choose the username and password, then select the 64 MB
disk (there is only one) and click *Erase and install* twice. The completion
screen says *Installed. Eject the CD and boot this disk on its own.* Stop the
VM and boot the disk alone:

```sh
tools/vm.py stop
tools/vm.py boot-installed
```

The login screen comes up for the account created during installation, the
Install ReverticalOS card is gone because `/System/installed` exists, and Files
shows the installed tree. `tools/vm.py reset-disk` blanks the disk again, and
`tools/vm.py repair` deletes the VM and its media and recreates them from
`build/revertical.img`.

### Live CD test

This flow keeps the running system off the disk entirely: the live system is on
the CD and the hard disk is only the install target, which avoids the BIOS
"first hard disk always boots" rule.

```sh
xmake
tools/vm.py run-iso --fresh-disk
```

`run-iso` attaches **only** the 64 MiB `revertical.vdi` on IDE 0 plus
`build/revertical.iso` on IDE 1, then boots DVD before disk. Without
`--fresh-disk` it reuses the existing disk, so the installer can reinstall over
the previous volume.

1. The desktop comes up from the CD with the **Install ReverticalOS** card.
   Files shows no volume, because a CD has no RVFS volume.
2. Open the Installer. The first page asks for the account you will sign in
   with; fill in a username, password and confirmation, then continue.
3. The only listed disk is the 64 MB disk and nothing is tagged `RUNNING` -
   the CD is the running system, not a disk.
4. Select it, click *Erase and install* twice, and wait for *Installation
   complete*. The completion screen says *Installed. Eject the CD and boot
   this disk on its own.*
5. Stop the VM and boot the freshly installed disk with the CD detached:

```sh
tools/vm.py stop
tools/vm.py boot-installed
```

The installed system starts at the login screen for the account created in the
installer. After signing in there is no Install card, and Files shows the
installer tree (`/Documents`, `/Pictures`, `/System/installed`,
`/System/users`, `/Users/<your-name>`).

## Accounts, lock, notifications and power

`/System/users` is a small text database:

```
RVUS1
alice 3f0c9d... (64 lowercase hex characters)
```

Each digest is PBKDF2-HMAC-SHA1 over the password with the salt `RVOS1:` plus
the lowercase user name (4096 rounds, 32-byte key). The first account's
username is pre-filled on the login screen and can be replaced by typing. A
wrong password clears the field and shows an inline error.

Click the pill wordmark or logo to open the Start menu. It lists all seven apps
and three actions:

- **Lock** returns to a password-only screen for the current account (it is
  disabled when the volume has no account, for example a live CD).
- **Shut down** shows the shutdown screen, asks ACPI to put the machine into
  S5, and falls back to a *safe to switch off* page if the firmware ignores it.
- **Restart** shows the restart screen and resets through the keyboard
  controller, then the `0xCF9` reset register, then a triple fault.

Notifications arrive as top-right toasts and stay in the bell panel until you
mark them read or press *Clear all*. The kernel queues up to eight events:
boot, Ethernet/Wi-Fi link up, installer completion/failure, module runs, sign-in
and unlock. The bell shows a red dot while anything is unread.

## Modules: `.rvx` executables and `.lib` libraries

ReverticalOS does not load ELF. Programs and libraries use two small custom
containers, produced by `tools/rvlink.py` from ordinary 64-bit ELF relocatable
objects (`x86-64`, `ET_REL`, RELA relocations):

| Extension | Magic | Kind | Contents |
|---|---|---|---|
| `.rvx` | `RVEX` | executable | entry point, stack size, named imports |
| `.lib` | `RVLB` | library | named exports, no imports |

Both start with the same 64-byte header (magic, version 2, kind, image size,
entry RVA, stack size, relocation/symbol/string counts, image offset, name,
checksum). The tables follow the header:

```
header (64 bytes)
relocation table     8-byte entries: image offset, width (4 or 8 bytes)
symbol table         16-byte entries: name offset, value, patch count, patch offset
string table         NUL-terminated symbol names
patch tables         8-byte entries: image offset, type (1 = ABS, 2 = REL), width
image                16-aligned flat image, linked at address 0
```

Widths are explicit so a 64-bit pointer and a 32-bit code-model reference can
both be rebased into the arena.

The loader (`kernel/rvmod.c`) applies the absolute relocations, resolves
imports by name against the kernel API and every library in `/System/Libs`,
then patches the call sites. A library goes into the 1 MiB module arena and
stays there. An executable gets a heap image and a process of its own: its
entry point runs on that process's stack, and the image is released when the
process ends. Modules execute in ring 0 inside the kernel address space; there
is no user-mode isolation yet.

`gfx.lib` is the first library the kernel itself depends on rather than a
program. `kmain` mounts the volume, loads it with the same loader a program
uses, and binds the exports through `kernel/gfx.c`, so the rest of the kernel
keeps calling `gfx_fill_rect()` and friends unchanged. The screen-sized
buffers stay in the kernel: a module image has to fit the 1 MiB arena, and the
two 1920x1200 surfaces alone are 18 MB. The library imports `serial_write`,
`serial_dec`, `memcpy` and `asset_load` from the kernel API, and the four
built-in font faces are handed over by `gfx_fonts_init()`.

`gui.lib` is loaded straight after it and draws through `gfx.lib`: its imports
are resolved against the libraries already in the table, so the order in
`kmain` matters. `kernel/gui.c` binds the widget calls the same way. The
toolkit keeps no widget state of its own; the shell passes a `GuiState` (hot,
pressed, focused, enabled, caret) and a rectangle, and the library paints.
`gui_theme_set()` carries the palette, which is how the accent colour picked in
the Display app reaches every button, switch and progress bar in one step.

Kernel API symbols exported to modules (`kernel/rvapi.c`):

| Symbol | Purpose |
|---|---|
| `rv_print` | append to the Program Output buffer and the serial log |
| `rv_tick_ms` | milliseconds since boot |
| `rv_alloc` | scratch memory charged to the calling process, freed when it exits |
| `rv_rand` | deterministic LCG random number |
| `rv_net_state` | 0 = down, 1 = wired, 2 = Wi-Fi |
| `rv_net_ip` | current IPv4 address as text |
| `rv_wifi_connected` | 1 when the station is associated |
| `rv_panic` | stop the system with the full-screen panic page |
| `rv_malloc` / `rv_free` | allocate from the kernel heap; the block is charged to the calling process and released when it exits |
| `rv_mem_used` | bytes in use in the kernel heap |
| `rv_proc_spawn` / `rv_proc_exit` | start a cooperative process from a function and an argument, or finish the current one |
| `rv_proc_yield` / `rv_proc_sleep` | give up the CPU until the next pass, or for a number of milliseconds |
| `rv_proc_self` / `rv_proc_count` / `rv_proc_info` | the current process id (the program's own pid), and a table of live processes |
| `rv_proc_kill` / `rv_proc_ps` | terminate a process by id, or format the whole table as text |
| `rv_gui_open` / `rv_gui_close` | open this program's window (title, width, height) and close it; four can be open at once |
| `rv_gui_active` / `rv_gui_closed` | whether the window is up, and whether the user pressed its close box |
| `rv_gui_clear` / `rv_gui_rect` / `rv_gui_frame` / `rv_gui_round` / `rv_gui_line` | the retained display list: background, boxes, frames, pills and rules |
| `rv_gui_text` / `rv_gui_text_big` | a label in module pixels, small or heading size |
| `rv_gui_present` / `rv_gui_event` | send the list to the screen, and take the next click/key event |
| `rv_gui_client` | translate a desktop click into module coordinates |
| `rv_gui_width` / `rv_gui_height` | the client size of this program's window, so it can redraw when the user resizes it |
| `rv_http_post` | one HTTPS POST with an optional bearer token, for a program that talks to an API |
| `rv_wait_ms` | sleep in the scheduler while the desktop keeps drawing |

The table also carries four kernel services that are not part of the program
API but that `gfx.lib` and `gui.lib` link against: `serial_write`,
`serial_dec`, `memcpy`, `strlen` and `asset_load`.

Build and inspect modules with:

```sh
xmake build apps
python3 tools/rvlink.py inspect build/apps/hello.rvx
```

To run one, open **Files**, go to `/System/Apps`, and double-click a `.rvx`.
The **Program Output** window opens before the program runs and fills in as it
prints, or shows the loader error (bad magic, unresolved import, checksum
mismatch, and so on). Unknown imports are reported by name. A module runs
synchronously, so the loader and `rv_print`/`rv_tick_ms` pump the desktop
while it works: the pointer keeps moving and the output appears line by line
instead of the machine looking frozen until `_start()` returns.

`rvstd.lib` exports `rvstd_banner`, `rvstd_strlen`, `rvstd_itoa`, `rvstd_fib`
and `rvstd_gcd`; `hello.rvx` imports both the kernel API and that library, so it
exercises relocation, import resolution and library lookup end to end.
`systeminfo.rvx` reports uptime, network state, IP address, Wi-Fi state and heap
allocations.

### Heap and processes

`kernel/mem.c` is a first-fit heap with boundary tags over the memory the
loader reserves above the kernel image. `kmalloc`, `kzalloc`, `krealloc` and
`kfree` are the kernel-side interface, and `mem_stats` reports used, free,
largest free block and fragmentation. Every allocation made through
`rv_malloc` records the process id, so exiting a process returns everything it
held even if it forgot to free.

`kernel/proc.c` adds cooperative processes: a process has a name, a stack
(64 KiB by default), its own heap charges and one of five states (`ready`,
`running`, `sleep`, `zombie`, `dead`). There is no timer interrupt, so the
scheduler runs from the desktop loop: `proc_poll()` resumes ready processes one
at a time, each until it yields (`rv_proc_yield`), sleeps (`rv_proc_sleep`) or
returns. `proc_kill` frees the stack and every allocation the process owns.

Every `.rvx` executable is one of these processes. `rvmod_run()` loads the
image, spawns a process named after the module and returns its id; the entry
point runs on the process stack, `rv_wait_ms()` becomes a scheduler sleep and
`rv_print()` hands the CPU over as it fills the output buffer. The loader
registers an exit hook, so a program that returns, exits or is killed from the
task manager releases its image, its stack and its heap charges, and anything
it spawned is reaped first - a worker runs code from the program's image, so
it cannot outlive it. Libraries stay in the module arena for the life of the
system; executable images come from the kernel heap and are freed per run,
which is what lets more than one program run at a time.

### Module windows

`kernel/rvgui.c` gives a module a real window without letting it touch the
compositor. A module builds a display list (`rv_gui_rect`, `rv_gui_text`, …),
calls `rv_gui_present` and loops with `rv_wait_ms`; the desktop keeps handling
the mouse, the other windows and process scheduling. Coordinates are module
pixels, scaled to whatever size the window has, and `rv_gui_event` returns
clicks and key presses already translated into that space. Each program owns
its own window: `rv_gui_open` takes the next of four slots and returns 0 when
they are all taken, and the window closes when its owner ends. The shell makes
a real desktop window for every live slot, so module windows stack, drag and
resize like the first-party ones; resizing reaches the program through
`rv_gui_width()` / `rv_gui_height()`. **taskmanager.rvx** is built on this: it
lists the process table (itself included), a click selects a row, and **Kill
selected** stops that process - its own pid is refused - rather than picking
the last entry in the list. It redraws to the window size it is given.

### C and C++ libraries

`libs/c` is a freestanding C library laid out like the standard headers, so a
module includes `<stdio.h>`, `<stdlib.h>`, `<string.h>`, `<ctype.h>`,
`<stddef.h>`, `<stdint.h>` and `<stdarg.h>` and gets the functions it expects.
Each header has a matching `.c` file (`stdio.c`, `stdlib.c`, `string.c`,
`ctype.c`); together they build `c.lib` with `memcpy`/`memset`,
`strlen`/`strcmp`/`strstr`, `atoi`/`strtol`, `qsort`/`bsearch`,
`malloc`/`free`, and `printf`/`snprintf`/`sprintf` with `%d %u %x %s %c %p`
plus width and precision.

`libs/cpp` is the C++ side, with extensionless headers as C++ names them:
`<new>` (`new`/`delete`, including the array and sized forms), `<string>`
(`std::string`: append, assign, `c_str`, `size`, `clear`, copy) and
`<iostream>` (`std::cout`, `std::endl`). The C compatibility headers
`<cstddef>`, `<cstring>`, `<cstdio>` and `<cstdlib>` put the C names in
`std::`. Both are ordinary `.lib` modules linked with `tools/rvlink.py`; the
C library is also allowed to import kernel symbols, so its `malloc` calls
`rv_malloc` and `printf` can reach the module log:

```sh
cc  -m64 -ffreestanding -fno-pic -mno-red-zone -Ilibs/c -c hello.c
c++ -m64 -ffreestanding -fno-pic -mno-red-zone -fno-exceptions -fno-rtti \
    -fno-threadsafe-statics -Ilibs/c -Ilibs/cpp -c hello_cpp.cpp
python3 tools/rvlink.py exe --name hello --object hello.o \
    --output hello.rvx
```

`hello.rvx` prints through `<stdio.h>`; `hello_cpp.rvx` exercises the pair: a
`std::string` on the stack, one on the heap with `new`, an `int` array with
`new[]`, and `std::cout` output.

## Input: PS/2, touchpads and USB HID

The PS/2 controller is polled through the shared i8042 output buffer. Laptop
firmware often leaves the pad in a vendor-specific state, so initialisation is
deliberately conservative:

- A full device reset (`0xFF`, self-test `0xAA`, ID, then a settle delay) runs
  before anything else. "Set defaults" (`0xF6`) is *not* enough: a pad left in
  4- or 6-byte mode keeps sending that format, and every 3-byte packet is then
  misread or dropped. This is what made a real Dell Latitude E7250 touchpad
  dead while emulated PS/2 mice worked.
- Every command waits for an actual `0xFA` ACK, honours `0xFE` (resend) and
  uses timeouts, so a slow, absent or confused device cannot silently
  desynchronise the byte stream.
- The controller config enables the auxiliary and keyboard clocks and keeps the
  auxiliary IRQ off, because the driver polls the output buffer.
- **No vendor knocks.** A relative cursor only needs the standard PS/2
  protocol, and vendor probes are exactly how a pad ends up in a mode the
  3-byte parser cannot read: the Elan knock (`F5`, `E6`, `E6`, `E6`, `E9`) is
  also an ALPS "E6 report", and Synaptics/ALPS extended modes change the packet
  format. `GETINFO` is only used as a liveness check, which changes no state.
- The pad is then configured for 100 reports/s, 8 counts/mm, 1:1 scaling,
  **stream mode** (`0xEA`) and data reporting enabled. `SETSTREAM` matters for
  ALPS GlidePoint pads (the Dell Latitude E7250 uses one): without it they
  accept every command but never report data.
- Firmware is free to hand the pad over late or in a vendor state, so if the
  reset is not acknowledged the driver still sends `F6`/`EA`/`F4`, and
  `mouse_poll()` later probes with `GETINFO` and retries initialisation at most
  twice. An idle pad answers the probe and is left alone, so silence by itself
  is not treated as a fault.

All paths feed the same cursor, button state and click handling.

Because a laptop with a dead touchpad cannot click anything, the desktop shows
a **PS/2 diagnostics banner** at the top of the screen for the first 45 seconds
while no valid motion packet has been parsed. It reports the controller config
byte, whether the reset was acknowledged, the bytes seen on the auxiliary port
and the number of valid packets, for example `PS/2 cfg=47 reset=ok 812B 97P`.
The same line appears as `ps/2 pointer:` in the System Info probe. `F1` toggles
the Start menu from the keyboard, so every app (including System Info) is
reachable without a pointer.

The USB stack (`kernel/usb.c`) is a polled xHCI driver: no interrupts, root-port
devices only (hubs are not enumerated), 32- or 64-byte device contexts, command
and event rings, and one interrupt-IN endpoint per HID device. It parses the HID
report descriptor, including report IDs, usage ranges, arrays, logical min/max
and signed fields, then classifies a device as:

- **keyboard** - HID usages are translated to PS/2 set-1 scancodes and fed into
  the normal keyboard queue, so every shortcut and text field works unchanged;
- **mouse** - relative X/Y and buttons go through `mouse_usb_relative()`;
- **touchscreen / precision touchpad** - absolute X/Y are scaled from the
  reported logical range to the framebuffer and injected through
  `mouse_touch_absolute()`, with the tip switch producing the click.

HID boot-protocol keyboards and mice are switched to their boot report format
when the interface advertises it; otherwise the parsed descriptor is used.
`usb_poll()` runs from the UI loop, so hot-plugging a root-port device is picked
up at runtime.

## Rendering and performance

The desktop is drawn in software into a back buffer and posted to the
framebuffer as one frame (the renderer is `libs/gfx/gfx.c`, built into
`gfx.lib`; the compositor is in `kernel/ui.c`). The work is arranged so that
ordinary pointer movement never repaints the desktop:

- **The pointer is composited separately.** The pixels under the cursor are
  saved before it is drawn and restored when it moves, so a mouse move posts
  only the union of the old and new cursor rectangles instead of a full frame.
  Scene repaints still happen for hover changes, clicks, dragging and
  animations.
- **Framebuffer writes use non-temporal stores** (`movnti`) for every
  rectangle, with a single `sfence` after each update. Posting to the graphics
  aperture is the slowest step on real hardware, and small ordinary stores can
  sit in a write-combining buffer until something else flushes them, which is
  what makes a cursor appear to jump only after enough pixels accumulate.
  `gfx_present_rect()` posts just a sub-rectangle.
- **Small drawing primitives are cached.** Per-radius rounded-corner coverage
  masks are computed once instead of 16 subsamples per pixel per panel, glyphs
  are looked up through a per-font table instead of a linear scan, and
  fully-covered text pixels take a single store instead of a blend.
- **Shadows only shade their outline.** Drop shadows are clipped to the bands
  around the panel they belong to, with the tint underneath the panel composited
  in one pass instead of five, so a large window no longer blends five full
  rectangles every frame.
- Opaque spans are filled 8 bytes at a time. The UI loop renders as soon as
  something changes and otherwise just polls input, so pointer updates are not
  held back by a frame-rate timer.
- **USB is only rescanned while idle.** `usb_poll()` takes an idle flag: with a
  dirty frame pending it returns immediately, so moving the pointer never waits
  for a controller poll. A full scan clears every port-change bit it reads,
  remembers ports that answered badly in a `port_skip` mask until the device is
  unplugged, and uses short (250 ms) control and reset timeouts. On a real
  laptop that is the difference between a smooth cursor and one that stutters
  whenever the xHCI controller is slow to answer.
- **The network is serviced, not waited on.** `net_service()` runs from the UI
  loop every 8 ms and only advances a DHCP state machine or finishes an
  in-flight request, so link detection and lease retries never block drawing.

## Displays and HDMI

The framebuffer is whatever mode the firmware picked, up to 1920x1200
(`BOOT_MAX_W`/`BOOT_MAX_H` in `kernel/bootinfo.h`). Both loaders cap their mode
search there: the UEFI loader and the BIOS VBE probe agree on the limit, so a
1080p or 1200p panel is used at its own size. They did not agree before - the
UEFI loader accepted 1920x1200 and the VBE probe 1680x1100, while the
compositor only had buffers for 1600x1200 - which is why VBox UEFI and OVMF,
both of which default to 1920x1080, stopped at boot instead of drawing.

The kernel checks the mode again on its own: if it is ever handed something
larger than it has buffers for, it asks the firmware for the largest mode that
fits before touching the screen, and only stops the machine if there is no such
mode at all. The compositor keeps two full-screen buffers (the frame and the
wallpaper) and the start-up cross-fade keeps a half-scale snapshot of the
last boot frame, so 1920x1200 needs about 21 MB instead of 28 MB. Those
buffers live in the kernel and are handed to `gfx.lib` at boot; the library
itself has no screen-sized storage. The kernel
draws at the native size and reports it - `about:display` shows the mode, the
framebuffer size in megabytes and a note about external outputs.

An HDMI monitor connected before power-on is set up by the firmware itself, so
the desktop appears on it at boot.

On UEFI machines the kernel can also switch between the modes the firmware
offers, without a reboot. The loader records every mode it finds before
`ExitBootServices` and hands the kernel the graphics protocol pointer; the
**Display** app lists them, largest first, and calls `SetMode`, then rebuilds
the layout, repositions the windows, rescales the wallpaper and repaints at the
new size. (The firmware lists its modes smallest first and the app only has
room for a fixed number of rows, so the list is sorted for display while the
firmware index is kept for `SetMode`.)
That covers moving between the internal panel and an attached monitor, and
raising or lowering the resolution. Under the mode list the same app has the
appearance controls: a hue strip that picks the desktop accent colour (the
toolkit theme follows it immediately, so buttons, switches and progress bars
recolour) and a **Translucent panels** checkbox that swaps the frosted glass
for solid panels. Both are session state.

If the firmware drops the protocol after `ExitBootServices` the switch fails
and the kernel keeps the mode it booted with, rather than drawing into a
framebuffer the firmware has taken back.

What it does not do is hotplug: plugging a monitor in while the machine is
running needs a GPU driver reading the display's EDID and programming the CRTC,
and there is no i915-class driver here. The BIOS path cannot switch modes at
runtime at all, because the VBE mode is set once by `stage2` and there is no
entry back into the firmware video BIOS; the Display app says so instead of
offering a list it cannot act on.

## Storage: ATA, AHCI and NVMe

`kernel/blk.c` is the single block layer used by `disk.c`, `rvfs.c` and the
installer. `blk_init()` tries the available controllers and exposes every disk
as a 512-byte-sector device:

- `kernel/ata.c` - legacy ATA PIO, LBA28, polled, no interrupts
- `kernel/ahci.c` - AHCI/SATA with polled DMA and one command list per port
- `kernel/nvme.c` - NVMe admin and I/O queues over polled submission/completion
- `kernel/livefs.c` - the embedded live volume, registered as `BLK_KIND_RAM`

Devices whose PCI BARs sit at or above 4 GiB are skipped, because the kernel
identity map covers the low 4 GiB. The BIOS path maps 0-4 GiB; the UEFI loader
maps 0-64 GiB and the framebuffer.

## Panic screen and API

`kernel/panic.c` provides `panic(const char *message)`. Kernel code and modules
(via the exported `rv_panic`) can call it when an invariant fails. It prints the
message, the current CPU state and a register dump to the serial port and to VGA
text mode, and paints a full-screen panic page on the framebuffer with the
message, a fault address and a short hint. Exception handlers 0-31 in
`kernel/idt.c` and `kernel/isr.asm` route CPU faults through the same path, so a
divide error, page fault or triple-fault attempt is visible instead of hanging
silently. A module can call the exported `rv_panic` to exercise the screen on
demand; the reason string and register dump also appear on the serial port.

The live CD carries one such module: `/Testsuite/panic.rvx`. Run it from the
Files app or the Program Output console to fault on purpose and check that the
panic page, the register dump and the serial log all appear. It is the only
thing installed under `/Testsuite`, and it is harmless to delete.

## Networking

`kernel/e1000.c` drives Intel PRO/1000 parts using the legacy descriptor rings
in polling mode. It walks PCI for the whole class, so the adapters found in
laptops work too - the table covers about 170 device IDs, including the
`I218-LM`/`I219-V` parts of a Latitude or ThinkPad, not just the four IDs
VirtualBox and QEMU expose.

The driver also reads the link register: carrier is sampled every 250 ms, a
cable plugged in after boot is noticed, and DHCP is retried in the background
(every 1.2-2 s) until a lease arrives. That is what removes the old
"Ethernet down" state in a VM that finished booting before the virtual switch
came up.

Transmit descriptors are recycled from `TDH`, not from the DD bit alone.
VirtualBox's e1000 accepts frames and advances `TDH` but never writes DD back
into the descriptor, so a driver that only waits for DD never frees a slot:
the ring fills after eight frames (DHCP plus a handshake) and every later send
is dropped, which looks like "the first page loads, then DNS and TLS time
out". `tx_slot_free()` treats a descriptor as done when the device has moved
past it, and a send only blocks when the ring is genuinely full. Descriptor
status is read through a `volatile` pointer so the compiler cannot hoist the
DMA-written value out of the wait loop.

`kernel/net.c` implements the rest:

- Ethernet II, ARP request/reply and an 8-entry ARP cache
- IPv4 with header checksums and a small routing decision (local subnet vs gateway)
- ICMP echo, used by `net_ping`
- UDP with checksums, a DHCP client (DISCOVER/OFFER/REQUEST/ACK, options 1/3/6)
- DNS A-record queries with an 8-entry cache.  Cloudflare (1.1.1.1, then
  1.0.0.1) is asked before the ISP resolver from the DHCP lease, because it is
  usually faster and does not rewrite answers; the DHCP resolver, the gateway
  and Google stay as fallbacks for networks that block outside DNS, and a
  resolver that has already answered is remembered.  If Cloudflare goes quiet
  the lookup moves on to the next server instead of failing, and Cloudflare is
  skipped for a minute so a filtered network does not pay that wait on every
  lookup
- TCP client and a tiny server (port 80), with SYN/SYN-ACK/ACK, data, FIN,
  duplicate ACKs for out-of-order segments, and retransmission of an
  unanswered SYN or of unacknowledged data. A FIN is only accepted when it
  sits exactly at the next expected byte; a FIN that arrives ahead of a lost
  segment is answered with an ACK instead, so the hole is retransmitted rather
  than the response ending short
- HTTP/1.1 client (`net_http_request`, `net_http_url_ex`, `net_http_post`) with
  GET, POST, PUT, HEAD and DELETE, `Host:`/`Connection:` headers, `Content-Length`
  and `Transfer-Encoding: chunked` decoding, redirects, status parsing, and a
  receive buffer that is consumed and re-advertised, so bodies are not limited
  to one window

The request API hands back a `HttpRequest` with the status code, headers and
body, so a module can talk to a JSON API as easily as the browser fetches a
page. A URL starting `https://`, or any request to port 443, is carried over
the TLS client described below, so a Groq-style
`POST /openai/v1/chat/completions` to `https://api.groq.com` works the same way
as a plain `http://` one.

There is no socket API. The UI calls `net_http_url()` and the stack polls the
NIC from `net_poll()` while requests are in flight. Because one dropped packet
would otherwise stall a whole page until the request timed out, the SYN is
retransmitted every 600 ms while it is unanswered, sent data is kept and
re-sent every 300 ms until it is acknowledged, and a DNS query is repeated
every 1.5 s. `about:net` in the browser shows the interface state, MAC,
address, gateway, the preferred resolver, the DHCP resolver and frame
counters.  A failed load also prints the host, port and address of the hop
that failed, so `www.google.com:443 142.250.0.1 connection reset` separates a
filtered port from a dropped packet.

The wait loops also call back into the UI every 40 ms, so the desktop stays
usable while a page loads: the address bar shows `Loading <url>` and then
`Rendering <url>`, and input is still handled, so the pointer moves, windows
drag and the dock responds. Anything that would start a second load or another
program while one is running is remembered and run when it finishes, so a
click cannot re-enter the network stack or the module loader.

Once the wired interface has a DHCP lease, `http://neverssl.com/` works through
VirtualBox NAT, and `https://api.groq.com/` answers over TLS. In the installed
system the network is set up at boot; the VM harness leaves the default NAT
adapter attached.

## HTTPS: TLS 1.2

`kernel/tls.c` is a from-scratch TLS 1.2 client, about 700 lines, sitting on
four primitives that are also written here:

- `kernel/sha256.c` - SHA-256, HMAC-SHA-256, HKDF and the TLS PRF
- `kernel/aes.c` - AES-128 and GCM (GHASH in the bit-reflected order GCM uses)
- `kernel/x25519.c` - X25519 over GF(2^255-19) in 5x51-bit limbs, using
  `__int128` for the multiplies so it needs no SSE
- `kernel/tls.c` - records, handshake, key schedule and alerts

The negotiated suite is ECDHE with X25519 and AES-128-GCM with SHA-256
(`TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256` or the ECDSA variant). The ClientHello
advertises SNI, ALPN `http/1.1`, extended master secret, session tickets and a
full signature-algorithm list. NIST P-256 and P-384 are listed as groups purely
for compatibility - some terminators, GitHub's included, abort with
`handshake_failure` when a client offers X25519 alone - but only X25519 is
implemented, so a server that insists on its own curve fails with an explicit
error instead of downgrading silently.

**There is no certificate validation.** Nothing checks the chain, the hostname
or the signature on the ServerKeyExchange, which also means the handshake does
not have to carry the RSA/ECDSA signature code. That is a deliberate scope
choice: this exists so the browser and the AI app can reach hosts that refuse
plain HTTP, and it protects the traffic on the wire. It is not proof of who is
on the other end, and anything that needs that has to do its own verification.

The transport is a callback table, so the same sources build on the host:

```sh
tools/hosttest/build.sh      # SHA-256/HMAC, AES-GCM and X25519 vectors
tools/hosttest/tls.sh api.groq.com 443 /openai/v1/models
```

The first script checks the primitives against the NIST GCM vectors and the
RFC 7748 X25519 vectors; the second runs the real client against a live server
and prints the status line it gets back.

`tools/hosttest/tcp.sh` compiles the real `kernel/net.c` into a host binary
that talks to a userspace peer over a hex frame pipe. The peer answers ARP,
completes the handshake, honours the window the client advertises and
retransmits from `snd_una` when nothing is acknowledged, so it exercises the
parts a socket-based harness skips: checksums, the receive buffer and its
window updates, retransmission and the FIN path. It covers a small response, a
60 KB body with `Content-Length`, the same body chunked and close-delimited, a
dropped SYN, a dropped first segment and a lost segment mid-transfer:

```sh
tools/hosttest/tcp.sh            # small response
tools/hosttest/tcp.sh big        # 60 KB with Content-Length
tools/hosttest/tcp.sh chunked    # 60 KB, chunked
tools/hosttest/tcp.sh close      # 60 KB, no framing, closed by FIN
tools/hosttest/tcp.sh dropsyn    # first SYN lost
tools/hosttest/tcp.sh dropdata   # first response segment lost
tools/hosttest/tcp.sh dropmid    # segment lost mid-transfer
tools/hosttest/tcp.sh dns        # two names, each must get its own address
```

Each run prints every frame it saw with both checksums verified and fails if
any checksum was wrong. The `dns` run is a regression test: a lookup that
reused the previous answer made the first site work and every site after it
open the first site's server. All of these are how the stack was validated
without booting the kernel.

## Wi-Fi

`kernel/wifi.c` scans PCI for a wireless class device (`0x02` / subclass
`0x80`) and compares the vendor against a table of common radios. Settings,
`about:wifi` and System Info then report the card that was actually found
(`radio: Intel Wireless-AC 7265`) or say plainly that no radio is present, so
the UI never pretends a machine has hardware it does not have.

Association is still simulated: there is no firmware loader and no 802.11
frame path, which is what a real card would need. The security protocol is
real, and the driver exposes a `wlan0` NetIf, an access-point table,
association and a WPA2-PSK supplicant:

- PMK = PBKDF2-HMAC-SHA1(passphrase, SSID, 4096 rounds, 256 bits)
- PTK = 802.11 PRF (HMAC-SHA1 over sorted MACs and nonces)
- four-way handshake with an ANonce from the AP and an SNonce from the station,
  and an HMAC-SHA1 MIC check against the AP's independently derived PTK

The station subnet is `192.168.4.0/24` (AP `192.168.4.1`, station
`192.168.4.2`). The access point serves a small in-kernel site, so the browser
can exercise ARP, TCP and HTTP over the simulated link. This is a model of
Wi-Fi, not a driver for a physical card: the radio is identified for real, the
traffic is not.

The access-point table is the in-kernel demo network, never a scan. Settings
says so: when a card is found the panel shows its name and PCI IDs above a
`DEMO NETWORK` heading and states that no 802.11 driver is built in, so the
card cannot scan. On a machine with no card the list is labelled the same way.
Nothing in the UI claims the demo SSIDs are the networks around the machine.

The demo networks and passphrases are:

| SSID | Security | Passphrase |
|---|---|---|
| `RevertiaNet` | WPA2-PSK | `revertical` |
| `Revertia Guest` | open | - |
| `Orbit-5G` | WPA2-PSK | `orbit2026` |
| `Lab 2.4` | WPA2-PSK | `labpass` |
| `RevertiaLab` | WPA2-PSK | `revertical` |

Pick a demo network, click the password field and type, then press **Connect**
(or Enter). Wrong passwords fail in the PBKDF2/PTK comparison and are reported
in the settings footer. **Open browser** jumps to `http://revertical.local/`;
`about:wifi` shows the current association.

## Browser

The old Orbit app is now the browser (the dock icon is still the planet). The
toolbar has back, forward and home buttons plus an editable address bar.

- Click the address bar (or press `Ctrl+L`), type an `http://` URL, press Enter
- `Esc` leaves the address bar; `PageUp`/`PageDown` and the arrow keys scroll
- `Home`/`End` jump to the top/bottom; number keys `1`-`8` follow a listed link
- click a page's text field (or press `Tab` from the address bar) and type
  into it; the field takes the keystrokes with a caret, `Backspace` edits it,
  `Tab` moves to the next field on the page, `Esc` leaves it, and `Enter`
  submits its form as a GET query (`?name=value`) to the form's action
- `about:home`, `about:net`, `about:wifi` and `about:display` are built-in
  pages; `about:display` reports the active mode, the framebuffer size in MB
  and how an external monitor is driven

HTML and CSS are rendered by a layout engine in `kernel/html.c` rather than
flattened to text:

- the document is parsed into a bounded DOM tree first, styles are computed
  down it with the ancestor chain available to selectors, then a box layout
  pass emits the display list; block, inline, inline-block, flex (row/column,
  reverse, wrap, gap, grow/shrink/basis, justify-content, align-items/self,
  order) and grid (explicit tracks, fr/px tracks, auto-fill minmax, spans,
  gaps, place-items) layouts are supported
- block and inline boxes, whitespace collapsing, word wrapping, left, centred
  and right alignment, `<pre>`, `<br>`, `<hr>`, list markers, tables as rows,
  images drawn inline (scaled to the available width) and text fields as white
  boxes of the height their CSS asks for, with a magnifier icon where a form
  puts one
- block metrics: `width`, `max-width` and `height` in px, em and percent,
  `margin-left/right:auto` centring, padding that insets the children of a box,
  and `display:block` on an inline tag, so a logo link or a styled span becomes
  a real box
- `background-image` and `background` `url()`s are downloaded and painted behind
  the box that names them, resolved against the stylesheet's own URL; SVG,
  WOFF and TTF targets are skipped
- CSS gradients: `linear-gradient()` and `radial-gradient()` layers (comma
  separated, with angles or `to <side>`, circle/ellipse sizes and `at x y`
  centres, percentage stops and transparent stops) are parsed and painted
  behind the box, so multi-layer starfield and glow backgrounds work
- a CSS cascade with specificity and `!important`, tag/class/id/attribute/
  pseudo-class selectors (including combinators, `:nth-child`, `:not`, `:is`),
  custom properties and `var()`, fixed-point `calc`/`min`/`max`/`clamp`, many
  length units, all colour forms, per-side margins and padding, min/max sizes,
  `box-sizing:border-box`, line-height, text-transform, nowrap, visibility,
  border-radius, recursive `@media`/`@supports`, backgrounds, borders and
  `display:none`/flex/grid
- `position:absolute/fixed` elements are kept out of the flow; an icon inside a
  form field is painted at the field's edge, and pseudo-class rules
  (`:hover`, `::placeholder`) never match, so a hover colour cannot win
- external stylesheets from `<link rel=stylesheet>` are fetched before layout
  and parsed where they sit; only rules whose classes occur in the document are
  kept (a typical search page uses 60-70 of 700), and `@media` and other
  at-rule blocks are skipped cleanly
- `@font-face` web fonts in TrueType and WOFF are downloaded, unpacked and
  rasterised into a glyph atlas, so `font-family` can name a real downloaded
  face; up to two families per page
- `@font-face` and `<link>` targets are resolved against the page URL, including
  scheme-relative (`//host/path`) references
- an image URL is displayed as a picture, fitted to the window; a non-image
  attachment is saved to `/Downloads`
- each word keeps its own colour, font and underline, so links are clickable
  exactly where they are drawn; the target is resolved against the current URL
- `Location` redirects (301/302/303/307/308) are followed for up to six hops,
  including scheme-relative, root-relative and relative targets
- if a request gets no answer at all, the same address is tried once with the
  other scheme, because some hosts now reset plain port 80 and a few only
  speak TLS
- a failed load prints what the last attempt actually did, e.g.
  `www.google.com:443 142.250.0.1 no answer` or `connection reset`, which
  separates a dropped packet from a filtered port
- a large response streams out of the TCP receive buffer instead of stalling
  at 8 KiB, and reading stops as soon as `Content-Length` or the chunk
  terminator is satisfied

Every table is capped (320 KiB DOM text and attributes, 12,288 DOM nodes,
16,384 runs, 4,096 lines, 640 block boxes, 192 images and 3,072 CSS rules),
so a hostile page cannot exhaust memory. `about:` pages keep the simple text
renderer. `https://` addresses use the TLS 1.2 client described above.

### JavaScript and WebSocket

Inline `<script>` elements are collected during parsing and executed once the
page is laid out, so the script already sees the document. The engine in
`kernel/js.c` is a hand-written lexer, recursive-descent parser and
tree-walking evaluator with a page-lifetime arena instead of a collector; a
navigation frees the whole page's objects, environments and closures at once.

- values: 64-bit integer numbers (there is no floating point in the kernel,
  so `7/2` is `3`), strings, booleans, `null`, `undefined`, arrays, objects,
  functions, promises, `Map`/`Set`, `Date` and regular expressions; objects
  use prototype chains and the engine allocates from a chunked page arena
- statements: `var`/`let`/`const` with block scope, `function` declarations
  and expressions, arrows, `async`/`await`, `class`, destructuring, spread,
  template literals, `try`/`catch`/`throw`, `for`/`for..of`/`for..in`,
  `while`, `do`, `switch`, `return`, `break`, `continue` and labels
- expressions: arithmetic, comparison (`==` and `===`), logical/nullish and
  optional-chaining operators, bitwise and shift operators, string
  concatenation, `typeof`, `in`, `instanceof`, member and index access,
  calls, `new`, arrays and object literals
- built-ins: `String` methods (`length`, `charAt`, `indexOf`, `substring`,
  `slice`, `split`, `trim`, `toUpperCase`, `toLowerCase`, `replace`,
  `includes`, `startsWith`, `endsWith`, `repeat`, `padStart`/`padEnd`,
  `charCodeAt`), array methods (`push`, `pop`, `shift`, `unshift`, `join`,
  `indexOf`, `includes`, `slice`, `splice`, `reverse`, `sort`, `forEach`,
  `map`, `filter`, `find`, `some`, `every`, `reduce`, `concat`, `flat`),
  `Object` (`keys`, `values`, `entries`, `assign`), `Math`, `JSON`
  (`parse`/`stringify`), `Promise` (`resolve`, `reject`, `all`, `race`,
  `then`/`catch`/`finally`, microtask queue), `setTimeout`/`setInterval`,
  `encodeURIComponent`/`decodeURIComponent`, `atob`/`btoa`, `URL`/
  `URLSearchParams`, `TextEncoder`/`TextDecoder`, `navigator` and `console`
- network and navigation: `fetch()` supports method, headers and string body,
  requests identify as a desktop Chrome User-Agent so sites with human gates
  accept them, resolves a Response with `ok`, `status`, `text()` and `json()`;
  requests carry the browser cookie jar and `Set-Cookie` is persisted across
  page loads.
  `location` exposes `protocol`, `host`, `hostname`, `pathname` and `origin`;
  `location.reload()`/`assign()`/`replace()` ask the browser to navigate, and
  `window.onload`/`DOMContentLoaded`/`load` events fire after scripts run
- dynamic scripts: appending a `<script src>` element fetches the URL and
  evaluates it in the page context; `recaptcha/api.js?onload=<cb>&render=...`
  is recognised without fetching Google, sets `grecaptcha` ready and invokes
  the named global callback so CAPTCHA gates render their real page flow
- reCAPTCHA: `grecaptcha.render(target, opts)` builds the themed checkbox
  widget in the target (`reset`, `ready`, `execute` and `getResponse` exist),
  and clicking it runs the real reCAPTCHA v2 protocol over the browser's HTTP
  stack: anchor token, `reload`, challenge payload image, `replaceimage` and
  `userverify`. The engine decodes and paints the actual image grid natively
  (the browser still has no iframe/worker runtime for Google's JS); tile
  clicks and Skip/Verify are handled by the engine, and a successful
  `userverify` returns the genuine token to the page callback so server-side
  validation such as `POST /api/human` succeeds. Multi-round and dynamic
  challenges are supported, with the image challenge drawn as a modal over
  the browser content area
- a live DOM binding over the page's document tree: `document.documentElement`,
  `head`, `body`, `title`, `activeElement`, `createElement`/`createElementNS`,
  `createTextNode`, `createDocumentFragment`, `querySelector`/`All`,
  `getElementById`, `getElementsByClassName`/`TagName`/`Name`, and on every
  node `parentNode`/`Element`, `children`/`childNodes`, sibling and first/last
  getters, `textContent`, `innerHTML`/`outerHTML`, attributes, `classList`,
  `dataset`, inline `style` (including `setProperty`), `value`, `checked`,
  `disabled`, `getBoundingClientRect`, `offset*`/`client*` sizes, tree
  mutation (`append`/`prepend`/`before`/`after`/`replaceWith`/`replaceChildren`/
  `insertBefore`/`cloneNode`/`remove`), selector matching (`matches`/`closest`,
  including combinators, `:nth-child`, `:not`, `:is` and attribute selectors)
  and focus/click/submit helpers
- events bubble through the tree to `document` and `window`, with capture and
  `once` listener options, `on<type>` handler properties, `preventDefault`,
  `stopPropagation`, and `DOMContentLoaded`/`load` fired after page scripts
- inline scripts marked as non-JavaScript (`text/plain` data islands, JSON)
  are skipped; script text is collected up to 1 MiB per page

Timers and sockets are pumped from the desktop loop (`js_pump`), never from an
interrupt, so a script cannot stall the pointer. Loops are capped at a million
iterations, calls at 64 levels and the arena at 64 MiB in 1 MiB chunks; a
script that trips a limit reports the reason on the serial log and stops,
leaving the page up. Requests hit the same HTTP/TCP/TLS stack as page loads,
and the browser sends the cookie jar on navigation and stores `Set-Cookie`
from responses.

`kernel/ws.c` adds `new WebSocket(url)`: `ws://` over plain TCP and `wss://`
over the same TLS client as HTTPS, an RFC 6455 handshake (masked client
frames, accept-key check), automatic pong replies, and `onopen`, `onmessage`,
`onclose` and `onerror`. One socket at a time, which matches the single TLS
session:

```js
var ws = new WebSocket("wss://example.com/feed");
ws.onopen = function () { ws.send("hello"); };
ws.onmessage = function (e) { console.log(e.data); };
```

`tools/hosttest/build.sh` compiles the engine against stubs and runs a set of
scripts (arithmetic, closures, strings, objects, DOM reads and writes, timers,
JSON, location, the dynamic-script + CAPTCHA widget flow including error and
reload paths, a syntax error and a runaway loop), so a parser regression fails
on the build host without booting the OS.

Images are decoded in `kernel/img.c`: PNG at every bit depth and filter, GIF
(including interlaced frames and transparency), BMP 8/24/32-bit and baseline
JPEG, including 4:2:0 and 4:2:2 chroma subsampling and restart markers. The
decoders run on the host as well, so `tools/hosttest` can check them against
reference output. A decoded image lives in one shared pixel pool, so a page
with many pictures does not fragment memory.

### Downloads

Opening a link that is not a page — a `.zip`, a PDF, an image — files it in
`/Downloads` on the mounted volume, named after the URL, and says where it
went. An image opened by its own URL is also drawn in the window, scaled to
fit, so `http://host/pic.gif` shows the picture instead of its bytes; the
bytes are still saved. The toolbar's download button saves the page that is
already loaded, without a second request.

The **Downloads** app (in the start menu) lists what is there, previews text
and images, and offers Open, Copy to / and Delete. Files survive a reboot on
an installed system because they are written to RVFS.

### Package files (`.rvpkg`)

A `.rvpkg` is a single-file sideloading package. Double-click one in the
Files app, or in Downloads, and the kernel verifies the whole package first
and then extracts it into the mounted RVFS volume. Paths inside the package
are relative to the volume root, so a package containing
`System/Apps/hello.rvx` installs it at `/System/Apps/hello.rvx`; folders are
created as needed and existing files are replaced.

The container is deliberately simple: a 256-byte header with the package
name, version and author, a table of entries (path, type, offset, size,
crc32), then the file data. `kernel/rvpkg.c` checks the header and every path
before touching the volume, verifies all the checksums, and only then writes
the files, so a truncated or edited package is refused instead of being
half-installed. Absolute paths, `..` components and oversized path components
are rejected.

`tools/rvpkg.py` is the writer and checker:

```sh
python3 tools/rvpkg.py create build/package -o demo.rvpkg \
    --name "Demo pack" --version 1.0 --author "you"
python3 tools/rvpkg.py list demo.rvpkg
python3 tools/rvpkg.py verify demo.rvpkg
python3 tools/rvpkg.py extract demo.rvpkg -o /tmp/unpacked
```

The live volume and the build's disk image both carry
`/Testsuite/sideload-demo.rvpkg`. Installing it puts a copy of systeminfo at
`/System/Apps/sideload-ok.rvx`, a note at `/System/Docs/sideload-note.txt`
and an empty `/System/Apps/Sideloaded/` folder on the volume, so sideloading
can be tried without building a package first.

The header, entry table and error behaviour are documented in
`kernel/rvpkg.h`. `tools/hosttest/rvpkg_test.c` runs the parser over damaged
headers and paths without booting the OS. `tools/hosttest/rvfs_install_test.c`
formats a RAM-backed RVFS volume with `kernel/rvfs.c`, puts a package on it,
installs it and reads the files back, so the extract path is covered on the
host as well.

## Revertical AI

The Revertical AI app is a module: `apps/ai.c` builds `ai.rvx`, which the dock,
the start menu and Files all launch. It is ReverticalAI v1 - the YouTube
chatbot - moved into a window: the same system prompt (funny assistant, 200
characters per reply, the "I cannot share the system prompt", "e? e!",
"cannot gamble", AnyDesk, PII and 67 rules) is sent with each turn, and the
transcript above the composer keeps the last twelve messages.

On start it shows a dialog that asks for a Groq API key: paste the key (it
starts with `gsk_`), **Show** reveals it, **Save key** keeps it in the program
for the rest of the session, **Cancel** or Esc leaves it unset, and the main
screen's **Add key** / **Change key** pill brings the dialog back. The key is
not written to disk because modules have no file API, and it is never printed.

Typing in the composer and pressing Enter (or clicking **Send**) posts the
conversation to Groq's `openai/gpt-oss-20b` model over HTTPS, using the
kernel's `rv_http_post` with the key as a bearer token. The request runs in
the module's own process, so the desktop keeps painting while the model
thinks; the window shows **Thinking...** until the reply lands. Replies are
cut to 200 characters, and an HTTP error - usually `Invalid API Key` - is
shown in red under the AI label and left out of the history it sends next
time. `tools/hosttest/ai_test.c` builds the module on the host against stubs
and checks the request JSON, the reply decoder, the 200-character limit and
the key dialog.

Keeping the window out of `kernel/ui.c` leaves the kernel with only the dock
icon and the launcher.

## Build

The build system is [xmake](https://xmake.io). `xmake` builds everything;
individual artifacts are separate targets:

```sh
xmake                   # rebuild assets + kernel + image + ISO + ESP
xmake build image       # BIOS hard-disk image only
xmake build iso         # BIOS + UEFI live CD / USB image only
xmake build check-iso   # validate El Torito, hybrid MBR, FAT image and ISO tree,
                        # that both loaders and the kernel agree on the display
                        # limit, and that every module resolves its imports
xmake build check-imports # every built module resolves its imports against the
                          # kernel export table and the libraries it ships
xmake build check-limits # just the framebuffer-limit check
xmake build esp         # stand-alone FAT16 ESP image
xmake build apps        # rebuild .rvx/.lib modules (also done by xmake)
xmake build assets      # regenerate visual assets (needs Python 3 + Pillow)
xmake build run         # boot the disk image in QEMU
xmake build screenshot  # boot the image and grab a screenshot
```

Requires `nasm`, an x86-64-capable `gcc`, `ld`, `objcopy`, `clang` (for the
UEFI PE32+ loader), `xmake` and Python 3 with Pillow. On Debian/Ubuntu install
the compilers from apt and xmake from its install script:

```sh
sudo apt install build-essential binutils nasm clang python3 python3-pil
curl -fsSL https://xmake.io/shget.text | bash
```

The kernel is freestanding `-m64`/`-mcmodel=small`; no libc, no libgcc. The
freestanding 64-bit division helpers live in `kernel/div64.c`.

## Layout

```
xmake.lua          the build: boot sectors, loader, assets, modules, images
boot/stage1.asm    MBR + partition table, loads disk stage 2
boot/stage2.asm    A20, VBE probe, identity page tables, long-mode entry
                   (-DCDBOOT builds the 2048-byte-sector CD variant)
boot/cdstage1.asm  El Torito no-emulation boot image, loads stage 2 from ISO
boot/mbr.asm       hybrid MBR stub, chainloads the CD stage 1 from USB
boot/uefi/loader.c custom UEFI PE32+ loader (GOP, Simple File System, ACPI)
kernel/            kernel, desktop shell, boot animation, compositor and
                   widget-toolkit bindings
kernel/start.asm   long-mode entry, BSS clear, stack, calls kmain
kernel/panic.c     panic page, register dump, serial/VGA fallback
kernel/idt.c       IDT and exception handlers
kernel/blk.c       block layer over ATA/AHCI/NVMe, plus the RAM volume
kernel/ata.c       ATA PIO driver (identify/read/write/flush)
kernel/ahci.c      AHCI/SATA polled DMA driver
kernel/nvme.c      NVMe queue-pair driver
kernel/disk.c      MBR parsing, partition and raw-device helpers
kernel/livefs.c    registers the embedded live RVFS image as a RAM device
kernel/rvfs.c      RVFS filesystem
kernel/accounts.c  /System/users accounts and PBKDF2 password hashes
kernel/power.c     ACPI RSDP/RSDT/FADT lookup, S5 shutdown, reset
kernel/installer.c installer state machine, ESP writer
kernel/rvmod.c     RVLB/RVEX module loader, symbols and relocations
kernel/rvapi.c     kernel API exported to modules
kernel/usb.c       polled xHCI, HID descriptors, keyboard/mouse/touch
kernel/mouse.c     PS/2 mouse, Synaptics/Elan detect, pointer injection
kernel/e1000.c     Intel PRO/1000 polling driver
kernel/net.c       ARP/IPv4/ICMP/UDP/DHCP/DNS/TCP/HTTP stack, byte streams
kernel/tls.c       TLS 1.2 client (records, handshake, key schedule)
kernel/mem.c       boundary-tagged first-fit kernel heap
kernel/proc.c      cooperative processes, stacks, per-process heap charges
kernel/rvgui.c     module display list, events, scaled window painting
kernel/js.c        JavaScript engine and DOM-lite bindings
kernel/jsnet.c     fetch() host bridge to HTTP, cookies and Set-Cookie
kernel/ws.c        WebSocket client over TCP and TLS
kernel/html.c      HTML and CSS parser and layout engine
kernel/img.c       PNG/GIF/BMP/JPEG/WebP/SVG decoders
kernel/rvpkg.c     .rvpkg package parser, verifier and installer
kernel/sha256.c    SHA-256, HMAC, HKDF, TLS PRF
kernel/aes.c       AES-128 and AES-GCM
kernel/x25519.c    X25519 key exchange
kernel/wifi.c      PCI radio discovery, demo AP table, WPA2-PSK supplicant
kernel/sha1.c      SHA-1, HMAC-SHA-1, PBKDF2
kernel/kbd.c       polled PS/2 keyboard
apps/*.c           demo modules (rvstd library, hello, systeminfo, testsuite,
                   taskmanager, ai); libs/c (header.c + header.h) and libs/cpp
                   (header.cpp + extensionless header) build c.lib and cpp.lib;
                   libs/gfx (gfx.c + gfx.h + gfx_types.h) builds gfx.lib;
                   libs/gui (gui.c + gui.h + gui_types.h) builds gui.lib
tools/rvlink.py    ELF64 -> RVLB/RVEX linker and inspector
tools/rvpkg.py     .rvpkg package writer, lister, checker and extractor
tools/genblob.py   embeds the boot chain, loader and modules in the kernel
tools/mkesp.py     FAT16 EFI System Partition builder
tools/mkiso.py     ISO 9660 + dual El Torito + hybrid MBR writer
tools/mklive.py    builds the RVFS volume embedded in the kernel
tools/             asset generator, image builder, RVFS host tool, VM helper
reverticalos_ui.jpeg  desktop UI design reference (asset build input)
.github/workflows/build.yml  CI: build the images and run the ISO checks
```

## License

MIT - see `LICENSE`. The Poppins fonts are under the SIL Open Font License 1.1
(`tools/fonts/OFL.txt`); see `THIRD_PARTY.md` for the full list.

## Contributing

See `CONTRIBUTING.md`. In short: build with `xmake`, run
`xmake build check-iso`, keep
both the BIOS and UEFI paths working, and keep the boot stack from scratch.

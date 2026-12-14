-- ReverticalOS build system
--
-- Requires: nasm, an x86-64 capable gcc/g++, ld (elf_x86_64 and i386pep),
-- objcopy, clang for the UEFI loader, and python3.  The kernel is
-- freestanding: no libc, no Linux, no GRUB/Limine.
--
--   xmake                BIOS disk image + live ISO + ESP
--   xmake build kernel   build/kernel.bin only
--   xmake build apps     the .rvx modules and .lib libraries
--   xmake build assets   regenerate the visual assets (needs Pillow)
--   xmake check-iso      validate the El Torito, hybrid MBR, FAT and ISO tree
--   xmake check-limits   just the framebuffer-limit check
--   xmake run            boot the disk image in QEMU (or the vm.py fallback)
--   xmake run-iso        boot the live ISO
--   xmake run-vbox       boot the disk image in VirtualBox
--   xmake screenshot     boot the disk image and grab a screenshot

set_project("reverticalos")
set_version("1.0.0")
set_xmakever("2.9.0")
set_policy("check.auto_ignore_flags", false)
set_languages("gnu11", "gnuxx17")

local B = "build"
local PY = "python3"

-- The kernel is compiled for a machine with no FPU and no SSE registers: the
-- compiler is not allowed to emit a single floating-point instruction.
local KCFLAGS = {
    "-m64", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter",
    "-ffreestanding", "-fno-pic", "-fno-pie", "-fno-stack-protector",
    "-fno-builtin", "-fno-asynchronous-unwind-tables", "-fno-unwind-tables",
    "-mno-red-zone", "-mcmodel=small", "-mno-sse", "-mno-sse2", "-mno-mmx",
    "-mno-80387", "-msoft-float",
}

local KCXXFLAGS = {
    "-m64", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter",
    "-ffreestanding", "-fno-pic", "-fno-pie", "-fno-stack-protector",
    "-fno-builtin", "-fno-exceptions", "-fno-rtti", "-fno-threadsafe-statics",
    "-fno-use-cxa-atexit", "-fno-asynchronous-unwind-tables",
    "-fno-unwind-tables", "-mno-red-zone", "-mcmodel=small", "-mno-sse",
    "-mno-sse2", "-mno-mmx", "-mno-80387", "-msoft-float",
}

local KINCS = { "libs/c", "libs/cpp", "kernel", "libs/gfx",
                "libs/gui", B }

-- xmake sandboxes the top-level chunk, where the process helpers are missing.
-- Everything below that talks to a tool is a function of the scope the
-- callbacks run in, which is passed in as "env".
local function run(env, prog, args)
    env.execv(prog, args or {})
end

local function py(env, args)
    local argv = {}
    for _, a in ipairs(args) do
        table.insert(argv, a)
    end
    env.execv(PY, argv)
end

-- Rebuild "out" only when it is missing or older than one of its inputs.
local function stale(out, inputs)
    local o = os.mtime(out) or 0
    if o == 0 then
        return true
    end
    for _, f in ipairs(inputs) do
        if (os.mtime(f) or 0) > o then
            return true
        end
    end
    return false
end

local function mkdir(env, dir)
    run(env, "mkdir", { "-p", dir })
end

-- Boot sector binaries ----------------------------------------------------
--
-- stage1 is a raw 512-byte MBR; the ISO chain uses its own 2048-byte stage 1
-- and the same stage 2 assembled for CD blocks; mbr.asm is the hybrid stub
-- that lets a USB stick written from the ISO boot on legacy BIOS.

local function gen_stage(env)
    mkdir(env, B)
    local jobs = {
        { "boot/stage1.asm", B .. "/stage1.bin", {} },
        { "boot/stage2.asm", B .. "/stage2.bin", {} },
        { "boot/cdstage1.asm", B .. "/cdstage1.bin", {} },
        { "boot/stage2.asm", B .. "/stage2-cd.bin", { "-DCDBOOT" } },
        { "boot/mbr.asm", B .. "/mbr.bin", {} },
    }
    for _, j in ipairs(jobs) do
        if stale(j[2], { j[1] }) then
            local args = { "-f", "bin" }
            for _, d in ipairs(j[3]) do
                table.insert(args, d)
            end
            table.insert(args, j[1])
            table.insert(args, "-o")
            table.insert(args, j[2])
            run(env, "nasm", args)
        end
    end
end

-- UEFI loader -------------------------------------------------------------
--
-- A freestanding x86-64 PE/EFI application: clang targets the Windows GNU ABI
-- and ld emits a PE32+ image with a fixed base and no imports.

local function gen_loader(env)
    local efi = B .. "/bootx64.efi"
    if not stale(efi, { "boot/uefi/loader.c" }) then
        return
    end
    mkdir(env, B)
    run(env, "clang", {
        "--target=x86_64-unknown-windows-gnu",
        "-ffreestanding", "-fshort-wchar", "-mno-red-zone",
        "-fno-stack-protector", "-fno-builtin", "-O2", "-Wall", "-Wextra",
        "-c", "boot/uefi/loader.c", "-o", B .. "/bootx64.o",
    })
    run(env, "ld", {
        "-m", "i386pep", "--subsystem", "10", "-e", "efi_main",
        "--image-base", "0x10000000", "-o", efi, B .. "/bootx64.o",
    })
end

-- Visual assets -----------------------------------------------------------
--
-- tools/genassets.py renders the wallpaper, icons and fonts from
-- reverticalos_ui.jpeg with Pillow; objcopy then turns the blob into an
-- object the kernel links against.

local function gen_assets(env)
    local blob = B .. "/assets.bin"
    local inputs = { "tools/genassets.py", "reverticalos_ui.jpeg" }
    for _, f in ipairs(os.files("tools/fonts/*.ttf")) do
        table.insert(inputs, f)
    end
    mkdir(env, B)
    if stale(blob, inputs) then
        py(env, { "tools/genassets.py" })
    end
    if stale(B .. "/assets_blob.o", { blob }) then
        run(env, "objcopy", {
            "-I", "binary", "-O", "elf64-x86-64", "-B", "i386:x86-64",
            blob, B .. "/assets_blob.o",
        })
    end
end

-- Modules ----------------------------------------------------------------
--
-- Each .rvx or .lib is a container built by tools/rvlink.py from a single
-- object file.  The sources are small, so they are compiled here directly
-- instead of through one target per module.

local RVSTD_EXPORTS = {
    "rvstd_banner", "rvstd_strlen", "rvstd_itoa", "rvstd_fib", "rvstd_gcd",
}

local function gen_apps(env)
    local incflags = {}
    for _, d in ipairs(KINCS) do
        table.insert(incflags, "-I" .. d)
    end
    local function flags(base)
        local t = {}
        for _, f in ipairs(base) do
            table.insert(t, f)
        end
        for _, f in ipairs(incflags) do
            table.insert(t, f)
        end
        return t
    end
    local cflags = flags(KCFLAGS)
    local cxxflags = flags(KCXXFLAGS)

    mkdir(env, B .. "/apps")
    mkdir(env, B .. "/apps/Testsuite")
    mkdir(env, B .. "/libs/c")
    mkdir(env, B .. "/libs/cpp")
    mkdir(env, B .. "/libs/gfx")
    mkdir(env, B .. "/libs/gui")
    mkdir(env, B .. "/modules")

    -- Header lists double as build dependencies: editing a header rebuilds
    -- the units that include it.
    local c_headers = {
        "libs/c/stddef.h", "libs/c/stdint.h", "libs/c/stdarg.h",
        "libs/c/string.h", "libs/c/stdlib.h", "libs/c/ctype.h",
        "libs/c/stdio.h",
    }
    local cpp_headers = {
        "libs/cpp/new", "libs/cpp/string", "libs/cpp/iostream",
        "libs/cpp/cstddef", "libs/cpp/cstring", "libs/cpp/cstdio",
        "libs/cpp/cstdlib",
    }
    local cxx_deps = {}
    for _, f in ipairs(c_headers) do
        table.insert(cxx_deps, f)
    end
    for _, f in ipairs(cpp_headers) do
        table.insert(cxx_deps, f)
    end

    local function cc(src, obj, cxx, deps)
        local inputs = { src }
        if deps then
            for _, f in ipairs(deps) do
                table.insert(inputs, f)
            end
        end
        if stale(obj, inputs) then
            local args = {}
            for _, f in ipairs(cxx and cxxflags or cflags) do
                table.insert(args, f)
            end
            table.insert(args, "-c")
            table.insert(args, src)
            table.insert(args, "-o")
            table.insert(args, obj)
            run(env, cxx and "g++" or "gcc", args)
        end
    end

    local function rvlink(out, inputs, args)
        if stale(out, inputs) then
            local argv = { "tools/rvlink.py" }
            for _, a in ipairs(args) do
                table.insert(argv, a)
            end
            table.insert(argv, "--output")
            table.insert(argv, out)
            py(env, argv)
        end
    end

    -- rvstd.lib: the standard library module
    local rvstd_o = B .. "/apps/rvstd.o"
    cc("apps/rvstd.c", rvstd_o, false)
    local rvstd_args = { "lib", "--name", "rvstd", "--object", rvstd_o }
    for _, s in ipairs(RVSTD_EXPORTS) do
        table.insert(rvstd_args, "--export")
        table.insert(rvstd_args, s)
    end
    rvlink(B .. "/apps/rvstd.lib", { rvstd_o, "tools/rvlink.py" }, rvstd_args)

    -- c.lib and cpp.lib mirror the standard headers: one object per header,
    -- named after it (stdio.c backs <stdio.h>, string.cpp backs <string>).
    local c_units = {
        { "libs/c/string.c", "string" },
        { "libs/c/stdlib.c", "stdlib" },
        { "libs/c/ctype.c", "ctype" },
        { "libs/c/stdio.c", "stdio" },
    }
    local c_objs = {}
    local c_inputs = { "tools/rvlink.py" }
    for _, u in ipairs(c_units) do
        local o = B .. "/libs/c/" .. u[2] .. ".o"
        cc(u[1], o, false, c_headers)
        table.insert(c_objs, o)
        table.insert(c_inputs, o)
    end
    local c_args = { "lib", "--name", "c", "--allow-imports", "--export-all" }
    for _, o in ipairs(c_objs) do
        table.insert(c_args, "--object")
        table.insert(c_args, o)
    end
    rvlink(B .. "/apps/c.lib", c_inputs, c_args)

    local cpp_units = {
        { "libs/cpp/new.cpp", "new" },
        { "libs/cpp/string.cpp", "string" },
        { "libs/cpp/iostream.cpp", "iostream" },
    }
    local cpp_objs = {}
    local cpp_inputs = { "tools/rvlink.py" }
    for _, u in ipairs(cpp_units) do
        local o = B .. "/libs/cpp/" .. u[2] .. ".o"
        cc(u[1], o, true, cxx_deps)
        table.insert(cpp_objs, o)
        table.insert(cpp_inputs, o)
    end
    local cpp_args = { "lib", "--name", "cpp", "--allow-imports",
                       "--export-all" }
    for _, o in ipairs(cpp_objs) do
        table.insert(cpp_args, "--object")
        table.insert(cpp_args, o)
    end
    rvlink(B .. "/apps/cpp.lib", cpp_inputs, cpp_args)

    -- gfx.lib: the software compositor.  The kernel keeps only the screen
    -- buffers and the call table; this library draws.  It is built with its
    -- own include directory first so "gfx.h" resolves to the library's
    -- prototypes, not the kernel's binding header.
    local gfx_flags = {}
    for _, f in ipairs(KCFLAGS) do
        table.insert(gfx_flags, f)
    end
    table.insert(gfx_flags, "-Ilibs/gfx")
    for _, d in ipairs(KINCS) do
        table.insert(gfx_flags, "-I" .. d)
    end
    local gfx_o = B .. "/libs/gfx/gfx.o"
    local gfx_deps = { "libs/gfx/gfx.c", "libs/gfx/gfx.h",
                       "libs/gfx/gfx_types.h", "kernel/types.h",
                       "kernel/bootinfo.h", "kernel/assets.h",
                       "kernel/assets_ids.h", "kernel/trig.h",
                       "kernel/serial.h", "kernel/string.h" }
    if stale(gfx_o, gfx_deps) then
        local args = {}
        for _, f in ipairs(gfx_flags) do
            table.insert(args, f)
        end
        table.insert(args, "-c")
        table.insert(args, "libs/gfx/gfx.c")
        table.insert(args, "-o")
        table.insert(args, gfx_o)
        run(env, "gcc", args)
    end
    rvlink(B .. "/apps/gfx.lib", { gfx_o, "tools/rvlink.py" },
           { "lib", "--name", "gfx", "--allow-imports", "--export-all",
             "--object", gfx_o })

    -- gui.lib: window frames and widgets.  It draws through gfx.lib, so the
    -- compositor's include directory comes first: "gfx.h" must resolve to the
    -- library API, not to the kernel's binding header.
    local gui_flags = {}
    for _, f in ipairs(KCFLAGS) do
        table.insert(gui_flags, f)
    end
    table.insert(gui_flags, "-Ilibs/gfx")
    table.insert(gui_flags, "-Ilibs/gui")
    for _, d in ipairs(KINCS) do
        table.insert(gui_flags, "-I" .. d)
    end
    local gui_o = B .. "/libs/gui/gui.o"
    local gui_deps = { "libs/gui/gui.c", "libs/gui/gui.h",
                       "libs/gui/gui_types.h", "libs/gfx/gfx.h",
                       "libs/gfx/gfx_types.h", "kernel/types.h",
                       "kernel/assets.h", "kernel/trig.h",
                       "kernel/string.h", "kernel/serial.h" }
    if stale(gui_o, gui_deps) then
        local args = {}
        for _, f in ipairs(gui_flags) do
            table.insert(args, f)
        end
        table.insert(args, "-c")
        table.insert(args, "libs/gui/gui.c")
        table.insert(args, "-o")
        table.insert(args, gui_o)
        run(env, "gcc", args)
    end
    rvlink(B .. "/apps/gui.lib", { gui_o, "tools/rvlink.py" },
           { "lib", "--name", "gui", "--allow-imports", "--export-all",
             "--object", gui_o })

    -- Executables
    local exes = {
        { "hello", "apps/hello.c", false, c_headers },
        { "systeminfo", "apps/systeminfo.c", false, nil },
        { "taskmanager", "apps/taskmanager.c", false, nil },
        { "ai", "apps/ai.c", false, nil },
        { "hello_cpp", "apps/hello_cpp.cpp", true, cxx_deps },
    }
    for _, e in ipairs(exes) do
        local o = B .. "/apps/" .. e[1] .. ".o"
        cc(e[2], o, e[3], e[4])
        rvlink(B .. "/apps/" .. e[1] .. ".rvx", { o, "tools/rvlink.py" },
               { "exe", "--name", e[1], "--object", o })
    end

    -- The testsuite module is copied into /Testsuite on the volume.
    local panic_o = B .. "/modules/panic.o"
    cc("apps/testsuite.c", panic_o, false)
    rvlink(B .. "/modules/panic.rvx", { panic_o, "tools/rvlink.py" },
           { "exe", "--name", "panic", "--object", panic_o })
    local panic_img = B .. "/apps/Testsuite/panic.rvx"
    if stale(panic_img, { B .. "/modules/panic.rvx" }) then
        run(env, "cp", { B .. "/modules/panic.rvx", panic_img })
    end
end

-- Live volume ------------------------------------------------------------
--
-- The live session has no disk to mount, so the RVFS volume is carried inside
-- the kernel and registered as a RAM block device by kmain.c.

local function gen_live(env)
    local rvfs = B .. "/live.rvfs"
    mkdir(env, B)
    -- The volume carries the modules, so a rebuilt .rvx or .lib must refresh
    -- it as well.  Watching the tools alone left the live CD with the module
    -- set from the previous build.
    local inputs = { "tools/mklive.py", "tools/mkimage.py", "tools/rvfs.py",
                     "tools/rvpkg.py" }
    for _, pattern in ipairs({ B .. "/apps/*.rvx", B .. "/apps/*.lib",
                               B .. "/apps/Testsuite/*" }) do
        for _, f in ipairs(os.files(pattern)) do
            table.insert(inputs, f)
        end
    end
    if stale(rvfs, inputs) then
        py(env, { "tools/mklive.py", "--apps-dir", B .. "/apps",
                  "--output", rvfs })
    end
    if stale(B .. "/liveblob.o", { rvfs }) then
        run(env, "objcopy", {
            "-I", "binary", "-O", "elf64-x86-64", "-B", "i386:x86-64",
            rvfs, B .. "/liveblob.o",
        })
    end
end

-- Embedded boot files ----------------------------------------------------
--
-- The installer writes the boot sector, stage 2, the UEFI loader and the
-- modules straight out of memory, so they are linked into the kernel.  That
-- also lets a live CD install to a disk with no boot disk present.

local function gen_bootblob(env)
    local hdr = B .. "/bootblob.h"
    local inputs = {
        "tools/genblob.py", B .. "/stage1.bin", B .. "/stage2.bin",
        B .. "/bootx64.efi", B .. "/apps/rvstd.lib", B .. "/apps/hello.rvx",
        B .. "/apps/systeminfo.rvx", B .. "/apps/taskmanager.rvx",
        B .. "/apps/ai.rvx",
        B .. "/apps/hello_cpp.rvx", B .. "/apps/c.lib", B .. "/apps/cpp.lib",
        B .. "/apps/gfx.lib", B .. "/apps/gui.lib",
        B .. "/apps/Testsuite/panic.rvx",
    }
    mkdir(env, B)
    if not stale(hdr, inputs) then
        return
    end
    py(env, { "tools/genblob.py",
              "--stage1", B .. "/stage1.bin", "--stage2", B .. "/stage2.bin",
              "--loader", B .. "/bootx64.efi",
              "--file", "rvstd.lib=" .. B .. "/apps/rvstd.lib",
              "--file", "hello.rvx=" .. B .. "/apps/hello.rvx",
              "--file", "systeminfo.rvx=" .. B .. "/apps/systeminfo.rvx",
              "--file", "taskmanager.rvx=" .. B .. "/apps/taskmanager.rvx",
              "--file", "ai.rvx=" .. B .. "/apps/ai.rvx",
              "--file", "hello_cpp.rvx=" .. B .. "/apps/hello_cpp.rvx",
              "--file", "c.lib=" .. B .. "/apps/c.lib",
              "--file", "cpp.lib=" .. B .. "/apps/cpp.lib",
              "--file", "gfx.lib=" .. B .. "/apps/gfx.lib",
              "--file", "gui.lib=" .. B .. "/apps/gui.lib",
              "--file", "Testsuite/panic.rvx=" .. B .. "/apps/Testsuite/panic.rvx",
              "--output", B .. "/bootblob.c", "--header", hdr })
    -- The generated source is compiled with the kernel's own flags.
    local args = {}
    for _, f in ipairs(KCFLAGS) do
        table.insert(args, f)
    end
    for _, d in ipairs(KINCS) do
        table.insert(args, "-I" .. d)
    end
    table.insert(args, "-c")
    table.insert(args, B .. "/bootblob.c")
    table.insert(args, "-o")
    table.insert(args, B .. "/bootblob.o")
    run(env, "gcc", args)
end

-- Code generators exposed as build steps so they can also be run on their
-- own, e.g. "xmake build assets" after editing the wallpaper.

target("stage")
    set_kind("phony")
    on_build(function ()
        gen_stage(os)
    end)

target("loader")
    set_kind("phony")
    on_build(function ()
        gen_loader(os)
    end)

target("assets")
    set_kind("phony")
    on_build(function ()
        gen_assets(os)
    end)

target("apps")
    set_kind("phony")
    on_build(function ()
        gen_apps(os)
    end)

target("live")
    set_kind("phony")
    add_deps("apps")
    on_build(function ()
        gen_live(os)
    end)

target("bootblob")
    set_kind("phony")
    add_deps("stage", "loader", "apps")
    on_build(function ()
        gen_bootblob(os)
    end)

-- Kernel -----------------------------------------------------------------
--
-- The generators run again in before_build because the compiler must not see
-- installer.c before bootblob.h exists: the staleness checks make the second
-- pass free.

target("kernel")
    set_kind("binary")
    set_toolset("as", "nasm")
    add_files("kernel/*.c", "kernel/*.asm")
    add_includedirs(KINCS)
    add_cflags(KCFLAGS)
    add_cxxflags(KCXXFLAGS)
    add_ldflags({
        "-nostdlib", "-no-pie", "-static", "-Wl,--build-id=none",
        "-Wl,-T,kernel/linker.ld",
        B .. "/assets_blob.o", B .. "/liveblob.o", B .. "/bootblob.o",
    })
    add_deps("stage", "loader", "assets", "apps")
    set_targetdir(B)
    before_build(function ()
        gen_stage(os)
        gen_loader(os)
        gen_assets(os)
        gen_apps(os)
        gen_live(os)
        gen_bootblob(os)

        -- The blob objects reach the link through add_ldflags, so xmake does
        -- not watch them: a regenerated volume or boot blob would leave the
        -- old kernel linked.  Drop the ELF when a blob is newer and xmake
        -- relinks it (and, through it, kernel.bin and the images).
        local elf = B .. "/kernel"
        if os.isfile(elf) then
            local built = os.mtime(elf)
            for _, blob in ipairs({
                B .. "/assets_blob.o", B .. "/liveblob.o", B .. "/bootblob.o",
            }) do
                if (os.mtime(blob) or 0) > built then
                    os.rm(elf)
                    break
                end
            end
        end
    end)
-- The flat kernel binary and the __bss_end check live in their own target.
-- xmake considers a target "done" once it is linked, which lets dependents
-- start before an after_build hook has run; a phony target's on_build is
-- fully ordered before its dependents, so the images always see kernel.bin.

target("kernelbin")
    set_kind("phony")
    add_deps("kernel")
    on_build(function ()
        local elf = B .. "/kernel"
        local bin = B .. "/kernel.bin"
        local syms = os.iorunv("nm", { elf })
        local bss = syms:match("(%x+)%s+B%s+__bss_end")
        if bss and tonumber(bss, 16) > 0x4000000 then
            raise("kernel BSS ends at 0x" .. bss ..
                  ", above the UEFI loader reservation (0x4000000)")
        end
        if stale(bin, { elf }) then
            run(os, "objcopy", { "-O", "binary", elf, bin })
        end
        print("kernel.bin: %d bytes", os.filesize(bin))
    end)

-- Bootable images --------------------------------------------------------

target("image")
    set_kind("phony")
    add_deps("kernelbin", "apps")
    on_build(function ()
        py(os, { "tools/mkimage.py",
                 "--stage1", B .. "/stage1.bin", "--stage2", B .. "/stage2.bin",
                 "--kernel", B .. "/kernel.bin", "--apps-dir", B .. "/apps",
                 "--output", B .. "/revertical.img" })
    end)

-- FAT16 EFI System Partition: /EFI/BOOT/BOOTX64.EFI plus /KERNEL.BIN.
target("esp")
    set_kind("phony")
    add_deps("kernelbin", "loader")
    on_build(function ()
        py(os, { "tools/mkesp.py", "--loader", B .. "/bootx64.efi",
                 "--kernel", B .. "/kernel.bin", "--output", B .. "/esp.img" })
    end)

target("iso")
    set_kind("phony")
    add_deps("kernelbin", "esp", "loader")
    on_build(function ()
        py(os, { "tools/mkiso.py",
                 "--cdstage1", B .. "/cdstage1.bin",
                 "--stage2", B .. "/stage2-cd.bin",
                 "--kernel", B .. "/kernel.bin",
                 "--esp", B .. "/esp.img",
                 "--loader", B .. "/bootx64.efi",
                 "--mbr", B .. "/mbr.bin",
                 "--output", B .. "/revertical.iso" })
    end)

-- Checks and launchers ---------------------------------------------------
--
-- These are phony targets so that "xmake build check-iso" works like the old
-- "make check-iso" did.

target("check-limits")
    set_kind("phony")
    set_default(false)
    on_build(function ()
        py(os, { "tools/checklimits.py" })
    end)

target("check-imports")
    set_kind("phony")
    set_default(false)
    add_deps("apps")
    on_build(function ()
        py(os, { "tools/checkimports.py" })
    end)

target("check-iso")
    set_kind("phony")
    set_default(false)
    add_deps("iso", "apps")
    on_build(function ()
        py(os, { "tools/checklimits.py" })
        py(os, { "tools/checkimports.py" })
        py(os, { "tools/checkiso.py", B .. "/revertical.iso" })
    end)

target("run")
    set_kind("phony")
    set_default(false)
    add_deps("image")
    on_build(function ()
        if os.isfile("/usr/bin/qemu-system-i386") then
            run(os, "qemu-system-i386", { "-m", "256", "-drive",
                "file=" .. B .. "/revertical.img,format=raw,if=ide",
                "-vga", "std", "-machine", "pc" })
        else
            py(os, { "tools/vm.py", "run", "--image", B .. "/revertical.img" })
        end
    end)

target("run-iso")
    set_kind("phony")
    set_default(false)
    add_deps("iso")
    on_build(function ()
        py(os, { "tools/vm.py", "run-iso", "--image", B .. "/revertical.iso" })
    end)

target("run-vbox")
    set_kind("phony")
    set_default(false)
    add_deps("image")
    on_build(function ()
        py(os, { "tools/vm.py", "run", "--image", B .. "/revertical.img" })
    end)

target("screenshot")
    set_kind("phony")
    set_default(false)
    add_deps("image")
    on_build(function ()
        py(os, { "tools/vm.py", "screenshot", "--image", B .. "/revertical.img",
                 "--out", B .. "/screenshot.png" })
    end)

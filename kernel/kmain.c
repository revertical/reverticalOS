#include "types.h"
#include "bootinfo.h"
#include "serial.h"
#include "io.h"
#include "string.h"
#include "gfx.h"
#include "gui.h"
#include "assets.h"
#include "timer.h"
#include "rtc.h"
#include "mouse.h"
#include "kbd.h"
#include "net.h"
#include "rvmod.h"
#include "bootanim.h"
#include "blk.h"
#include "disk.h"
#include "livefs.h"
#include "rvfs.h"
#include "installer.h"
#include "accounts.h"
#include "power.h"
#include "ui.h"
#include "idt.h"
#include "panic.h"
#include "usb.h"
#include "mem.h"
#include "proc.h"

extern u8 __bss_start[];
extern u8 __bss_end[];

static void fade_to_desktop(void)
{
    const int steps = 26;
    for (int i = 0; i <= steps; i++) {
        int lin = i * 255 / steps;
        int t = lin * lin * (765 - 2 * lin) / 65025;
        gfx_present_fade((u8)t);
        if (i < steps)
            timer_delay_ms(26);
    }
}

void kmain(BootInfo *bi)
{
    memset(__bss_start, 0, (size_t)(__bss_end - __bss_start));

    serial_init();
    serial_write("\r\nReverticalOS kernel alive\r\n");
    idt_init();

    if (!bi || bi->magic != BOOTINFO_MAGIC)
        panic("bootloader passed invalid BootInfo");

    /* Heap: the RAM the loader found for us, or a conservative fallback just
       above the kernel's reserved span on the BIOS path, where there is no
       memory map to consult. */
    {
        uintptr_t base;
        u32 size;
        if (bi->mem_base >= 0x100000ull && bi->mem_size >= (8ull << 20) &&
            bi->mem_base + bi->mem_size > (u64)(uintptr_t)__bss_end) {
            base = (uintptr_t)bi->mem_base;
            size = (u32)bi->mem_size;
        } else {
            base = 0x4000000u;
            size = 32u * 1024u * 1024u;
        }
        mem_init(base, size);
        proc_init();
    }

    serial_write("Framebuffer: ");
    serial_dec(bi->fb_phys);
    serial_write(" mode ");
    serial_hex(bi->mode);
    serial_write(" ");
    serial_dec(bi->width);
    serial_write("x");
    serial_dec(bi->height);
    serial_write(" pitch ");
    serial_dec(bi->pitch);
    serial_write(" bpp ");
    serial_dec(bi->bpp);
    serial_write("\r\n");

    timer_init();

    blk_init();
    disk_init();

    const DiskPart *volume = 0;
    if (bi->boot_drive == 0xFFFFFFFEu) {
        /* UEFI has no BIOS drive number: mount the first RVFS volume. */
        for (int i = 0; i < disk_part_count(); i++) {
            if (disk_part(i)->type == 0x52) {
                volume = disk_part(i);
                break;
            }
        }
    } else if (bi->boot_drive != 0xFFFFFFFFu) {
        int boot_slot = (int)(bi->boot_drive & 0x7F);
        for (int i = 0; i < disk_part_count(); i++) {
            if (disk_part(i)->type == 0x52 &&
                disk_part(i)->slot == boot_slot) {
                volume = disk_part(i);
                break;
            }
        }
    }
    /* A live session boots from CD or USB with no disk to scan, and the
     * kernel has no mass-storage driver, so the Files app would be empty and
     * /Testsuite/panic.rvx unreachable.  The build embeds a small RVFS image
     * for exactly that case; register it as a RAM device and mount it. */
    if (!volume && live_volume_register())
        volume = live_volume();

    if (volume && rvfs_mount(volume) == RVFS_OK) {
        const RvfsVolume *v = rvfs_volume();
        serial_write("rvfs: mounted '");
        serial_write(v->label);
        serial_write("' ");
        serial_dec((v->total_blocks - v->free_blocks) * v->block_size / 1024);
        serial_write(" KiB used of ");
        serial_dec(v->total_blocks * v->block_size / 1024);
        serial_write(" KiB\r\n");
    } else {
        serial_write("rvfs: no volume mounted\r\n");
    }

    /* The compositor is a module library.  The boot animation, the desktop
       and the panic screen itself draw through it, so it is loaded as soon
       as the volume can be read; a kernel without gfx.lib has no way to put
       a pixel on the screen and stops here. */
    rvmod_init();
    if (gfx_lib_load() != 0)
        panic("gfx.lib is missing from /System/Libs");
    if (gui_lib_load() != 0)
        panic("gui.lib is missing from /System/Libs");

    gfx_init(bi);
    assets_init();
    gfx_load_backgrounds();
    gfx_fonts_init(&g_font_ui13, &g_font_ui15, &g_font_ui15sb,
                   &g_font_title19);
    gui_fonts(&g_font_ui13, &g_font_ui15, &g_font_ui15sb, &g_font_title19);

    mouse_init((int)gfx.width / 2, (int)gfx.height / 2,
               (int)gfx.width - 1, (int)gfx.height - 1);
    kbd_init();
    power_init(bi->acpi_rsdp);

    usb_init();

    installer_init(bi->boot_drive);
    accounts_init();

    net_init();
    serial_write("net: ");
    serial_write(net_status_line());
    serial_write("\r\n");

    RtcTime now;
    rtc_read(&now);
    serial_write("rtc: ");
    serial_dec((u32)now.year);
    serial_write("-");
    serial_dec((u32)now.month);
    serial_write("-");
    serial_dec((u32)now.day);
    serial_write(" ");
    serial_dec((u32)now.hour);
    serial_write(":");
    serial_dec((u32)now.minute);
    serial_write("\r\n");

    boot_anim_run();

    /* The final boot frame is in the composition buffer.  Keep a small copy
       of it for the cross-fade, put the desktop wallpaper in the spare
       buffer, then compose the desktop and fade into it. */
    gfx_fade_capture();
    gfx_reload_wallpaper();

    ui_init();
    ui_render();
    fade_to_desktop();
    gfx_present();

    serial_write("desktop: online\r\n");
    ui_run();
}

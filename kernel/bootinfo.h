#ifndef RVOS_BOOTINFO_H
#define RVOS_BOOTINFO_H

#include "types.h"

/* Shared by the BIOS stage 2, the UEFI loader and the kernel.
   The structure is packed because the BIOS side writes it at fixed offsets. */
typedef struct __attribute__((packed)) BootInfo {
    u32 magic;
    u64 fb_phys;
    u32 width;
    u32 height;
    u32 pitch;          /* bytes per scanline */
    u32 bpp;
    u16 mode;
    u8  red_pos;
    u8  red_size;
    u8  green_pos;
    u8  green_size;
    u8  blue_pos;
    u8  blue_size;
    u32 kernel_size;
    u32 boot_drive;     /* BIOS drive number, or a BOOT_DRIVE_* sentinel */
    u64 acpi_rsdp;      /* 0 when the firmware did not provide one */
    u32 flags;
    u32 reserved;
    /* Display modes the firmware offered, captured by the UEFI loader while
       boot services are still available.  display_modes is 0 on the BIOS
       path, where the kernel cannot switch modes at runtime. */
    u32 display_modes;
    u32 display_flags;
    u64 gop_ptr;        /* EFI_GRAPHICS_OUTPUT_PROTOCOL *, UEFI only */
    u32 mode_w[64];
    u32 mode_h[64];

    /* A stretch of ordinary RAM the kernel may use for its heap.  The UEFI
       loader picks it from the firmware memory map just before leaving boot
       services; the BIOS stage 2 fills it in from the E820 map when one is
       available.  Zero means "use the built-in fallback". */
    u64 mem_base;
    u64 mem_size;
    u32 mem_flags;
    u32 reserved2;
} BootInfo;

#define BOOTINFO_BYTES 640u   /* zeroed by both loaders before filling */
#define BOOT_DISPLAY_SWITCHABLE 0x0001u

/* Largest framebuffer the compositor has buffers for.  Both loaders cap
   their mode search here, and the kernel checks again on its own, so a
   firmware that reports 1920x1080 (VBox UEFI, OVMF) or a 16:10 panel's
   1920x1200 is usable instead of stopping the machine at boot. */
#define BOOT_MAX_W 1920u
#define BOOT_MAX_H 1200u

#define BOOTINFO_MAGIC 0x4F425652u   /* 'RVBO' */

#define BOOT_DRIVE_CD    0xFFFFFFFFu  /* live CD, no running disk */
#define BOOT_DRIVE_UEFI  0xFFFFFFFEu  /* UEFI boot, no BIOS drive number */

#define BOOT_FLAG_UEFI   0x00000001u

#endif

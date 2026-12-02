/* The live session's root volume.
 *
 * Booting the ISO (El Torito) or the USB stick leaves the kernel with no
 * partition table to scan, and there is no USB mass-storage driver, so a live
 * session would come up with an empty Files app.  tools/mklive.py builds a
 * real RVFS image on the build machine, the Makefile embeds it in the kernel
 * with objcopy, and this module registers it as a RAM block device that the
 * ordinary RVFS driver mounts.  Reads and writes use the same code paths as a
 * disk volume; changes simply last until the next restart.
 */
#include "livefs.h"
#include "blk.h"
#include "serial.h"
#include "string.h"

extern u8 _binary_build_live_rvfs_start[];
extern u8 _binary_build_live_rvfs_end[];

static DiskPart ram_part;
static int ram_ready;

int live_volume_register(void)
{
    if (ram_ready)
        return 1;

    u32 bytes = (u32)(_binary_build_live_rvfs_end -
                      _binary_build_live_rvfs_start);
    if (bytes < BLK_SECTOR)
        return 0;

    int dev = blk_add_ram(_binary_build_live_rvfs_start, bytes,
                          "Live RAM volume");
    if (dev < 0) {
        serial_write("live: no room for the embedded volume\r\n");
        return 0;
    }

    memset(&ram_part, 0, sizeof(ram_part));
    ram_part.dev = dev;
    ram_part.slot = -1;
    ram_part.start_lba = 0;
    ram_part.sectors = blk_sectors(dev);
    ram_part.type = 0x52;
    ram_part.bootable = 0;
    ram_ready = 1;

    serial_write("live: ram volume ");
    serial_dec(ram_part.sectors / 2);
    serial_write(" KiB on block device ");
    serial_dec((u32)dev);
    serial_write("\r\n");
    return 1;
}

const DiskPart *live_volume(void)
{
    return ram_ready ? &ram_part : 0;
}

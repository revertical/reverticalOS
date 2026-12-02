#ifndef RVOS_LIVEFS_H
#define RVOS_LIVEFS_H

#include "disk.h"

/* Register the RVFS image embedded in the kernel as a RAM block device.
 * Returns 1 on success and makes live_volume() return the synthetic
 * partition, 0 if this build carries no live volume. */
int live_volume_register(void);

/* The RAM partition created by live_volume_register(), or 0. */
const DiskPart *live_volume(void);

#endif

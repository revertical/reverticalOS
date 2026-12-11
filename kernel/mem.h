#ifndef RVOS_MEM_H
#define RVOS_MEM_H

#include "types.h"

/* Kernel heap.
 *
 * The bootloaders leave a large stretch of RAM reserved for the kernel: the
 * loaded image, its BSS, and (on UEFI) a free region chosen from the firmware
 * memory map, which is passed in BootInfo.  Everything past the kernel's BSS
 * that the loader reserved is handed to mem_init() and carved up here.
 *
 * The allocator is a boundary-tagged free list: every block carries its size
 * and whether it is free, and freeing joins the neighbours on either side.
 * Allocations are 16-byte aligned and never move, so a pointer handed to a
 * module stays valid until it is freed.
 */

#define MEM_ALIGN 16u

typedef struct {
    u32 total;        /* bytes managed by the heap */
    u32 used;         /* bytes handed out (payload + header) */
    u32 free;         /* bytes still free */
    u32 largest;      /* biggest single free block */
    u32 blocks;       /* live allocations */
    u32 peak_used;    /* high-water mark */
} MemStats;

void  mem_init(uintptr_t base, u32 size);
void *kmalloc(size_t bytes);
void *kzalloc(size_t bytes);
void *krealloc(void *ptr, size_t bytes);
void  kfree(void *ptr);
void  mem_stats(MemStats *out);
u32   mem_total(void);
u32   mem_used(void);
u32   mem_free(void);

/* Sizes for the API: a string copied into the heap, and a formatted size
   such as "1.2 MB" for the task manager. */
char *kstrdup(const char *s);
void  mem_size_text(u32 bytes, char *out, int max);

#endif

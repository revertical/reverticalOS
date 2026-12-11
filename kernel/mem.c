/* Kernel heap: boundary-tagged blocks with a sorted free list.
 *
 * Layout of one block:
 *
 *   +--------+----------------------------+---------+
 *   | header | payload                    | trailer |
 *   +--------+----------------------------+---------+
 *
 * header.size counts the whole block (header + payload + trailer) and is
 * always a multiple of 16, so the next block starts at header + size.  The
 * trailer repeats the size, which lets kfree() find the previous block's
 * header and merge backwards without keeping a doubly linked list of every
 * block.  A free block stores its list links in the first two words of its
 * payload.
 */

#include "mem.h"
#include "string.h"
#include "serial.h"

#define BLK_MAGIC   0x4B424C52u     /* "RLBK" */
#define BLK_FREE    0x00000001u
#define HDR_BYTES   24u             /* size + magic + flags/owner + links?  */
#define TRL_BYTES    8u
#define MIN_BLOCK   (HDR_BYTES + 32u + TRL_BYTES)

typedef struct Block {
    u32 size;                       /* whole block, bytes */
    u32 magic;
    u32 flags;                      /* BLK_FREE when on the free list */
    u32 owner;                      /* process id, 0 for the kernel */
    /* Free blocks keep the list links in the payload. */
} Block;

typedef struct FreeEnt {
    Block *blk;
    struct FreeEnt *next;
} FreeEnt;

static u8 *heap_base;
static u32 heap_size;
static FreeEnt *free_list;
static MemStats stats;

static inline u32 align_up(u32 n)
{
    return (n + (MEM_ALIGN - 1u)) & ~(MEM_ALIGN - 1u);
}

static inline u32 *trailer(Block *b)
{
    return (u32 *)((u8 *)b + b->size - TRL_BYTES);
}

static inline Block *next_block(Block *b)
{
    u8 *p = (u8 *)b + b->size;
    if (p >= heap_base + heap_size)
        return 0;
    return (Block *)p;
}

static inline Block *prev_block(Block *b)
{
    if ((u8 *)b <= heap_base)
        return 0;
    u32 *tr = (u32 *)((u8 *)b - TRL_BYTES);
    u32 size = tr[0] ^ 0xA5A5A5A5u;
    if (size < MIN_BLOCK || size > heap_size)
        return 0;
    return (Block *)((u8 *)b - size);
}

/* The free list is kept sorted by address so neighbours are easy to find and
   the first-fit walk is deterministic. */
static void free_insert(Block *b)
{
    b->flags |= BLK_FREE;
    FreeEnt *e = (FreeEnt *)((u8 *)b + HDR_BYTES);
    FreeEnt *prev = 0;
    FreeEnt *cur = free_list;
    while (cur && cur->blk < b) {
        prev = cur;
        cur = cur->next;
    }
    e->blk = b;
    e->next = cur;
    if (prev)
        prev->next = e;
    else
        free_list = e;
}

static void free_remove(Block *b)
{
    FreeEnt *prev = 0;
    FreeEnt *cur = free_list;
    while (cur && cur->blk != b) {
        prev = cur;
        cur = cur->next;
    }
    if (!cur)
        return;
    if (prev)
        prev->next = cur->next;
    else
        free_list = cur->next;
    b->flags &= ~BLK_FREE;
}

static void stats_add(u32 bytes)
{
    stats.used += bytes;
    stats.free -= bytes;
    if (stats.used > stats.peak_used)
        stats.peak_used = stats.used;
}

static void stats_sub(u32 bytes)
{
    if (stats.used >= bytes)
        stats.used -= bytes;
    else
        stats.used = 0;
    stats.free += bytes;
}

static void stats_recount(void)
{
    stats.free = 0;
    stats.largest = 0;
    for (FreeEnt *e = free_list; e; e = e->next) {
        u32 s = e->blk->size;
        stats.free += s;
        if (s > stats.largest)
            stats.largest = s;
    }
}

void mem_init(uintptr_t base, u32 size)
{
    memset(&stats, 0, sizeof(stats));
    free_list = 0;

    base = (base + (MEM_ALIGN - 1u)) & ~(uintptr_t)(MEM_ALIGN - 1u);
    size &= ~(MEM_ALIGN - 1u);
    if (size < MIN_BLOCK) {
        heap_base = 0;
        heap_size = 0;
        return;
    }

    heap_base = (u8 *)base;
    heap_size = size;

    Block *b = (Block *)heap_base;
    b->size = heap_size;
    b->magic = BLK_MAGIC;
    b->flags = 0;
    b->owner = 0;
    *trailer(b) = b->size ^ 0xA5A5A5A5u;

    stats.total = heap_size;
    stats.free = heap_size;
    free_insert(b);

    serial_write("mem: heap ");
    serial_dec(heap_size / 1024u);
    serial_write(" KiB at ");
    serial_hex64((u64)(uintptr_t)heap_base);
    serial_write("\r\n");
}

/* Carve `want` bytes out of a free block, splitting it when the tail can
   hold a minimum block of its own. */
static void *use_block(Block *b, u32 want)
{
    free_remove(b);

    u32 tail = b->size - want;
    if (tail >= MIN_BLOCK) {
        Block *nb = (Block *)((u8 *)b + want);
        nb->size = tail;
        nb->magic = BLK_MAGIC;
        nb->flags = 0;
        nb->owner = 0;
        *trailer(nb) = nb->size ^ 0xA5A5A5A5u;

        b->size = want;
        *trailer(b) = b->size ^ 0xA5A5A5A5u;
        free_insert(nb);
    }

    b->magic = BLK_MAGIC;
    b->owner = 0;
    stats.blocks++;
    stats_add(b->size);
    return (u8 *)b + HDR_BYTES;
}

void *kmalloc(size_t bytes)
{
    if (!heap_base || bytes == 0)
        return 0;
    if (bytes > 0x7FFFFFF0u)
        return 0;
    u32 want = align_up((u32)bytes + HDR_BYTES + TRL_BYTES);
    if (want < MIN_BLOCK)
        want = MIN_BLOCK;

    for (FreeEnt *e = free_list; e; e = e->next) {
        if (e->blk->size >= want)
            return use_block(e->blk, want);
    }
    return 0;
}

void *kzalloc(size_t bytes)
{
    void *p = kmalloc(bytes);
    if (p)
        memset(p, 0, bytes);
    return p;
}

void kfree(void *ptr)
{
    if (!ptr)
        return;
    Block *b = (Block *)((u8 *)ptr - HDR_BYTES);
    if (b->magic != BLK_MAGIC || (u8 *)b < heap_base ||
        (u8 *)b >= heap_base + heap_size) {
        return;                    /* not ours: ignore rather than corrupt */
    }
    if (b->flags & BLK_FREE)
        return;                    /* double free */

    stats.blocks--;
    stats_sub(b->size);

    /* Merge with the block after this one when it is free. */
    Block *nb = next_block(b);
    if (nb && nb->magic == BLK_MAGIC && (nb->flags & BLK_FREE)) {
        free_remove(nb);
        b->size += nb->size;
        *trailer(b) = b->size ^ 0xA5A5A5A5u;
    }

    /* Merge with the block before this one when it is free. */
    Block *pb = prev_block(b);
    if (pb && pb->magic == BLK_MAGIC && (pb->flags & BLK_FREE)) {
        free_remove(pb);
        pb->size += b->size;
        *trailer(pb) = pb->size ^ 0xA5A5A5A5u;
        b = pb;
    }

    free_insert(b);
    stats_recount();
}

void *krealloc(void *ptr, size_t bytes)
{
    if (!ptr)
        return kmalloc(bytes);
    if (bytes == 0) {
        kfree(ptr);
        return 0;
    }
    Block *b = (Block *)((u8 *)ptr - HDR_BYTES);
    if (b->magic != BLK_MAGIC)
        return 0;
    u32 have = b->size - HDR_BYTES - TRL_BYTES;
    if (have >= bytes)
        return ptr;

    /* Grow into the following block when it is free and big enough. */
    u32 want = align_up((u32)bytes + HDR_BYTES + TRL_BYTES);
    Block *nb = next_block(b);
    if (nb && nb->magic == BLK_MAGIC && (nb->flags & BLK_FREE) &&
        b->size + nb->size >= want) {
        free_remove(nb);
        stats_sub(nb->size);
        b->size += nb->size;
        *trailer(b) = b->size ^ 0xA5A5A5A5u;
        stats_add(b->size);
        u32 tail = b->size - want;
        if (tail >= MIN_BLOCK) {
            Block *tb = (Block *)((u8 *)b + want);
            tb->size = tail;
            tb->magic = BLK_MAGIC;
            tb->flags = 0;
            tb->owner = 0;
            *trailer(tb) = tb->size ^ 0xA5A5A5A5u;
            b->size = want;
            *trailer(b) = b->size ^ 0xA5A5A5A5u;
            free_insert(tb);
        }
        return ptr;
    }

    void *fresh = kmalloc(bytes);
    if (!fresh)
        return 0;
    memcpy(fresh, ptr, have < bytes ? have : bytes);
    kfree(ptr);
    return fresh;
}

void mem_stats(MemStats *out)
{
    if (!out)
        return;
    *out = stats;
    stats_recount();
    out->free = stats.free;
    out->largest = stats.largest;
}

u32 mem_total(void) { return stats.total; }
u32 mem_used(void)  { return stats.used; }

u32 mem_free(void)
{
    stats_recount();
    return stats.free;
}

char *kstrdup(const char *s)
{
    if (!s)
        return 0;
    size_t n = strlen(s) + 1;
    char *p = kmalloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}

/* "512 B", "12.3 KB", "1.4 MB" - the task manager's memory column. */
void mem_size_text(u32 bytes, char *out, int max)
{
    if (max < 8)
        return;
    u32 whole, frac = 0;
    const char *unit;
    if (bytes >= 1024u * 1024u) {
        whole = bytes / (1024u * 1024u);
        frac = ((bytes % (1024u * 1024u)) * 10u) / (1024u * 1024u);
        unit = "MB";
    } else if (bytes >= 1024u) {
        whole = bytes / 1024u;
        frac = ((bytes % 1024u) * 10u) / 1024u;
        unit = "KB";
    } else {
        whole = bytes;
        unit = "B";
    }

    char tmp[16];
    int k = 0;
    if (whole == 0)
        tmp[k++] = '0';
    while (whole) {
        tmp[k++] = (char)('0' + whole % 10u);
        whole /= 10u;
    }
    int n = 0;
    while (k > 0 && n < max - 1)
        out[n++] = tmp[--k];
    if (frac && n < max - 3) {
        out[n++] = '.';
        out[n++] = (char)('0' + frac);
    }
    if (n < max - 1)
        out[n++] = ' ';
    for (int i = 0; unit[i] && n < max - 1; i++)
        out[n++] = unit[i];
    out[n] = 0;
}

/* Module loader for RVLB libraries and RVEX executables (x86-64, v2). */

#include "rvmod.h"
#include "ui.h"
#include "rvfs.h"
#include "proc.h"
#include "rvgui.h"
#include "mem.h"
#include "string.h"
#include "serial.h"
#include "timer.h"

typedef struct {
    char name[28];
    uintptr_t address;
} Sym;

static u8 arena[RVMOD_ARENA] __attribute__((aligned(16)));
static u32 arena_used;

static Sym syms[RVMOD_MAX_SYMS];
static int sym_count;

static char module_names[8][20];
static int module_count;
static char lib_names[8][20];
static int lib_count;

static char error[80];

/* One entry per running executable.  The image is released when the process
   ends; the newest entry keeps its output so the console window can still
   show what the program printed after it has gone. */
#define RVEX_RUNS     4
#define RVEX_OUT_MAX  8192
#define RVEX_ORPHAN   256

typedef struct {
    int  used;
    int  pid;
    int  finished;
    int  exit_code;
    uintptr_t entry;
    uintptr_t base;
    char name[24];
    char out[RVEX_OUT_MAX];
    u32  out_len;
} ModRun;

static ModRun runs[RVEX_RUNS];
static ModRun *last_run;
static char orphan_out[RVEX_ORPHAN];

static ModRun *run_alloc(void)
{
    for (int i = 0; i < RVEX_RUNS; i++)
        if (!runs[i].used)
            return &runs[i];
    for (int i = 0; i < RVEX_RUNS; i++)
        if (runs[i].finished && &runs[i] != last_run) {
            runs[i].used = 0;
            return &runs[i];
        }
    /* Every slot finished: the newest one's console output is the least
       useful thing to keep when the table is otherwise full. */
    if (last_run && last_run->finished) {
        ModRun *r = last_run;
        last_run = 0;
        r->used = 0;
        return r;
    }
    return 0;
}

static ModRun *current_run(void)
{
    int pid = proc_current_id();
    if (pid <= 0)
        return 0;
    for (int i = 0; i < RVEX_RUNS; i++)
        if (runs[i].used && runs[i].pid == pid)
            return &runs[i];
    return 0;
}

void rvmod_output_add(char c)
{
    ModRun *r = current_run();
    if (!r)
        r = last_run;
    if (!r) {
        u32 n = (u32)strlen(orphan_out);
        if (n < RVEX_ORPHAN - 1) {
            orphan_out[n] = c;
            orphan_out[n + 1] = 0;
        }
        return;
    }
    if (r->out_len >= RVEX_OUT_MAX - 1)
        return;
    r->out[r->out_len++] = c;
    r->out[r->out_len] = 0;
}

const char *rvmod_output(void)
{
    return last_run ? last_run->out : orphan_out;
}

int rvmod_output_len(void)
{
    return last_run ? (int)last_run->out_len : (int)strlen(orphan_out);
}

/* The output of one particular run, so a window can show the program it is
   following even when a newer one has started since. */
const char *rvmod_output_of(int pid)
{
    for (int i = 0; i < RVEX_RUNS; i++)
        if (runs[i].used && runs[i].pid == pid)
            return runs[i].out;
    return rvmod_output();
}

int rvmod_output_len_of(int pid)
{
    for (int i = 0; i < RVEX_RUNS; i++)
        if (runs[i].used && runs[i].pid == pid)
            return (int)runs[i].out_len;
    return rvmod_output_len();
}

/* Runs when the process ends, in the kernel's context, before its stack and
   allocations are released.  The scheduler has already reaped the children,
   which may have been running code out of this image. */
static void run_finished(void *arg, int code)
{
    ModRun *run = arg;
    run->exit_code = code;
    run->finished = 1;

    if (rv_gui_owner() == run->pid)
        rv_gui_close();

    if (run->base) {
        kfree((void *)run->base);
        run->base = 0;
        run->entry = 0;
    }

    serial_write("rvmod: ");
    serial_write(run->name);
    serial_write(" exited(");
    serial_dec((u32)code);
    serial_write(")\r\n");
}

static void run_entry(void *arg)
{
    ModRun *run = arg;
    int (*entry)(void) = (int (*)(void))run->entry;
    proc_exit(entry());
}

static void set_error(const char *text)
{
    int i = 0;
    while (text[i] && i < (int)sizeof(error) - 1) {
        error[i] = text[i];
        i++;
    }
    error[i] = 0;
}

const char *rvmod_error(void) { return error; }
int rvmod_exit_code(void) { return last_run ? last_run->exit_code : 0; }
int rvmod_last_pid(void) { return last_run ? last_run->pid : 0; }

/* The exit code of one particular run, for a caller that watched a process
   end and no longer has the pid table to consult. */
int rvmod_exit_code_of(int pid)
{
    for (int i = 0; i < RVEX_RUNS; i++)
        if (runs[i].used && runs[i].pid == pid && runs[i].finished)
            return runs[i].exit_code;
    return -1;
}
int rvmod_module_count(void) { return module_count; }
const char *rvmod_module_name(int index)
{
    return (index >= 0 && index < module_count) ? module_names[index] : "";
}

static void add_symbol(const char *name, uintptr_t address)
{
    if (sym_count >= RVMOD_MAX_SYMS)
        return;
    int i = 0;
    while (name[i] && i < RVMOD_NAME_MAX) {
        syms[sym_count].name[i] = name[i];
        i++;
    }
    syms[sym_count].name[i] = 0;
    syms[sym_count].address = address;
    sym_count++;
}

static uintptr_t find_symbol(const char *name)
{
    for (int i = 0; i < sym_count; i++)
        if (strcmp(syms[i].name, name) == 0)
            return syms[i].address;
    return 0;
}

uintptr_t rvmod_lookup(const char *name) { return find_symbol(name); }

static int read_exact(const char *path, u32 offset, void *buf, u32 len)
{
    return rvfs_read(path, offset, buf, len) == (int)len ? 0 : -1;
}

static uintptr_t alloc_image(u32 size)
{
    u32 base = arena_used;
    if (base + size > RVMOD_ARENA)
        return 0;
    arena_used = (base + size + 15u) & ~15u;
    return (uintptr_t)arena + base;
}

static u32 rd_u32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
}

static void wr_u32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static u64 rd_u64(const u8 *p)
{
    return (u64)rd_u32(p) | ((u64)rd_u32(p + 4) << 32);
}

static void wr_u64(u8 *p, u64 v)
{
    wr_u32(p, (u32)v);
    wr_u32(p + 4, (u32)(v >> 32));
}

static void rebase_field(u8 *p, u8 size, u64 add)
{
    if (size == 8)
        wr_u64(p, rd_u64(p) + add);
    else
        wr_u32(p, rd_u32(p) + (u32)add);
}

static int load_module(const char *path, int want_lib)
{
    RvfsStat st;
    RvModuleHeader hdr;
    u8 *img = 0;
    uintptr_t base = 0;
    int rc = -1;

    if (rvfs_stat(path, &st) != RVFS_OK || st.type != 1) {
        set_error("Module not found");
        return -1;
    }
    if (st.size < sizeof(RvModuleHeader)) {
        set_error("Module file is too short");
        return -1;
    }
    if (read_exact(path, 0, &hdr, sizeof(hdr)) != 0) {
        set_error("Cannot read module header");
        return -1;
    }
    if (hdr.magic != RVMOD_MAGIC_LIB && hdr.magic != RVMOD_MAGIC_EXE) {
        set_error("Bad module magic");
        return -1;
    }
    if (hdr.version != RVMOD_VERSION) {
        set_error("Unsupported module version");
        return -1;
    }
    if (want_lib && hdr.magic != RVMOD_MAGIC_LIB) {
        set_error("Not a library");
        return -1;
    }
    if (!want_lib && hdr.magic != RVMOD_MAGIC_EXE) {
        set_error("Not an executable");
        return -1;
    }
    if (hdr.image_size == 0 || hdr.image_size > 512u * 1024u) {
        set_error("Module image is too large");
        return -1;
    }
    if (hdr.image_off < sizeof(hdr) ||
        hdr.image_off + hdr.image_size > st.size) {
        set_error("Truncated module image");
        return -1;
    }
    if (hdr.sym_count > 64 || hdr.reloc_count > 4096) {
        set_error("Module tables are too large");
        return -1;
    }

    /* Libraries live in the arena for good; an executable's image belongs to
       its process and is released when that exits. */
    if (want_lib) {
        base = alloc_image(hdr.image_size);
        if (!base) {
            set_error("Module arena is full");
            return -1;
        }
    } else {
        base = (uintptr_t)kmalloc(hdr.image_size);
        if (!base) {
            set_error("Not enough memory for the program");
            return -1;
        }
    }
    img = (u8 *)base;

    if (read_exact(path, hdr.image_off, img, hdr.image_size) != 0) {
        set_error("Cannot read module image");
        goto out;
    }

    u32 sum = 0;
    for (u32 i = 0; i < hdr.image_size; i++)
        sum += img[i];
    if (sum != hdr.checksum) {
        set_error("Module checksum mismatch");
        goto out;
    }

    /* Absolute fields that must move with the module. */
    if (hdr.reloc_count) {
        for (u32 i = 0; i < hdr.reloc_count; i++) {
            RvModuleReloc rel;
            u32 file_off = (u32)sizeof(RvModuleHeader) +
                           i * (u32)sizeof(RvModuleReloc);
            if (read_exact(path, file_off, &rel, sizeof(rel)) != 0) {
                set_error("Cannot read relocation table");
                goto out;
            }
            u8 size = rel.size == 8 ? 8 : 4;
            if (rel.offset + size > hdr.image_size) {
                set_error("Relocation out of range");
                goto out;
            }
            rebase_field(img + rel.offset, size, base);
        }
    }

    /* Symbol table follows the relocations. */
    u32 sym_off = (u32)sizeof(RvModuleHeader) +
                  hdr.reloc_count * (u32)sizeof(RvModuleReloc);
    u32 str_off = sym_off + hdr.sym_count * (u32)sizeof(RvModuleSymbol);
    if (str_off + hdr.str_size > st.size || hdr.image_off < str_off) {
        set_error("Module symbol table is truncated");
        goto out;
    }

    static char namebuf[64];

    for (u32 i = 0; i < hdr.sym_count; i++) {
        RvModuleSymbol sym;
        if ((i & 7) == 0)
            ui_pump();
        if (read_exact(path, sym_off + i * (u32)sizeof(sym), &sym,
                       sizeof(sym)) != 0) {
            set_error("Cannot read module symbol");
            goto out;
        }
        if (sym.name_off >= hdr.str_size) {
            set_error("Symbol name out of range");
            goto out;
        }
        u32 n = 0;
        for (;;) {
            char c;
            if (sym.name_off + n >= hdr.str_size) { namebuf[n] = 0; break; }
            if (read_exact(path, str_off + sym.name_off + n, &c, 1) != 0)
                c = 0;
            namebuf[n] = c;
            if (!c || n >= 60) { namebuf[n] = 0; break; }
            n++;
        }
        if (!namebuf[0])
            continue;

        /* A symbol with patches is an import.  An executable imports what
           it calls; a library may import kernel API symbols or symbols from
           a library loaded before it, so both are resolved here. */
        if (sym.patch_count) {
            uintptr_t resolved = find_symbol(namebuf);
            if (!resolved) {
                set_error("Unresolved import: ");
                int e = (int)strlen(error);
                for (int k = 0; namebuf[k] && e < (int)sizeof(error) - 1; k++)
                    error[e++] = namebuf[k];
                error[e] = 0;
                rc = -2;
                goto out;
            }

            for (u32 p = 0; p < sym.patch_count; p++) {
                RvModulePatch patch;
                if (read_exact(path, sym.patch_off + p * (u32)sizeof(patch),
                               &patch, sizeof(patch)) != 0) {
                    set_error("Cannot read import patch table");
                    goto out;
                }
                u8 size = patch.size == 8 ? 8 : 4;
                if (patch.offset + size > hdr.image_size) {
                    set_error("Import patch out of range");
                    goto out;
                }
                u8 *slot = img + patch.offset;
                if (patch.type == 1) {
                    rebase_field(slot, size, resolved);
                } else if (patch.type == 2) {
                    /* PC-relative call/jump: displacement to the target. */
                    wr_u32(slot, rd_u32(slot) +
                            (u32)(resolved - (uintptr_t)slot));
                } else {
                    set_error("Unknown import patch type");
                    goto out;
                }
            }

            if (hdr.magic == RVMOD_MAGIC_LIB)
                continue;               /* an import is not an export */
        }

        if (hdr.magic == RVMOD_MAGIC_LIB) {
            if (sym.value >= hdr.image_size) {
                set_error("Export out of range");
                goto out;
            }
            add_symbol(namebuf, base + sym.value);
            continue;
        }
    }

    if (hdr.magic == RVMOD_MAGIC_LIB) {
        if (module_count < 8) {
            int k = 0;
            while (hdr.name[k] && k < 19) {
                module_names[module_count][k] = hdr.name[k];
                k++;
            }
            module_names[module_count][k] = 0;
            if (lib_count < 8) {
                int j = 0;
                while (module_names[module_count][j] && j < 19) {
                    lib_names[lib_count][j] = module_names[module_count][j];
                    j++;
                }
                lib_names[lib_count][j] = 0;
                lib_count++;
            }
            module_count++;
        }
        serial_write("rvmod: loaded library ");
        serial_write(hdr.name);
        serial_write("\r\n");
        return 0;
    }

    /* Executable: give it a process of its own, so the desktop keeps running
       and the task manager can list and stop it. */
    if (hdr.entry >= hdr.image_size) {
        set_error("Executable has no valid entry point");
        goto out;
    }

    ModRun *run = run_alloc();
    if (!run) {
        set_error("Too many programs are running");
        goto out;
    }
    memset(run, 0, sizeof(*run));
    run->used = 1;
    run->base = base;
    run->entry = base + hdr.entry;
    int k = 0;
    while (hdr.name[k] && k < (int)sizeof(run->name) - 1) {
        run->name[k] = hdr.name[k];
        k++;
    }
    run->name[k] = 0;

    u32 stack = hdr.stack_size ? hdr.stack_size : 64u * 1024u;
    if (stack < 32u * 1024u)
        stack = 32u * 1024u;
    if (stack > 512u * 1024u)
        stack = 512u * 1024u;

    int pid = proc_spawn_size(run->name, run_entry, run, stack);
    if (pid < 0) {
        set_error("No free process slot");
        run->used = 0;
        goto out;
    }

    run->pid = pid;
    last_run = run;
    proc_set_exit_hook(pid, run_finished, run);

    serial_write("rvmod: started ");
    serial_write(run->name);
    serial_write(" as process ");
    serial_dec((u32)pid);
    serial_write("\r\n");
    return pid;

out:
    /* A failed executable load owns nothing yet; free its image.  A failed
       library keeps it, since exports registered before the failure point
       into it. */
    if (rc < 0 && !want_lib && img)
        kfree(img);
    return rc;
}

int rvmod_load_lib(const char *path)
{
    return load_module(path, 1);
}

int rvmod_load_libs(const char *dir)
{
    int loaded = 0;
    for (u32 i = 0; i < 32; i++) {
        RvfsEntry e;
        int r = rvfs_readdir(dir, i, &e);
        if (r <= 0)
            break;
        if (e.type != 1)
            continue;
        u32 n = strlen(e.name);
        if (n < 5 || e.name[n - 4] != '.' || e.name[n - 3] != 'l' ||
            e.name[n - 2] != 'i' || e.name[n - 1] != 'b')
            continue;

        char path[160];
        int k = 0;
        while (dir[k] && k < 120) { path[k] = dir[k]; k++; }
        if (k && path[k - 1] != '/') path[k++] = '/';
        for (u32 j = 0; e.name[j] && k < 158; j++) path[k++] = e.name[j];
        path[k] = 0;

        int already = 0;
        for (int l = 0; l < lib_count; l++) {
            int j = 0;
            while (lib_names[l][j] && e.name[j] &&
                   lib_names[l][j] == e.name[j])
                j++;
            if (!lib_names[l][j] && e.name[j] == '.')
                already = 1;
        }
        if (already)
            continue;
        if (rvmod_load_lib(path) == 0)
            loaded++;
    }
    return loaded;
}

int rvmod_run(const char *path)
{
    static char loaded_dir[160];
    if (strcmp(loaded_dir, "/System/Libs") != 0) {
        rvmod_load_libs("/System/Libs");
        int k = 0;
        const char *d = "/System/Libs";
        while (d[k] && k < 159) { loaded_dir[k] = d[k]; k++; }
        loaded_dir[k] = 0;
    }
    return load_module(path, 0);
}

int rvmod_run_named(const char *dir, const char *name)
{
    char path[160];
    int k = 0;
    while (dir[k] && k < 120) { path[k] = dir[k]; k++; }
    if (k && path[k - 1] != '/') path[k++] = '/';
    for (int i = 0; name[i] && k < 158; i++) path[k++] = name[i];
    path[k] = 0;
    return rvmod_run(path);
}

void rvmod_init(void)
{
    arena_used = 0;
    sym_count = 0;
    module_count = 0;
    lib_count = 0;
    error[0] = 0;
    memset(runs, 0, sizeof(runs));
    last_run = 0;
    orphan_out[0] = 0;

    int n = rvapi_init();
    for (int i = 0; i < n; i++) {
        const RvApiSymbol *s = rvapi_symbol(i);
        add_symbol(s->name, s->address);
    }
    serial_write("rvmod: ");
    serial_dec((u32)n);
    serial_write(" kernel API symbols\r\n");
}

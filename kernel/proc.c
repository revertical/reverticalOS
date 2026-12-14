/* Cooperative process table and scheduler.  See proc.h for the model. */

#include "proc.h"
#include "mem.h"
#include "timer.h"
#include "string.h"
#include "serial.h"

extern void proc_ctx_switch(u64 *save_rsp, u64 new_rsp);
extern void proc_trampoline(void);

#define PSTACK_DEFAULT (96u * 1024u)
#define ALLOC_MAGIC    0x414C4C52u     /* "RLLA" */

typedef struct PAlloc {
    struct PAlloc *next;
    u32 size;
    u32 magic;
} PAlloc;

typedef struct {
    int  used;
    int  id;
    int  ppid;
    int  state;
    int  exit_code;
    char name[PROC_NAME_MAX];
    u64  rsp;                  /* saved stack pointer while switched out */
    u8  *stack;
    u32  stack_size;
    void (*entry)(void *);
    void *arg;
    u64  start_ms;
    u64  wake_ms;
    u64  cpu_start;
    u64  cpu_ms;
    u32  mem_bytes;
    PAlloc *allocs;
    void (*exit_hook)(void *, int);
    void *exit_arg;
} Proc;

static Proc procs[PROC_MAX];
static Proc *current;
static u64 sched_rsp;
static int next_id = 1;
static int last_slot = -1;
static int bind_pid;

static void utoa_local(u32 v, char *buf)
{
    char tmp[12];
    int n = 0;
    if (!v)
        tmp[n++] = '0';
    while (v) {
        tmp[n++] = (char)('0' + v % 10u);
        v /= 10u;
    }
    int i = 0;
    while (n)
        buf[i++] = tmp[--n];
    buf[i] = 0;
}

static int slot_of(Proc *p)
{
    return p ? (int)(p - procs) : -1;
}

static Proc *find_by_id(int id)
{
    if (id <= 0)
        return 0;
    for (int i = 0; i < PROC_MAX; i++)
        if (procs[i].used && procs[i].id == id)
            return &procs[i];
    return 0;
}

void proc_init(void)
{
    memset(procs, 0, sizeof(procs));
    current = 0;
    sched_rsp = 0;
    next_id = 1;
    last_slot = -1;
    bind_pid = 0;
}

/* The first thing a new stack runs.  Entered through proc_ctx_switch, so the
   stack pointer is already 16-byte aligned as the ABI expects. */
void proc_bootstrap(void)
{
    Proc *p = current;
    if (!p) {
        for (;;)
            __asm__ volatile ("hlt");
    }
    p->entry(p->arg);
    proc_exit(0);
}

static void stack_seed(Proc *p)
{
    u64 *top = (u64 *)(((uintptr_t)p->stack + p->stack_size) &
                       ~(uintptr_t)15);
    /* r15 r14 r13 r12 rbx rbp, return address.  The return address sits at
       top-8, so proc_trampoline is entered with rsp == top; the call it makes
       then leaves rsp == top-8, the alignment the System V ABI expects at a
       function entry. */
    u64 *sp = top - 7;
    sp[0] = 0;                 /* r15 */
    sp[1] = 0;                 /* r14 */
    sp[2] = 0;                 /* r13 */
    sp[3] = 0;                 /* r12 */
    sp[4] = 0;                 /* rbx */
    sp[5] = 0;                 /* rbp */
    sp[6] = (u64)(uintptr_t)proc_trampoline;
    p->rsp = (u64)(uintptr_t)sp;
}

int proc_spawn_size(const char *name, void (*entry)(void *), void *arg,
                    u32 stack_bytes)
{
    int slot = -1;
    for (int i = 0; i < PROC_MAX; i++) {
        if (!procs[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0)
        return -1;
    if (!entry)
        return -1;

    u32 size = stack_bytes ? stack_bytes : PSTACK_DEFAULT;
    if (size < 16u * 1024u)
        size = 16u * 1024u;
    u8 *stack = kmalloc(size);
    if (!stack)
        return -1;

    Proc *p = &procs[slot];
    memset(p, 0, sizeof(*p));
    p->used = 1;
    p->id = next_id++;
    p->ppid = current ? current->id : 0;
    p->state = PROC_READY;
    p->stack = stack;
    p->stack_size = size;
    p->entry = entry;
    p->arg = arg;
    p->start_ms = timer_ms();
    int k = 0;
    if (name)
        while (name[k] && k < PROC_NAME_MAX - 1) {
            p->name[k] = name[k];
            k++;
        }
    p->name[k] = 0;
    stack_seed(p);

    serial_write("proc: ");
    serial_dec((u32)p->id);
    serial_write(" ");
    serial_write(p->name);
    serial_write(" ready, ");
    serial_dec(size / 1024u);
    serial_write(" KiB stack\r\n");
    return p->id;
}

int proc_spawn(const char *name, void (*entry)(void *), void *arg)
{
    return proc_spawn_size(name, entry, arg, PSTACK_DEFAULT);
}

static void free_allocs(Proc *p)
{
    PAlloc *a = p->allocs;
    while (a) {
        PAlloc *next = a->next;
        kfree(a);
        a = next;
    }
    p->allocs = 0;
    p->mem_bytes = 0;
}

static void reap(Proc *p)
{
    if (!p || p->state != PROC_ZOMBIE)
        return;

    int id = p->id;

    /* Descendants go before the hook: a worker usually runs code out of its
       parent's image, which the hook releases.  No process gets to run in
       between, so this ordering is all that is needed. */
    proc_kill_descendants(id);

    /* The hook may release resources only this process knows about, so it
       runs while p still holds its id and exit code. */
    void (*hook)(void *, int) = p->exit_hook;
    void *hook_arg = p->exit_arg;
    int code = p->exit_code;
    p->exit_hook = 0;
    p->exit_arg = 0;
    if (hook)
        hook(hook_arg, code);

    free_allocs(p);
    if (p->stack)
        kfree(p->stack);
    serial_write("proc: ");
    serial_dec((u32)p->id);
    serial_write(" ");
    serial_write(p->name);
    serial_write(" exited(");
    serial_dec((u32)p->exit_code);
    serial_write(")\r\n");
    memset(p, 0, sizeof(*p));
}

static void wake_sleepers(u64 now)
{
    for (int i = 0; i < PROC_MAX; i++) {
        Proc *p = &procs[i];
        if (p->used && p->state == PROC_SLEEPING && now >= p->wake_ms)
            p->state = PROC_READY;
    }
}

/* Round-robin, skipping the slots that already ran in this pass: a process
   that yields immediately must not be resumed over and over before the
   desktop gets its turn. */
static Proc *pick_ready(u32 ran_mask)
{
    for (int n = 1; n <= PROC_MAX; n++) {
        int i = (last_slot + n) % PROC_MAX;
        if (i < 0)
            i += PROC_MAX;
        Proc *p = &procs[i];
        if (p->used && p->state == PROC_READY && !(ran_mask & (1u << i)))
            return p;
    }
    return 0;
}

int proc_poll(void)
{
    static int in_poll;
    int ran = 0;
    u32 ran_mask = 0;

    if (current || in_poll)
        return 0;
    in_poll = 1;

    for (;;) {
        u64 now = timer_ms();
        wake_sleepers(now);

        Proc *p = pick_ready(ran_mask);
        if (!p)
            break;
        ran_mask |= 1u << slot_of(p);

        last_slot = slot_of(p);
        p->state = PROC_RUNNING;
        p->cpu_start = now;
        current = p;

        proc_ctx_switch(&sched_rsp, p->rsp);

        /* Back in the scheduler: the process yielded, slept or exited. */
        now = timer_ms();
        if (now >= p->cpu_start)
            p->cpu_ms += now - p->cpu_start;
        current = 0;
        ran++;

        if (p->state == PROC_ZOMBIE)
            reap(p);
        if (ran >= PROC_MAX)
            break;
    }
    in_poll = 0;
    return ran;
}

void proc_yield(void)
{
    Proc *p = current;
    if (!p)
        return;
    p->state = PROC_READY;
    proc_ctx_switch(&p->rsp, sched_rsp);
}

void proc_sleep(u32 ms)
{
    Proc *p = current;
    if (!p) {
        timer_delay_ms(ms);
        return;
    }
    p->state = PROC_SLEEPING;
    p->wake_ms = timer_ms() + ms;
    proc_ctx_switch(&p->rsp, sched_rsp);
}

void proc_exit(int code)
{
    Proc *p = current;
    if (!p) {
        /* Nothing to exit to: the kernel itself asked.  Just stop. */
        for (;;)
            __asm__ volatile ("pause");
    }
    p->exit_code = code;
    p->state = PROC_ZOMBIE;
    for (;;)
        proc_ctx_switch(&p->rsp, sched_rsp);
}

int proc_current_id(void)
{
    return current ? current->id : bind_pid;
}

int proc_active(void)
{
    for (int i = 0; i < PROC_MAX; i++)
        if (procs[i].used && procs[i].state != PROC_ZOMBIE)
            return 1;
    return 0;
}

int proc_count(void)
{
    int n = 0;
    for (int i = 0; i < PROC_MAX; i++)
        if (procs[i].used)
            n++;
    return n;
}

int proc_info(int index, ProcInfo *out)
{
    if (!out || index < 0 || index >= PROC_MAX)
        return 0;
    Proc *p = &procs[index];
    if (!p->used)
        return 0;
    out->id = p->id;
    out->ppid = p->ppid;
    out->state = p->state;
    out->exit_code = p->exit_code;
    out->cpu_ms = (u32)p->cpu_ms;
    out->mem_bytes = p->mem_bytes;
    out->stack_bytes = p->stack_size;
    out->start_ms = p->start_ms;
    int k = 0;
    while (p->name[k] && k < PROC_NAME_MAX - 1) {
        out->name[k] = p->name[k];
        k++;
    }
    out->name[k] = 0;
    return 1;
}

int proc_find(int id)
{
    Proc *p = find_by_id(id);
    return p ? slot_of(p) : -1;
}

int proc_kill(int id)
{
    Proc *p = find_by_id(id);
    if (!p || p == current)
        return -1;
    p->state = PROC_ZOMBIE;
    p->exit_code = -1;
    reap(p);
    return 0;
}

void proc_set_exit_hook(int id, void (*fn)(void *, int), void *arg)
{
    Proc *p = find_by_id(id);
    if (!p || p->state == PROC_ZOMBIE)
        return;
    p->exit_hook = fn;
    p->exit_arg = arg;
}

int proc_in_process(void)
{
    return current != 0;
}

static int descends_from(Proc *p, int id)
{
    int pp = p->ppid;
    for (int hops = 0; pp > 0 && hops < PROC_MAX; hops++) {
        if (pp == id)
            return 1;
        Proc *q = find_by_id(pp);
        if (!q)
            return 0;
        pp = q->ppid;
    }
    return 0;
}

int proc_kill_descendants(int id)
{
    int total = 0;
    for (;;) {
        Proc *victim = 0;
        for (int i = 0; i < PROC_MAX; i++) {
            Proc *p = &procs[i];
            if (!p->used || p == current || p->id == id)
                continue;
            if (descends_from(p, id)) {
                victim = p;
                break;
            }
        }
        if (!victim)
            break;
        victim->state = PROC_ZOMBIE;
        victim->exit_code = -1;
        reap(victim);           /* reap kills the victim's own children */
        total++;
    }
    return total;
}

int proc_ps(char *buf, int max)
{
    if (!buf || max < 16)
        return 0;
    int n = 0;
    for (int i = 0; i < PROC_MAX; i++) {
        Proc *p = &procs[i];
        if (!p->used)
            continue;
        const char *state = proc_state_text(p->state);
        char num[16];
        utoa_local((u32)p->id, num);
        for (int k = 0; num[k] && n < max - 1; k++) buf[n++] = num[k];
        if (n < max - 1) buf[n++] = '\t';
        for (int k = 0; p->name[k] && n < max - 1; k++) buf[n++] = p->name[k];
        if (n < max - 1) buf[n++] = '\t';
        for (int k = 0; state[k] && n < max - 1; k++) buf[n++] = state[k];
        if (n < max - 1) buf[n++] = '\t';
        utoa_local((u32)p->cpu_ms, num);
        for (int k = 0; num[k] && n < max - 1; k++) buf[n++] = num[k];
        if (n < max - 1) buf[n++] = '\t';
        utoa_local(p->mem_bytes / 1024u, num);
        for (int k = 0; num[k] && n < max - 1; k++) buf[n++] = num[k];
        if (n < max - 1) buf[n++] = '\n';
    }
    buf[n] = 0;
    return n;
}

const char *proc_state_text(int state)
{
    switch (state) {
    case PROC_READY:    return "ready";
    case PROC_RUNNING:  return "running";
    case PROC_SLEEPING: return "sleeping";
    case PROC_ZOMBIE:   return "exited";
    default:            return "free";
    }
}

void proc_bind(int pid)
{
    bind_pid = pid;
}

void *proc_alloc(u32 bytes)
{
    if (bytes == 0 || bytes > 0x40000000u)
        return 0;
    PAlloc *a = kmalloc((size_t)bytes + sizeof(PAlloc));
    if (!a)
        return 0;
    a->next = 0;
    a->size = bytes;
    a->magic = ALLOC_MAGIC;

    Proc *p = current;
    if (!p && bind_pid)
        p = find_by_id(bind_pid);
    if (p) {
        a->next = p->allocs;
        p->allocs = a;
        p->mem_bytes += bytes;
    }
    return (u8 *)a + sizeof(PAlloc);
}

void proc_free(void *ptr)
{
    if (!ptr)
        return;
    PAlloc *a = (PAlloc *)((u8 *)ptr - sizeof(PAlloc));
    if (a->magic != ALLOC_MAGIC)
        return;
    a->magic = 0;

    /* Unlink from whichever process owns it. */
    for (int i = 0; i < PROC_MAX; i++) {
        Proc *q = &procs[i];
        if (!q->used)
            continue;
        PAlloc **pp = &q->allocs;
        while (*pp) {
            if (*pp == a) {
                *pp = a->next;
                if (q->mem_bytes >= a->size)
                    q->mem_bytes -= a->size;
                else
                    q->mem_bytes = 0;
                break;
            }
            pp = &(*pp)->next;
        }
    }
    kfree(a);
}

u32 proc_mem_of(int pid)
{
    Proc *p = find_by_id(pid);
    return p ? p->mem_bytes : 0;
}

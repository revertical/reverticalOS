#ifndef RVOS_PROC_H
#define RVOS_PROC_H

#include "types.h"

/* Cooperative processes.
 *
 * A process owns a stack and runs in ring 0 in the kernel's address space,
 * like an RVEX module.  The scheduler is cooperative: a process gives up the
 * CPU with proc_yield(), proc_sleep() or by returning from its entry point.
 * The desktop loop calls proc_poll() every pass, which resumes the next ready
 * process until it yields again, so painting and input keep working without a
 * timer interrupt and without saving floating point state.
 *
 * That is enough for the task manager and for modules that open a window and
 * repaint on a timer.  A process that spins in a loop without yielding stops
 * the machine, exactly as a spin in the kernel would.
 */

#define PROC_MAX      16
#define PROC_NAME_MAX 24

enum {
    PROC_FREE = 0,
    PROC_READY,
    PROC_RUNNING,
    PROC_SLEEPING,
    PROC_ZOMBIE
};

typedef struct {
    int  id;
    int  ppid;
    int  state;                 /* PROC_* */
    int  exit_code;
    char name[PROC_NAME_MAX];
    u32  cpu_ms;                /* milliseconds of CPU time used */
    u32  mem_bytes;             /* bytes handed out through proc_alloc */
    u32  stack_bytes;
    u32  start_ms;              /* uptime when spawned */
} ProcInfo;

/* The id of the process that called proc_spawn(), for `ps` style trees. */
#define PROC_IDLE 1

void proc_init(void);
/* The new process id on success, -1 when the table or heap is full. */
int  proc_spawn(const char *name, void (*entry)(void *), void *arg);
int  proc_spawn_size(const char *name, void (*entry)(void *), void *arg,
                     u32 stack_bytes);

/* Give up the CPU until the next scheduler pass. */
void proc_yield(void);
/* Give up the CPU for at least `ms` milliseconds. */
void proc_sleep(u32 ms);
/* Finish the current process; never returns. */
void proc_exit(int code) __attribute__((noreturn));

/* Called by the desktop loop: resumes ready processes one at a time.
   Returns the number of processes that ran. */
int  proc_poll(void);

int  proc_current_id(void);          /* 0 when the scheduler is running */
int  proc_active(void);              /* any process ready or running */
int  proc_count(void);               /* slots in use, including zombies */
int  proc_info(int index, ProcInfo *out);   /* by slot, 0..PROC_MAX-1 */
int  proc_find(int id);              /* slot of a live process, or -1 */
/* Terminate a process by id: its stack and allocations are released. */
int  proc_kill(int id);

/* Run `fn(arg, exit_code)` when the process ends, for good or by kill.
   The module loader uses it to release an executable's image once nothing
   can run out of it any more. */
void proc_set_exit_hook(int id, void (*fn)(void *, int), void *arg);
/* Terminate every descendant of `id`; returns how many were reaped. */
int  proc_kill_descendants(int id);
/* 1 while a process is running, 0 in the kernel or the desktop. */
int  proc_in_process(void);
/* Write a one-line summary of every process into buf; returns its length. */
int  proc_ps(char *buf, int max);
const char *proc_state_text(int state);

/* Per-process heap: tracked kmalloc blocks, freed automatically on exit. */
void *proc_alloc(u32 bytes);
void  proc_free(void *ptr);
u32   proc_mem_of(int pid);

/* Called when the current process's allocations should be attributed to the
   kernel instead (the desktop and the browser). */
void  proc_bind(int pid);

#endif

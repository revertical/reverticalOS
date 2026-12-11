/* taskmanager.rvx - live process and memory monitor.
 *
 * Opens its own window through the module GUI API, spawns cooperative worker
 * processes and shows them in a table.  The window is repainted by the module
 * itself; rv_wait_ms() keeps input and the rest of the desktop alive while it
 * waits between frames.
 */

typedef unsigned int u32;
typedef unsigned long u64;

#define PROC_MAX 16
#define PROC_NAME_MAX 24

typedef struct {
    int id;
    int ppid;
    int state;
    int exit_code;
    char name[PROC_NAME_MAX];
    u32 cpu_ms;
    u32 mem_bytes;
    u32 stack_bytes;
    u32 start_ms;
} ProcInfo;

typedef struct {
    int type;
    int x, y;
    int key;
} RvGuiEvent;

extern void  rv_print(const char *s);
extern u32   rv_tick_ms(void);
extern int   rv_gui_open(const char *title, int w, int h);
extern void  rv_gui_close(void);
extern int   rv_gui_active(void);
extern int   rv_gui_closed(void);
extern void  rv_gui_clear(u32 color);
extern void  rv_gui_rect(int x, int y, int w, int h, u32 color);
extern void  rv_gui_frame(int x, int y, int w, int h, u32 color);
extern void  rv_gui_round(int x, int y, int w, int h, int r, u32 color);
extern void  rv_gui_line(int x0, int y0, int x1, int y1, u32 color);
extern void  rv_gui_text(int x, int y, const char *s, u32 color);
extern void  rv_gui_text_big(int x, int y, const char *s, u32 color);
extern void  rv_gui_present(void);
extern int   rv_gui_event(RvGuiEvent *ev);
extern void  rv_gui_client(int px, int py, int *x, int *y);
extern void  rv_wait_ms(u32 ms);
extern int   rv_proc_spawn(const char *name, void (*entry)(void *), void *arg);
extern void  rv_proc_sleep(u32 ms);
extern void  rv_proc_yield(void);
extern int   rv_proc_info(int index, ProcInfo *out);
extern int   rv_proc_kill(int id);
extern void *rv_malloc(u32 bytes);
extern void  rv_free(void *p);
extern u32   rv_mem_used(void);

/* ---------------------------------------------------------------- colours */
#define C_BG     0xF7F9FDu
#define C_PANEL  0xFFFFFFu
#define C_LINE   0xDCE4F2u
#define C_INK    0x16213Bu
#define C_SOFT   0x5A6685u
#define C_MUTED  0x8792ACu
#define C_ACCENT 0x3C74FFu
#define C_GREEN  0x2FBF71u
#define C_RED    0xE5484Du
#define C_AMBER  0xE8A33Du

#define WIN_W 520
#define WIN_H 380

static char buf_dummy[16];
static volatile u32 worker_ticks;
static int worker_pids[8];
static int worker_count;

static void num_text(char *out, u32 v)
{
    char tmp[16];
    int n = 0;
    if (!v)
        tmp[n++] = '0';
    while (v) {
        tmp[n++] = (char)('0' + v % 10u);
        v /= 10u;
    }
    int i = 0;
    while (n)
        out[i++] = tmp[--n];
    out[i] = 0;
}

static int s_len(const char *s)
{
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}

static const char *state_text(int st)
{
    switch (st) {
    case 1: return "ready";
    case 2: return "running";
    case 3: return "sleeping";
    case 4: return "exited";
    default: return "free";
    }
}

/* A worker process: allocate a little memory, do a little work, sleep, and
   repeat until it is killed or the window closes.  It runs on the module
   scheduler, so the desktop never stops. */
static void worker(void *arg)
{
    u32 id = (u32)(unsigned long)arg;
    void *block = rv_malloc(16u * 1024u);
    for (int i = 0; i < 100000; i++)
        worker_ticks = worker_ticks + id + (u32)i;
    while (rv_gui_active() && !rv_gui_closed()) {
        worker_ticks++;
        rv_proc_sleep(120);
    }
    if (block)
        rv_free(block);
}

static void kill_workers(void)
{
    for (int i = 0; i < worker_count; i++)
        rv_proc_kill(worker_pids[i]);
    worker_count = 0;
}

static void draw(int px)
{
    rv_gui_clear(C_BG);

    rv_gui_text_big(16, 12, "Task Manager", C_INK);
    rv_gui_text(16, 40, "Processes run cooperatively on the module scheduler.",
                C_MUTED);

    /* Buttons */
    int bw = 130, bh = 26;
    rv_gui_round(16, 58, bw, bh, 8, C_ACCENT);
    rv_gui_text(16 + 18, 58 + 6, "Spawn worker", C_PANEL);
    rv_gui_round(16 + bw + 10, 58, bw, bh, 8, C_PANEL);
    rv_gui_frame(16 + bw + 10, 58, bw, bh, C_LINE);
    rv_gui_text(16 + bw + 28, 58 + 6, "Kill last", C_INK);

    /* Header */
    int y = 98;
    rv_gui_rect(16, y, WIN_W - 32, 22, 0xEDF3FFu);
    rv_gui_text(24, y + 4, "PID", C_SOFT);
    rv_gui_text(70, y + 4, "NAME", C_SOFT);
    rv_gui_text(220, y + 4, "STATE", C_SOFT);
    rv_gui_text(320, y + 4, "CPU ms", C_SOFT);
    rv_gui_text(400, y + 4, "MEM", C_SOFT);
    y += 24;

    int shown = 0;
    for (int i = 0; i < PROC_MAX && shown < 9; i++) {
        ProcInfo p;
        if (!rv_proc_info(i, &p))
            continue;
        char buf[24];

        num_text(buf, (u32)p.id);
        rv_gui_text(24, y + 2, buf, C_INK);
        rv_gui_text(70, y + 2, p.name, C_INK);
        rv_gui_text(220, y + 2, state_text(p.state), C_SOFT);
        num_text(buf, p.cpu_ms);
        rv_gui_text(320, y + 2, buf, C_SOFT);
        num_text(buf, p.mem_bytes / 1024u);
        int n = s_len(buf);
        buf[n++] = ' ';
        buf[n++] = 'K';
        buf[n++] = 'B';
        buf[n] = 0;
        rv_gui_text(400, y + 2, buf, C_SOFT);
        y += 22;
        shown++;
    }

    /* Footer: heap use and worker heartbeat. */
    int fy = WIN_H - 30;
    rv_gui_rect(16, fy - 8, WIN_W - 32, 1, C_LINE);
    char line[64];
    int n = 0;
    const char *pre = "Module heap: ";
    while (*pre)
        line[n++] = *pre++;
    num_text(line + n, rv_mem_used() / 1024u);
    n = s_len(line);
    line[n++] = ' ';
    line[n++] = 'K';
    line[n++] = 'B';
    line[n] = 0;
    rv_gui_text(20, fy, line, C_MUTED);

    num_text(buf_dummy, worker_ticks & 0xFFFFu);
    rv_gui_text(300, fy, "workers:", C_MUTED);
    rv_gui_text(360, fy, buf_dummy, C_SOFT);
    (void)px;
}

int _start(void)
{
    rv_print("taskmanager: window opening\n");
    if (!rv_gui_open("Task Manager", WIN_W, WIN_H))
        return 1;

    int running = 1;
    int frames = 0;
    while (running) {
        RvGuiEvent ev;
        while (rv_gui_event(&ev)) {
            if (ev.type == 4) {           /* RV_EV_CLOSE */
                running = 0;
                break;
            }
            if (ev.type == 1) {           /* RV_EV_CLICK */
                int x, y;
                rv_gui_client(ev.x, ev.y, &x, &y);
                if (y >= 58 && y < 84 && x >= 16 && x < 16 + 130) {
                    if (worker_count < 8) {
                        char name[24];
                        name[0] = 'w';
                        name[1] = 'o';
                        name[2] = 'r';
                        name[3] = 'k';
                        name[4] = 'e';
                        name[5] = 'r';
                        num_text(name + 6, (u32)worker_count);
                        int pid = rv_proc_spawn(name, worker,
                                (void *)(unsigned long)(worker_count + 1));
                        if (pid > 0) {
                            worker_pids[worker_count] = pid;
                            worker_count++;
                        }
                    }
                } else if (y >= 58 && y < 84 && x >= 16 + 140 &&
                           x < 16 + 140 + 130) {
                    if (worker_count > 0) {
                        worker_count--;
                        rv_proc_kill(worker_pids[worker_count]);
                    }
                }
            }
        }
        if (!running)
            break;

        draw(frames++);
        rv_gui_present();
        rv_wait_ms(250);
        if (rv_gui_closed())
            break;
    }

    kill_workers();
    rv_gui_close();
    rv_print("taskmanager: closed\n");
    return 0;
}

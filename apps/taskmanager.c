/* taskmanager.rvx - live process and memory monitor.
 *
 * Opens its own window through the module GUI API and lists the kernel's
 * process table, which now includes the program itself: every .rvx runs as a
 * cooperative process.  A click selects a row, and "Kill selected" stops the
 * process that is selected rather than guessing at the end of the list.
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
extern int   rv_gui_closed(void);
extern int   rv_gui_width(void);
extern int   rv_gui_height(void);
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
extern int   rv_proc_self(void);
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
#define C_SEL    0xE8F0FEu
#define C_GREEN  0x2FBF71u
#define C_RED    0xE5484Du
#define C_AMBER  0xE8A33Du

#define WIN_W   560
#define WIN_H   480

#define BTN_Y   58
#define BTN_H   26
#define LIST_Y  132
#define ROW_H   19
#define FOOTER  26

static volatile u32 worker_ticks;
static int self_pid;
static int selected_pid;
static char status[56];

static void copy(char *dst, const char *src, int max)
{
    int i = 0;
    while (src[i] && i < max - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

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
   repeat until it is killed or the window closes.  It runs on the process
   scheduler, so the desktop never stops. */
static void worker(void *arg)
{
    u32 id = (u32)(unsigned long)arg;
    void *block = rv_malloc(16u * 1024u);
    for (int i = 0; i < 100000; i++)
        worker_ticks = worker_ticks + id + (u32)i;
    /* The task manager kills its workers on exit, so they only have to
       wait here.  Sleeping keeps the desktop responsive, and the heap
       charges go when the process is reaped. */
    (void)block;
    for (;;)
        rv_proc_sleep(120);
}

static int worker_of(int ppid)
{
    ProcInfo p;
    int n = 0;
    for (int i = 0; i < PROC_MAX; i++)
        if (rv_proc_info(i, &p) && p.ppid == ppid && p.state != 4)
            n++;
    return n;
}

/* The row rectangles are the same for drawing and for hit-testing, so a
   click always selects the process the user pointed at. */
static int row_y(int row)
{
    return LIST_Y + row * ROW_H;
}

static void spawn_worker(void)
{
    if (worker_of(self_pid) >= 8) {
        copy(status, "already eight workers", sizeof(status));
        return;
    }
    int n = worker_of(self_pid) + 1;
    char name[24];
    copy(name, "worker", sizeof(name));
    num_text(name + s_len(name), (u32)n);
    int pid = rv_proc_spawn(name, worker, (void *)(unsigned long)n);
    if (pid > 0) {
        selected_pid = pid;
        copy(status, "spawned worker", sizeof(status));
    } else {
        copy(status, "no free process slot", sizeof(status));
    }
}

static void kill_selected(void)
{
    if (selected_pid <= 0) {
        copy(status, "select a process first", sizeof(status));
        return;
    }
    if (selected_pid == self_pid) {
        copy(status, "this is the task manager itself", sizeof(status));
        return;
    }

    char pid_text[12];
    num_text(pid_text, (u32)selected_pid);
    if (rv_proc_kill(selected_pid) == 0) {
        copy(status, "stopped pid ", sizeof(status));
        int n = s_len(status);
        copy(status + n, pid_text, (int)sizeof(status) - n);
        selected_pid = 0;
    } else {
        copy(status, "pid ", sizeof(status));
        int n = s_len(status);
        copy(status + n, pid_text, (int)sizeof(status) - n);
        n = s_len(status);
        copy(status + n, " was already gone", (int)sizeof(status) - n);
    }
}

static void draw(void)
{
    int ww = rv_gui_width();
    int hh = rv_gui_height();
    if (ww <= 0 || hh <= 0) {
        ww = WIN_W;
        hh = WIN_H;
    }
    int rows = (hh - FOOTER - LIST_Y) / ROW_H;
    if (rows < 0) rows = 0;
    if (rows > PROC_MAX) rows = PROC_MAX;

    rv_gui_clear(C_BG);

    rv_gui_text_big(16, 12, "Task Manager", C_INK);
    rv_gui_text(16, 40, "Every .rvx runs as a process.  Click a row to select it.",
                C_MUTED);

    /* Buttons */
    int bw = 130;
    rv_gui_round(16, BTN_Y, bw, BTN_H, 8, C_ACCENT);
    rv_gui_text(16 + 18, BTN_Y + 6, "Spawn worker", C_PANEL);
    rv_gui_round(16 + bw + 10, BTN_Y, 140, BTN_H, 8, C_PANEL);
    rv_gui_frame(16 + bw + 10, BTN_Y, 140, BTN_H, C_LINE);
    rv_gui_text(16 + bw + 28, BTN_Y + 6, "Kill selected", C_INK);

    /* Selected process and worker count. */
    char line[64];
    if (selected_pid > 0) {
        ProcInfo sp;
        int found = 0;
        for (int i = 0; i < PROC_MAX; i++) {
            if (rv_proc_info(i, &sp) && sp.id == selected_pid) {
                found = 1;
                break;
            }
        }
        if (found) {
            copy(line, "Selected: ", sizeof(line));
            int n = s_len(line);
            num_text(line + n, (u32)sp.id);
            n = s_len(line);
            line[n++] = ' ';
            copy(line + n, sp.name, (int)sizeof(line) - n);
            n = s_len(line);
            if (sp.id == self_pid)
                copy(line + n, " (this process)", (int)sizeof(line) - n);
            rv_gui_text(16, 92, line, C_ACCENT);
        } else {
            selected_pid = 0;
            rv_gui_text(16, 92, "Selected: none", C_MUTED);
        }
    } else {
        rv_gui_text(16, 92, "Selected: none", C_MUTED);
    }
    copy(line, "workers: ", sizeof(line));
    num_text(line + s_len(line), (u32)worker_of(self_pid));
    rv_gui_text(ww - 100, 92, line, C_MUTED);

    /* Header */
    rv_gui_rect(16, 110, ww - 32, 20, 0xEDF3FFu);
    rv_gui_text(24, 113, "PID", C_SOFT);
    rv_gui_text(70, 113, "NAME", C_SOFT);
    rv_gui_text(230, 113, "STATE", C_SOFT);
    rv_gui_text(330, 113, "CPU ms", C_SOFT);
    rv_gui_text(420, 113, "MEM", C_SOFT);

    /* Rows, in slot order: the same walk is used to hit-test a click. */
    int row = 0;
    for (int i = 0; i < PROC_MAX && row < rows; i++) {
        ProcInfo p;
        if (!rv_proc_info(i, &p))
            continue;
        int y = row_y(row);
        char buf[24];
        char state[32];
        int selected = (p.id == selected_pid);

        if (selected) {
            rv_gui_round(16, y - 1, ww - 32, ROW_H, 6, C_SEL);
            rv_gui_rect(16, y - 1, 3, ROW_H, C_ACCENT);
        }

        u32 ink = selected ? C_INK : (p.state == 4 ? C_MUTED : C_INK);
        num_text(buf, (u32)p.id);
        rv_gui_text(26, y + 2, buf, ink);
        rv_gui_text(70, y + 2, p.name, ink);

        copy(state, state_text(p.state), sizeof(state));
        if (p.state == 4)
            copy(state, "exited", sizeof(state));
        if (p.id == self_pid)
            copy(state + s_len(state), " (this)", (int)sizeof(state) -
                 s_len(state));
        rv_gui_text(230, y + 2, state, selected ? C_ACCENT : C_SOFT);

        num_text(buf, p.cpu_ms);
        rv_gui_text(330, y + 2, buf, C_SOFT);
        num_text(buf, p.mem_bytes / 1024u);
        int n = s_len(buf);
        buf[n++] = ' ';
        buf[n++] = 'K';
        buf[n++] = 'B';
        buf[n] = 0;
        rv_gui_text(420, y + 2, buf, C_SOFT);

        row++;
    }

    if (row == 0)
        rv_gui_text(24, LIST_Y + 2, "No processes in the table.", C_MUTED);

    /* Footer: memory in use and the last action. */
    int fy = hh - FOOTER;
    rv_gui_rect(16, fy - 8, ww - 32, 1, C_LINE);
    copy(line, "Process memory: ", sizeof(line));
    num_text(line + s_len(line), rv_mem_used() / 1024u);
    int ln = s_len(line);
    line[ln++] = ' ';
    line[ln++] = 'K';
    line[ln++] = 'B';
    line[ln] = 0;
    rv_gui_text(20, fy, line, C_MUTED);
    if (status[0])
        rv_gui_text(ww - 220, fy, status, C_SOFT);
}

int _start(void)
{
    rv_print("taskmanager: window opening\n");
    self_pid = rv_proc_self();
    if (!rv_gui_open("Task Manager", WIN_W, WIN_H))
        return 1;

    int running = 1;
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

                if (y >= BTN_Y && y < BTN_Y + BTN_H &&
                    x >= 16 && x < 16 + 130) {
                    spawn_worker();
                    continue;
                }
                if (y >= BTN_Y && y < BTN_Y + BTN_H &&
                    x >= 16 + 140 && x < 16 + 280) {
                    kill_selected();
                    continue;
                }
                if (y >= LIST_Y) {
                    int rows = (rv_gui_height() - FOOTER - LIST_Y) / ROW_H;
                    int row = (y - LIST_Y) / ROW_H;
                    if (row >= 0 && row < rows) {
                        ProcInfo p;
                        int seen = 0;
                        for (int i = 0; i < PROC_MAX && seen < rows; i++) {
                            if (!rv_proc_info(i, &p))
                                continue;
                            if (seen == row) {
                                selected_pid = p.id;
                                break;
                            }
                            seen++;
                        }
                    }
                }
            }
        }
        if (!running)
            break;

        draw();
        rv_gui_present();
        rv_wait_ms(200);
        if (rv_gui_closed())
            break;
    }

    rv_gui_close();
    rv_print("taskmanager: closed\n");
    return 0;
}

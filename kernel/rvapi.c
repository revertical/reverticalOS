/* Kernel API exported to RVEX/RVLB modules.
 *
 * Names here are the import names a module links against.  Keeping the table
 * explicit means the loader can resolve modules without a kernel symbol table.
 */

#include "rvmod.h"
#include "ui.h"
#include "net.h"
#include "wifi.h"
#include "timer.h"
#include "mouse.h"
#include "string.h"
#include "serial.h"
#include "panic.h"
#include "proc.h"
#include "rvgui.h"
#include "mem.h"
#include "assets.h"

#define API_OUTPUT_MAX 8192
#define API_HEAP_MAX   (128u * 1024u)

static char api_out[API_OUTPUT_MAX];
static u32 api_out_len;
static u8 api_heap[API_HEAP_MAX];
static u32 api_heap_used;
static u32 api_rand_state = 0x52564F53u;

void rvapi_reset(void)
{
    api_out_len = 0;
    api_out[0] = 0;
    api_heap_used = 0;
}

/* A module runs synchronously on the kernel stack, so the desktop would sit
   still until _start() returns.  Painting is pumped from here: the output
   window then fills in as the program prints, and the pointer keeps moving.
   At most one repaint every 25 ms, because ui_pump() redraws the whole
   scene. */
static void api_pump(void)
{
    static u64 last;
    u64 now = timer_ms();
    if (last && now - last < 25)
        return;
    last = now;
    ui_pump();
}

void rv_print(const char *s)
{
    if (!s)
        return;
    int since = 0;
    while (*s) {
        if (api_out_len < API_OUTPUT_MAX - 1)
            api_out[api_out_len++] = *s;
        serial_putc(*s);
        s++;
        if (++since >= 48) {
            since = 0;
            api_pump();
        }
    }
    api_out[api_out_len] = 0;
}

u32 rv_tick_ms(void)
{
    u32 now = (u32)timer_ms();
    /* Programs that poll the clock without printing still get a responsive
       desktop. */
    api_pump();
    return now;
}

void *rv_alloc(u32 bytes)
{
    u32 aligned = (bytes + 15u) & ~15u;
    if (aligned == 0 || api_heap_used + aligned > API_HEAP_MAX)
        return 0;
    void *p = api_heap + api_heap_used;
    api_heap_used += aligned;
    return p;
}

u32 rv_rand(void)
{
    api_rand_state = api_rand_state * 1664525u + 1013904223u;
    return api_rand_state >> 8;
}

u32 rv_net_state(void)
{
    if (net_wired() && net_wired()->up && net_wired()->ip)
        return 1;
    if (wifi_connected())
        return 2;
    return 0;
}

const char *rv_net_ip(void)
{
    if (net_wired() && net_wired()->up && net_wired()->ip)
        return net_ip_text(net_wired()->ip);
    if (net_wifi() && net_wifi()->up && net_wifi()->ip)
        return net_ip_text(net_wifi()->ip);
    return "0.0.0.0";
}

int rv_wifi_connected(void)
{
    return wifi_connected();
}

const char *rv_ps2_status(void)
{
    return mouse_status();
}

/* Module heap: process-attributed, so the task manager can show it. */
void *rv_malloc(u32 bytes)
{
    return proc_alloc(bytes);
}

void rv_free(void *p)
{
    proc_free(p);
}

u32 rv_mem_used(void)
{
    u32 total = 0;
    ProcInfo info;
    for (int i = 0; i < PROC_MAX; i++)
        if (proc_info(i, &info))
            total += info.mem_bytes;
    return total;
}

int rv_proc_spawn(const char *name, void (*entry)(void *), void *arg)
{
    return proc_spawn(name, entry, arg);
}

void rv_proc_yield(void) { proc_yield(); }
void rv_proc_sleep(u32 ms) { proc_sleep(ms); }
void rv_proc_exit(int code) { proc_exit(code); }
int  rv_proc_self(void) { return proc_current_id(); }
int  rv_proc_count(void) { return proc_count(); }

int rv_proc_info(int index, ProcInfo *out)
{
    return proc_info(index, out);
}

int rv_gui_open_win(const char *title, int w, int h)
{
    return rv_gui_open(title, w, h);
}

void rv_gui_close_win(void) { rv_gui_close(); }
int  rv_gui_is_open(void) { return rv_gui_active(); }
int  rv_gui_was_closed(void) { return rv_gui_closed(); }
void rv_gui_clear_win(u32 color) { rv_gui_clear(color); }
void rv_gui_box(int x, int y, int w, int h, u32 color) { rv_gui_rect(x, y, w, h, color); }
void rv_gui_border(int x, int y, int w, int h, u32 color) { rv_gui_frame(x, y, w, h, color); }
void rv_gui_pill(int x, int y, int w, int h, int r, u32 color)
{
    rv_gui_round(x, y, w, h, r, color);
}
void rv_gui_hline(int x0, int y0, int x1, int y1, u32 color)
{
    rv_gui_line(x0, y0, x1, y1, color);
}
void rv_gui_label(int x, int y, const char *text, u32 color)
{
    rv_gui_text(x, y, text, color);
}
void rv_gui_heading(int x, int y, const char *text, u32 color)
{
    rv_gui_text_big(x, y, text, color);
}
void rv_gui_present_win(void) { rv_gui_present(); }
int  rv_gui_get_event(RvGuiEvent *out) { return rv_gui_event(out); }
void rv_gui_client_at(int px, int py, int *x, int *y)
{
    rv_gui_client(px, py, x, y);
}

/* Wait without freezing the desktop: the module gets no CPU, but input and
   painting keep being serviced. */
void rv_wait_ms(u32 ms)
{
    u64 end = timer_ms() + ms;
    while (timer_ms() < end) {
        ui_pump();
        __asm__ volatile ("pause");
    }
}

static void rv_panic(const char *message)
{
    panic(message && message[0] ? message : "module requested a panic");
}

static const RvApiSymbol api[] = {
    { "rv_print",         (uintptr_t)rv_print },
    { "rv_tick_ms",       (uintptr_t)rv_tick_ms },
    { "rv_alloc",         (uintptr_t)rv_alloc },
    { "rv_rand",          (uintptr_t)rv_rand },
    { "rv_net_state",     (uintptr_t)rv_net_state },
    { "rv_net_ip",        (uintptr_t)rv_net_ip },
    { "rv_wifi_connected",(uintptr_t)rv_wifi_connected },
    { "rv_ps2_status",    (uintptr_t)rv_ps2_status },
    { "rv_panic",         (uintptr_t)rv_panic },
    { "rv_malloc",        (uintptr_t)rv_malloc },
    { "rv_free",          (uintptr_t)rv_free },
    { "rv_mem_used",      (uintptr_t)rv_mem_used },
    { "rv_proc_spawn",    (uintptr_t)rv_proc_spawn },
    { "rv_proc_yield",    (uintptr_t)rv_proc_yield },
    { "rv_proc_sleep",    (uintptr_t)rv_proc_sleep },
    { "rv_proc_exit",     (uintptr_t)rv_proc_exit },
    { "rv_proc_self",     (uintptr_t)rv_proc_self },
    { "rv_proc_count",    (uintptr_t)rv_proc_count },
    { "rv_proc_info",     (uintptr_t)rv_proc_info },
    { "rv_gui_open",      (uintptr_t)rv_gui_open },
    { "rv_gui_close",     (uintptr_t)rv_gui_close_win },
    { "rv_gui_active",    (uintptr_t)rv_gui_is_open },
    { "rv_gui_closed",    (uintptr_t)rv_gui_was_closed },
    { "rv_gui_clear",     (uintptr_t)rv_gui_clear_win },
    { "rv_gui_rect",      (uintptr_t)rv_gui_box },
    { "rv_gui_frame",     (uintptr_t)rv_gui_border },
    { "rv_gui_round",     (uintptr_t)rv_gui_pill },
    { "rv_gui_line",      (uintptr_t)rv_gui_hline },
    { "rv_gui_text",      (uintptr_t)rv_gui_label },
    { "rv_gui_text_big",  (uintptr_t)rv_gui_heading },
    { "rv_gui_present",   (uintptr_t)rv_gui_present_win },
    { "rv_gui_event",     (uintptr_t)rv_gui_get_event },
    { "rv_wait_ms",       (uintptr_t)rv_wait_ms },
    { "rv_gui_client",    (uintptr_t)rv_gui_client_at },
    { "rv_proc_kill",     (uintptr_t)proc_kill },
    { "rv_proc_ps",       (uintptr_t)proc_ps },
    /* Kernel services gfx.lib needs.  They are not part of the program API,
       but the loader resolves a library's imports from the same table. */
    { "serial_write",     (uintptr_t)serial_write },
    { "serial_dec",       (uintptr_t)serial_dec },
    { "asset_load",       (uintptr_t)asset_load },
    { "memcpy",           (uintptr_t)memcpy },
    { "strlen",           (uintptr_t)strlen },
};

int rvapi_init(void)
{
    api_out_len = 0;
    api_out[0] = 0;
    api_heap_used = 0;
    return (int)(sizeof(api) / sizeof(api[0]));
}

int rvapi_count(void)
{
    return (int)(sizeof(api) / sizeof(api[0]));
}

const RvApiSymbol *rvapi_symbol(int index)
{
    if (index < 0 || index >= rvapi_count())
        return 0;
    return &api[index];
}

const char *rvmod_output(void) { return api_out; }
int rvmod_output_len(void) { return (int)api_out_len; }
